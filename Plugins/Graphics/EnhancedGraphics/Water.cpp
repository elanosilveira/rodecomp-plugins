// Water. GroundGeometry::DrawWaterCell (hooked) builds one quad per water cell and submits it; the shared
// CRenderer::Submit hook hands it to OnWaterSubmit.
// - Continuous waves, every renderer: GroundGeometry::UpdateWater (hooked) advances the wave's phase once per game tick
//   (60 a second); each frame draws the phase between the last two ticks.
// - DirectX 9 and 12 (RenderLayer): the quad is remembered with its corners in the world. RenderLayer's draw callback
//   runs for each command the renderer's queues draw: a remembered quad is drawn by the water pass instead
//   (WaterEffect.h), in the game's own order among the sprites, so a character standing in the water is seen through
//   it. The pass reads the world's depth buffer: RendererDX12's own; on DirectX 9 the readable one Shadows binds for the
//   frame (WaterPending).
// - When the pass is unavailable: ripples drift across the game's water (its texture coordinates and colour move with
//   two waves). DirectX 7 keeps the game's water.
#include "Water.h"

#include "Settings.h"
#include "WaterEffect.h"
#include "WorldFrame.h"

#include "RenderLayerApi.h"

#include "RoPlugin.h"

#include "Contents/Ground/GroundGeometry.h"
#include "Contents/World/WorldModelLoading.h"
#include "Render/Primitives/RenderPrimitive.h"
#include "Render/Primitives/RenderQueues.h"
#include "Render/Primitives/TextureQuad.h"
#include "Render/Projection/RenderProjection.h"
#include "Render/Renderer.h"

#include <algorithm>
#include <cmath>
#include <unordered_map>
#include <windows.h>

namespace enhanced {
  namespace {
    // A run of water quads starts with a copy of the picture; sprites drawn between two runs must be in the next
    // one's. Past this many runs in a frame the rest is drawn as the game's water.
    constexpr int kMaxRuns = 32;

    float Strength() {
      return std::min(g_settings.water, 1.0f);
    }
    void (GroundGeometry::*g_update)();
    void (GroundGeometry::*g_draw)(int, int, GroundCell&, const float*, const float*);

    // GameMode advances water once per simulation tick (InitTimer(60) uses integer milliseconds).
    constexpr double kTickSeconds = (1000 / 60) * 0.001;
    double g_secondsPerCount;
    LARGE_INTEGER g_updated;
    unsigned g_sampleFrame;
    bool g_sampled;
    float g_fraction, g_rippleA, g_rippleB, g_seconds;

    struct Corners {
      float world[4][3];
    };
    // This frame's water quads, by the command the renderer will draw.
    std::unordered_map<const RenderCommand*, Corners> g_quads;
    unsigned g_quadFrame;
    float g_view[12];
    float g_tile;
    int g_runs;
    bool g_refused;      // this frame: past kMaxRuns, or the pass failed
    bool g_unavailable;  // the pass cannot run on this device: ripples instead

    void SampleFrame(unsigned frame) {
      if (g_sampled && frame == g_sampleFrame) return;
      g_sampled = true;
      g_sampleFrame = frame;
      LARGE_INTEGER now;
      QueryPerformanceCounter(&now);
      const double elapsed = (now.QuadPart - g_updated.QuadPart) * g_secondsPerCount;
      g_fraction = static_cast<float>(std::clamp(elapsed / kTickSeconds, 0.0, 1.0));
      const double seconds = now.QuadPart * g_secondsPerCount;
      constexpr double turn = 6.283185307179586;
      g_rippleA = static_cast<float>(std::fmod(seconds * 1.24, turn));
      g_rippleB = static_cast<float>(std::fmod(seconds * 0.83, turn));
      g_seconds = static_cast<float>(std::fmod(seconds, 3600.0));
    }

    struct CellScope {
      int column, row;
      CTexture* texture;
      const GroundCell* cell;
    };
    const CellScope* g_cell;

    struct GroundHook : GroundGeometry {
      void UpdateDetour() {
        (this->*g_update)();
        QueryPerformanceCounter(&g_updated);
        g_sampled = false;
      }

      void DrawDetour(int column, int row, GroundCell& cell, const float* matrix, const float* ambient) {
        if (!InWorldRender() || g_settings.water <= 0.0f) {
          (this->*g_draw)(column, row, cell, matrix, ambient);
          return;
        }
        SampleFrame(g_renderer->frame);
        if (g_quadFrame != g_renderer->frame) {
          g_quads.clear();
          g_quadFrame = g_renderer->frame;
          g_runs = 0;
          g_refused = false;
          std::copy_n(matrix, 12, g_view);
          g_tile = 4.0f * this->cellSize;  // SetWaterTextureCoordinates: one repeat over 4 cells
        }
        int partition = 0;
        if (waterPartitioned) {
          // Match WaterPartition's integer cell widths, including its partial final row/column.
          const int x = std::min(column / (width / waterColumns), waterColumns - 1);
          const int z = std::min(row / (height / waterRows), waterRows - 1);
          partition = z * waterColumns + x;
        }
        auto& surface = waterSurfaces[partition];
        const float phase = surface.phase;
        // Sample between the last two native phases. Subtract the actual step instead of lerping
        // wrapped angles: +179 -> -179 must move two degrees, not spin backwards a full turn.
        surface.phase = phase - (1.0f - g_fraction) * surface.parameters.speed * Strength();
        const CellScope scope{column, row, surface.texture, &cell};
        const auto* previous = g_cell;
        g_cell = &scope;
        (this->*g_draw)(column, row, cell, matrix, ambient);
        g_cell = previous;
        surface.phase = phase;
      }
    };

    // What the water reflects: the sky and the sun of the weather setting.
    void Reflections(WaterFrame& frame) {
      float sky[3] = {0.62f, 0.78f, 0.95f}, sun[3] = {1.0f, 0.95f, 0.85f};
      const auto blend = [&](const float* toSky, const float* toSun) {
        const float amount = std::clamp(g_settings.weatherStrength, 0.0f, 1.0f);
        for (int i = 0; i < 3; ++i) {
          sky[i] += (toSky[i] - sky[i]) * amount;
          sun[i] += (toSun[i] - sun[i]) * amount;
        }
      };
      switch (g_settings.weather) {
        case Weather::Night:
        case Weather::Moonlight: {
          constexpr float nightSky[3] = {0.10f, 0.14f, 0.28f}, moon[3] = {0.55f, 0.65f, 0.85f};
          blend(nightSky, moon);
          break;
        }
        case Weather::Sunrise:
        case Weather::Sunset: {
          constexpr float lowSky[3] = {0.95f, 0.70f, 0.50f}, lowSun[3] = {1.0f, 0.75f, 0.50f};
          blend(lowSky, lowSun);
          break;
        }
        case Weather::Overcast:
        case Weather::Fog:
        case Weather::Rain:
        case Weather::Snow: {
          constexpr float greySky[3] = {0.62f, 0.66f, 0.70f}, veiled[3] = {0.30f, 0.30f, 0.30f};
          blend(greySky, veiled);
          break;
        }
        default:
          break;
      }
      std::copy_n(sky, 3, frame.sky);
      std::copy_n(sun, 3, frame.sun);
    }

    WaterFrame Frame() {
      const float* m = g_view;
      WaterFrame frame{};
      // view = B p + t with B a rotation: the eye is where view is zero.
      frame.eye[0] = -(m[0] * m[9] + m[1] * m[10] + m[2] * m[11]);
      frame.eye[1] = -(m[3] * m[9] + m[4] * m[10] + m[5] * m[11]);
      frame.eye[2] = -(m[6] * m[9] + m[7] * m[10] + m[8] * m[11]);
      // As the shadows: the map's light travels along g_worldLightDirection, and is kept above the horizon.
      float towards[3] = {-g_worldLightDirection.x, std::min(-g_worldLightDirection.y, -0.34f), -g_worldLightDirection.z};
      const float length = std::sqrt(towards[0] * towards[0] + towards[1] * towards[1] + towards[2] * towards[2]);
      for (int i = 0; i < 3; ++i) frame.towardsLight[i] = towards[i] / length;
      frame.numerator = g_projectionDepthNumerator;
      frame.depthDecode[0] = g_projectionDepthOffset;
      frame.depthDecode[1] = 1.0067114f * g_projectionDepthNumerator;
      frame.seconds = g_seconds;
      frame.strength = Strength();
      frame.tile = g_tile;
      Reflections(frame);
      // The game's fog (CRendererDX9::ApplyFog, RendererDX12 alike): per vertex, in the specular colour's alpha.
      frame.fog = g_renderer->fog.enabled == 1;
      frame.fogColor[0] = ((g_worldOverlayColor >> 16) & 255) / 255.0f;
      frame.fogColor[1] = ((g_worldOverlayColor >> 8) & 255) / 255.0f;
      frame.fogColor[2] = (g_worldOverlayColor & 255) / 255.0f;
      return frame;
    }

    bool IsQuad(const void* command, void*) {
      return !g_quads.empty() && g_renderer && g_quadFrame == g_renderer->frame && g_quads.count(static_cast<const RenderCommand*>(command));
    }

    bool DrawQuad(const RenderLayerDraw& draw, void*) {
      const auto* command = static_cast<const RenderCommand*>(draw.command);
      const auto found = g_quads.find(command);
      if (g_refused || command->vertexCount != 4) return false;
      if (!draw.continued && ++g_runs > kMaxRuns) {
        g_refused = true;
        return false;
      }
      WaterVertex quad[4];
      for (int i = 0; i < 4; ++i) {
        const RenderVertex& v = command->vertices[i];
        const float* p = found->second.world[i];
        quad[i] = {v.x, v.y, v.z, v.rhw, v.diffuse, v.specular, v.u, v.v, p[0], p[1], p[2]};
      }
      if (DrawWaterQuad(draw, Frame(), quad)) return true;
      g_refused = true;
      g_unavailable = WaterEffectFailed();
      return false;
    }

    void Release(reshade::api::device* device, void*) {
      ReleaseWaterEffect(device);
      g_unavailable = false;
    }
  }

  void OnWaterSubmit(CRenderer&, RenderCommand* command, int flags) {
    if (!g_cell || flags != RSF_ALPHA || command->vertexCount != 4 || command->texture != g_cell->texture) return;
    if (!g_unavailable) {
      // BuildWaterPrimitive projected these corners (their heights are the cell's wave).
      Corners corners;
      for (int i = 0; i < 4; ++i) std::copy_n(g_cell->cell->corners[i], 3, corners.world[i]);
      g_quads[command] = corners;
      return;
    }
    const float strength = Strength();
    for (int i = 0; i < 4; ++i) {
      auto& v = command->vertices[i];
      const int x = g_cell->column + (i & 1);
      const int z = g_cell->row + (i >> 1);
      const float a = std::sin(x * 0.87f + z * 0.44f - g_rippleA);
      const float b = std::sin(z * 0.96f - x * 0.37f + g_rippleB);
      // Both cells sharing an edge evaluate the same two corners. Pin only the texture's
      // periodic borders so that clamp samplers also keep their original 4-cell tiling.
      if (x & 3) v.u += (0.024f * a + 0.009f * b) * strength;
      if (z & 3) v.v += (0.019f * b - 0.008f * a) * strength;
      const float trough = (2.0f - a - b) * 0.25f * strength;
      const auto color = v.diffuse;
      const auto red = static_cast<unsigned>(((color >> 16) & 255) * (1.0f - 0.23f * trough));
      const auto green = static_cast<unsigned>(((color >> 8) & 255) * (1.0f - 0.12f * trough));
      v.diffuse = (color & 0xFF0000FFu) | (red << 16) | (green << 8);
    }
  }

  bool WaterPending() {
    return !g_quads.empty() && g_renderer && g_quadFrame == g_renderer->frame;
  }

  bool InstallWater(const RoHostApi* host) {
    LARGE_INTEGER frequency;
    if (!QueryPerformanceFrequency(&frequency)) return false;
    g_secondsPerCount = 1.0 / frequency.QuadPart;
    return ro::HookVirtual<&GroundGeometry::UpdateWater>(host, &GroundHook::UpdateDetour, g_update, kName) &&
           ro::Hook(host, &GroundGeometry::DrawWaterCell, &GroundHook::DrawDetour, g_draw, kName) &&
           RenderLayer_AddDrawCallback(&DrawQuad, nullptr, &IsQuad) && RenderLayer_AddReleaseCallback(&Release, nullptr);
  }
}
