// Water. GroundGeometry::DrawWaterCell (hooked) builds one quad per water cell and submits it; the shared
// CRenderer::Submit hook hands it to OnWaterSubmit.
// - CWorld::InitializeSpatial: include the water plane in terrain culling before the first visibility query.
// - GroundGeometry::UpdateWater (hooked) timestamps the native wave for interpolation on the fallback path.
// - DirectX 9 and 12 (RenderLayer): the quad is remembered with its corners in the world. RenderLayer's draw callback
//   runs for each command the renderer's queues draw: a remembered quad is drawn by the water pass instead
//   (WaterEffect.h), in the game's own order among the sprites, so a character standing in the water is seen through
//   it. The pass reads the world's depth buffer, which a frame with water asks RenderLayer for (RenderLayer_RequestDepth).
// - When the pass is unavailable: ripples drift across the game's water (its texture coordinates and colour move with
//   two waves). DirectX 7 keeps the game's water.
#include "Water.h"
#include "../../System/GameControl/GameControlApi.h"

#include "PointerTable.h"
#include "WaterEffect.h"
#include "../SmoothTerrain/SmoothTerrainApi.h"

#include "GraphicsCoreApi.h"
#include "RenderLayerApi.h"

#include "RoPlugin.h"

#include "Client/Mode/CGameMode.h"
#include "Client/Mode/ModeMgr.h"
#include "Contents/Ground/GroundGeometry.h"
#include "Contents/World/World.h"
#include "Contents/World/WorldModelLoading.h"
#include "Render/Primitives/RenderPrimitive.h"
#include "Render/Primitives/RenderQueues.h"
#include "Render/Primitives/TextureQuad.h"
#include "Render/Projection/RenderProjection.h"
#include "Render/Renderer.h"

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstring>
#include <optional>
#include <unordered_map>
#include <vector>
#include <windows.h>

namespace enhanced {
  namespace {
    // A run of water quads starts with a copy of the picture; sprites drawn between two runs must be in the next
    // one's. Past this many runs in a frame the rest is drawn as the game's water.
    constexpr int kMaxRuns = 32;

    decltype(&CWorld::InitializeSpatial) g_initializeSpatial;

    // DrawLit only submits water for visible leaves. A submerged leaf's bed can be below the
    // viewport while its water is still visible. Cover the entire wet quad, including shared
    // cells that straddle a leaf boundary, without changing the cell ranges or terrain heights.
    bool IncludeWater(WorldSpatialTree& node, int depth) {
      bool changed = false;
      const auto include = [&](int axis, float low, float high) {
        // ModelsAt uses the X/Z centres as split planes. Grow symmetrically around them.
        const float radius = std::max(node.center[axis] - low, high - node.center[axis]);
        if (radius <= node.halfSize[axis]) return;
        node.halfSize[axis] = radius;
        node.minimum[axis] = node.center[axis] - radius;
        node.maximum[axis] = node.center[axis] + radius;
        changed = true;
      };
      if (depth == 5) {
        const auto& ground = *node.ground;
        const auto& rect = node.groundCells;
        for (int row = rect[1]; row <= rect[3]; ++row) {
          for (int col = rect[0]; col <= rect[2]; ++col) {
            const auto& cell = ground.cells[row * ground.width + col];
            if (!cell.top) continue;
            const float level = ground.WaterLevel(col, row);
            for (const auto& vertex : cell.top->vertices) {
              if (vertex.position[1] <= level) continue;
              include(0, cell.corners[0][0], cell.corners[3][0]);
              include(1, level, level);
              include(2, cell.corners[0][2], cell.corners[3][2]);
              break;
            }
          }
        }
      } else {
        for (auto* child : node.children) {
          if (!IncludeWater(*child, depth + 1)) continue;
          for (int axis = 0; axis < 3; ++axis) include(axis, child->minimum[axis], child->maximum[axis]);
        }
      }
      return changed;
    }

    struct WorldHook : CWorld {
      void InitializeSpatialDetour() {
        (this->*g_initializeSpatial)();
        // Both RSW-supplied and runtime-computed bounds are final here. RendererCore hasn't cached them yet.
        if (g_water > 0.0f) IncludeWater(spatial, 0);
      }
    };

    void (GroundGeometry::*g_update)();
    void (GroundGeometry::*g_draw)(int, int, GroundCell&, const float*, const float*);

    // GameMode advances water once per simulation tick (InitTimer(60) uses integer milliseconds).
    constexpr double kTickSeconds = (1000 / 60) * 0.001;
    double g_secondsPerCount;
    LARGE_INTEGER g_updated;
    // Fraction and ripple phases become part of the queued vertices; only seconds is needed by the shader.
    struct RippleClock {
      unsigned frame;
      bool sampled;
      float fraction, rippleA, rippleB, seconds;
    } g_clock;

    struct Corners {
      float world[4][3];
      float shore[4];
    };

    // Geometry is immutable during a map visit. Two chamfer sweeps on cell centres give
    // distance along the beach normal, independent of how steep the sand is. Average into
    // shared vertices so wavefronts cross cell boundaries without a per-pixel terrain lookup.
    std::vector<float> g_shore;
    void ForgetShore() { g_shore.clear(); }

    void BuildShore(const GroundGeometry& ground) {
      const int w = ground.width, h = ground.height;
      std::vector<float> distance(w * h);
      for (int y = 0; y < h; ++y) {
        for (int x = 0; x < w; ++x) {
          const int i = y * w + x;
          const auto& cell = ground.cells[i];
          const auto& z = cell.heights;
          const auto* patch = TerrainFor(cell.top);
          // The adaptive grid always contains the exact centre knot. Use it
          // for the centre-distance field regardless of subdivision density.
          const float bed = patch ? patch->parts[(patch->divisions/2)*(patch->divisions+1)].vertices[0].position[1]
                                  : (z[0] + z[1] + z[2] + z[3]) * 0.25f;
          const float d = bed - ground.WaterLevel(x, y);
          distance[i] = cell.top && d > 0 ? 8.0f : -8.0f;
        }
      }
      for (int step : {1, -1}) {
        for (int y = step > 0 ? 0 : h - 1; y >= 0 && y < h; y += step) {
          for (int x = step > 0 ? 0 : w - 1; x >= 0 && x < w; x += step) {
            float& d = distance[y * w + x];
            const auto visit = [&](int a, int b, float cost) {
              if (a < 0 || a >= w || b < 0 || b >= h) return;
              const float n = distance[b * w + a];
              const float next = n * d < 0 ? cost * 0.5f : std::abs(n) + cost;
              if (next < std::abs(d)) d = std::copysign(next, d);
            };
            visit(x - step, y, 1);
            visit(x, y - step, 1);
            visit(x - 1, y - step, 1.414214f);
            visit(x + 1, y - step, 1.414214f);
          }
        }
      }
      g_shore.resize((w + 1) * (h + 1));
      for (int y = 0; y <= h; ++y) {
        const int a = std::max(y - 1, 0) * w, b = std::min(y, h - 1) * w;
        for (int x = 0; x <= w; ++x) {
          const int l = std::max(x - 1, 0), r = std::min(x, w - 1);
          g_shore[y * (w + 1) + x] = (distance[a+l] + distance[a+r] + distance[b+l] + distance[b+r]) * 0.25f;
        }
      }
    }
    // The map's key is the original command's address, even when the draw uses a packet copy. Filled for every water
    // cell each frame and asked about every command the renderer draws: a flat table, its storage kept across frames.
    using QuadMap = PointerTable<Corners>;

    struct BuildingFrame {
      QuadMap quads;
      std::optional<unsigned> frame;
      float view[12];
      float tile;
      bool useRipples;
    } g_building;

    struct PublishedFrame {
      QuadMap quads;
      WaterFrame water;
      int runs;
      bool refused;  // past kMaxRuns, or the pass failed
      WakeImage wake;
    } g_published[2];

    // Draw and release report device failures to the next frame built on the game thread.
    std::atomic<bool> g_unavailable{false};

    void SampleFrame(unsigned frame) {
      if (g_clock.sampled && frame == g_clock.frame) return;
      g_clock.sampled = true;
      g_clock.frame = frame;
      LARGE_INTEGER now;
      QueryPerformanceCounter(&now);
      const double elapsed = (now.QuadPart - g_updated.QuadPart) * g_secondsPerCount;
      g_clock.fraction = static_cast<float>(std::clamp(elapsed / kTickSeconds, 0.0, 1.0));
      const double seconds = now.QuadPart * g_secondsPerCount;
      constexpr double turn = 6.283185307179586;
      g_clock.rippleA = static_cast<float>(std::fmod(seconds * 1.24, turn));
      g_clock.rippleB = static_cast<float>(std::fmod(seconds * 0.83, turn));
      g_clock.seconds = static_cast<float>(std::fmod(seconds, 3600.0));
    }

    struct CellScope {
      int column, row;
      CTexture* texture;
      const GroundCell* cell;
      int stride;
    };
    const CellScope* g_cell;

    struct GroundHook : GroundGeometry {
      void UpdateDetour() {
        (this->*g_update)();
        QueryPerformanceCounter(&g_updated);
        g_clock.sampled = false;
      }

      void DrawDetour(int column, int row, GroundCell& cell, const float* matrix, const float* ambient) {
        if (g_water <= 0.0f || !GraphicsCore_InWorldRender()) {
          (this->*g_draw)(column, row, cell, matrix, ambient);
          return;
        }
        const unsigned frame = g_renderer->frame;
        SampleFrame(frame);
        if (g_building.frame != frame) {
          g_building.quads.clear();
          g_building.frame = frame;
          std::copy_n(matrix, 12, g_building.view);
          g_building.tile = 4.0f * this->cellSize;  // SetWaterTextureCoordinates: one repeat over 4 cells
          g_building.useRipples = g_unavailable.load(std::memory_order_relaxed);
          if (!g_building.useRipples && g_shore.empty()) BuildShore(*this);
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
        const float amplitude = surface.parameters.height;
        if (g_building.useRipples) {
          // Subtract the step rather than interpolating across the native angle wrap.
          surface.phase = phase - (1.0f - g_clock.fraction) * surface.parameters.speed * g_water;
        } else {
          // DrawWaterCell tests visibility and writes the corners with the same diagonal sine.
          // Use its level-only path for both so cells don't pop on and off as the tide passes.
          surface.parameters.height = 0.0f;
        }
        const CellScope scope{column, row, surface.texture, &cell, width + 1};
        const auto* previous = g_cell;
        g_cell = &scope;
        (this->*g_draw)(column, row, cell, matrix, ambient);
        g_cell = previous;
        surface.phase = phase;
        surface.parameters.height = amplitude;
      }
    };

    struct Palette {
      float shallow[3], offshore[3];
      float tint, sun;
    };

    // Opt in open water, not interiors, marshes or unknown custom maps. Comodo itself is a
    // sheltered grotto; the beaches outside town are in full sun.
    Palette WaterPalette(const char* map) {
      const auto is = [map](const char* name) { return std::strcmp(map, name) == 0; };
      const auto starts = [map](const char* prefix) { return std::strncmp(map, prefix, std::strlen(prefix)) == 0; };
      constexpr Palette native{{}, {}, 0, 0};
      if (starts("um_fild") || starts("bra_fild") || starts("dew_fild") || starts("ma_fild") || starts("nif")) return native;
      if (is("comodo")) return {{0.17f, 0.72f, 0.72f}, {0.06f, 0.31f, 0.51f}, 0.63f, 0.88f};
      if (is("jawaii") || is("brasilis") || is("dewata") || is("malangdo") || is("malaya") || is("alb2trea") ||
          is("izlu2dun") || is("tur_dun01") || starts("cmd_fild") || starts("ayo_fild"))
        return {{0.24f, 0.94f, 0.85f}, {0.04f, 0.40f, 0.63f}, 0.96f, 1.0f};
      if (is("payon") || starts("pay_fild") || starts("hu_fild") || starts("gon_fild") || is("gonryun"))
        return {{0.28f, 0.80f, 0.62f}, {0.08f, 0.39f, 0.36f}, 0.65f, 0.55f};
      if (starts("mjolnir_") || starts("yuno_fild") || is("xmas") || is("ra_fild12"))
        return {{0.45f, 0.82f, 0.91f}, {0.11f, 0.35f, 0.56f}, 0.58f, 0.52f};
      if (is("alberta") || is("izlude") || is("prontera") || is("geffen") || is("aldebaran") || is("hugel") ||
          is("amatsu") || is("ayothaya") || is("louyang") || is("moscovia") || is("lasagna") || is("harboro1") ||
          std::strstr(map, "_fild"))
        return {{0.30f, 0.88f, 0.85f}, {0.07f, 0.42f, 0.59f}, 0.72f, 0.78f};
      return native;
    }

    Palette CurrentPalette() {
      const CGameMode* mode = g_modeMgr.GetGameMode();
      if (!mode) return {};
      static char previous[sizeof(mode->mapName) + 1] = {};
      static Palette palette{};
      if (std::strncmp(previous, mode->mapName, sizeof(mode->mapName)) != 0) {
        std::memcpy(previous, mode->mapName, sizeof(mode->mapName));
        char name[sizeof(previous)];
        std::memcpy(name, previous, sizeof(name));
        if (char* extension = std::strchr(name, '.')) *extension = '\0';
        _strlwr_s(name);
        palette = WaterPalette(name);
      }
      return palette;
    }

    // GraphicsCore supplies the map's default sky and clear weather when no providers are installed.
    void Reflections(WaterFrame& frame) {
      const DayLook& day = GraphicsCore_SkyLook();
      float sky[3] = {day.sky[0], day.sky[1], day.sky[2]}, sun[3] = {day.sun[0], day.sun[1], day.sun[2]};
      const auto blend = [&](const float* toSky, const float* toSun) {
        const float amount = GraphicsCore_WeatherStrength();
        for (int i = 0; i < 3; ++i) {
          sky[i] += (toSky[i] - sky[i]) * amount;
          sun[i] += (toSun[i] - sun[i]) * amount;
        }
      };
      switch (GraphicsCore_Weather()) {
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
      static gamecontrol::Eased skyBlend[3], sunBlend[3];
      const auto now=GetTickCount64();
      for(int i=0;i<3;++i) {
        sky[i]=frame.sky[i]=skyBlend[i].Step(sky[i],now,0.18f);
        sun[i]=frame.sun[i]=sunBlend[i].Step(sun[i],now,0.18f);
      }

      // Sky green distinguishes moonlight from daylight even when the moon is bright. The
      // red channel of the light falls under cloud cover, while a low sun stays warm.
      const Palette water = CurrentPalette();
      const float daylight = std::clamp((sky[1] - 0.22f) * 1.8f, 0.0f, 1.0f);
      const float direct = daylight * std::clamp((sun[0] - 0.25f) * 1.34f, 0.0f, 1.0f);
      frame.tint = frame.strength * water.tint * (0.62f + 0.38f * direct);
      // Modulate around unit irradiance so the bright folds don't overpower the painted bed.
      frame.caustics = 0.30f * frame.strength * water.sun * direct;
      frame.glints = frame.strength * (0.12f + 0.88f * direct * water.sun);
      for (int i = 0; i < 3; ++i) {
        const float illumination = 0.14f + 0.55f * sky[i] + 0.46f * daylight;
        frame.shallow[i] = water.shallow[i] * illumination;
        frame.offshore[i] = water.offshore[i] * illumination;
      }
    }

    WaterFrame CaptureFrame() {
      const float* m = g_building.view;
      WaterFrame frame{};
      // view = B p + t with B a rotation: the eye is where view is zero.
      frame.eye[0] = -(m[0] * m[9] + m[1] * m[10] + m[2] * m[11]);
      frame.eye[1] = -(m[3] * m[9] + m[4] * m[10] + m[5] * m[11]);
      frame.eye[2] = -(m[6] * m[9] + m[7] * m[10] + m[8] * m[11]);
      // The sun or moon of the time of day, else the map's own light, kept above the horizon.
      GraphicsCore_SunTowards(frame.towardsLight, -0.34f);
      frame.numerator = g_projectionDepthNumerator;
      std::copy_n(m, 12, frame.view);
      const auto& viewport = g_renderer->viewport;
      frame.viewport[0] = viewport.scaleX;
      frame.viewport[1] = viewport.scaleY;
      frame.viewport[2] = static_cast<float>(viewport.centerX);
      frame.viewport[3] = static_cast<float>(viewport.centerY);
      // Project() multiplies view x,y by viewport scale * numerator / view z.
      for (int i = 0; i < 3; ++i) {
        frame.right[i] = m[3 * i] / (g_renderer->viewport.scaleX * frame.numerator);
        frame.down[i] = m[3 * i + 1] / (g_renderer->viewport.scaleY * frame.numerator);
      }
      // Snell on the mean plane (positive Y down). The baked waves supply local focusing.
      constexpr float eta = 1.0f / 1.333f;
      const float tx = -eta * frame.towardsLight[0], tz = -eta * frame.towardsLight[2];
      const float ty = std::sqrt(1.0f - tx * tx - tz * tz);
      frame.sunShift[0] = tx / ty;
      frame.sunShift[1] = tz / ty;
      frame.depthDecode[0] = g_projectionDepthOffset;
      frame.depthDecode[1] = 1.0067114f * g_projectionDepthNumerator;
      // Use the time sampled while queuing the water, not the time when it reaches the draw callback.
      frame.seconds = g_clock.seconds;
      frame.strength = g_water;
      frame.tile = g_building.tile;
      Reflections(frame);
      // Panel edits fade in over about half a second instead of jumping.
      static gamecontrol::Eased eased[9];
      const ULONGLONG now = GetTickCount64();
      const auto step = [&](int i, int percent) { return eased[i].Step(percent / 100.f, now, 0.18f); };
      frame.caustics *= step(0, g_preview.caustics);
      frame.foamScale = step(1, g_preview.foam);
      frame.rippleScale = step(2, g_preview.ripples);
      frame.bendScale = step(3, g_preview.refraction);
      frame.reflectionScale = step(4, g_preview.reflections);
      frame.highlightScale = step(5, g_preview.glints);
      frame.wakeScale = step(6, g_preview.wakes);
      frame.floatScale = step(7, g_preview.floating);
      frame.swayScale = step(8, g_preview.swaying);
      // Fog is per vertex, in the specular colour's alpha. DX9's ApplyFog also disables it on unsupported devices.
      frame.fog = g_renderer->fog.enabled == 1 && g_renderer->fog.supported;
      frame.fogColor[0] = ((g_worldOverlayColor >> 16) & 255) / 255.0f;
      frame.fogColor[1] = ((g_worldOverlayColor >> 8) & 255) / 255.0f;
      frame.fogColor[2] = (g_worldOverlayColor & 255) / 255.0f;
      return frame;
    }

    void Publish(void*) {
      auto& published = g_published[RenderLayer_PublishIndex() & 1];
      // Swap, rather than copy, the map and reuse its bucket storage for the next frame.
      if (!g_building.quads.empty() && g_building.frame != g_renderer->frame) g_building.quads.clear();
      published.quads.swap(g_building.quads);
      g_building.quads.clear();
      g_building.frame.reset();
      if (!published.quads.empty()) {
        published.water = CaptureFrame();
        PublishWakes(published.wake, published.water.wakeScale, published.water.floatScale, published.water.swayScale);
        published.water.wake = &published.wake;
      }
      published.runs = 0;
      published.refused = false;
    }

    bool IsQuad(const void* command, void*) {
      // Water cells are 4-vertex commands (DrawQuad refuses others), so the rest skip the original-command lookup.
      if (static_cast<const RenderCommand*>(command)->vertexCount != 4) return false;
      const auto& quads = g_published[RenderLayer_DrawingIndex() & 1].quads;
      return !quads.empty() && quads.Find(RenderLayer_OriginalCommand(command)) != nullptr;
    }

    // A frame without water cells: IsQuad accepts nothing in it.
    bool HasQuads(unsigned published, unsigned) { return !g_published[published & 1].quads.empty(); }

    bool DrawQuad(const RenderLayerDraw& draw, void*) {
      auto& published = g_published[draw.frame->publishedIndex & 1];
      const auto* command = static_cast<const RenderCommand*>(draw.command);
      if (published.refused || command->vertexCount != 4) return false;
      if (!draw.continued && ++published.runs > kMaxRuns) {
        published.refused = true;
        return false;
      }
      const auto* original = static_cast<const RenderCommand*>(RenderLayer_OriginalCommand(command));
      const Corners& corners = *published.quads.Find(original);
      WaterVertex quad[4];
      for (int i = 0; i < 4; ++i) {
        const auto& v = command->vertices[i];
        const auto& p = corners.world[i];
        quad[i] = {p[0], p[1], p[2], corners.shore[i], v.diffuse, v.specular, v.u, v.v};
      }
      if (DrawWaterQuad(draw, published.water, quad)) return true;
      published.refused = true;
      g_unavailable.store(WaterEffectFailed(), std::memory_order_relaxed);
      return false;
    }

    // RENDERERDX12_GPUTIME=1 only: the end of the alpha queues the water quads were drawn in ("before water" is marked
    // by the frame's first quad), so the span covers the water and the sprites between its quads.
    bool GpuTiming() {
      char flag[4] = {};
      return GetEnvironmentVariableA("RENDERERDX12_GPUTIME", flag, sizeof(flag)) && flag[0] == '1';
    }

    void MarkWater(const RenderLayerFrame& frame, RenderLayerStage stage, void*) {
      const auto& published = g_published[frame.publishedIndex & 1];
      if (stage == RenderLayerStage_Alpha && published.runs > 0) RenderLayer_MarkGpu(frame, "water and alpha queues");
    }

    void Release(reshade::api::device* device, void*) {
      ReleaseWaterEffect(device);
      g_unavailable.store(false, std::memory_order_relaxed);
    }
  }

  void OnWaterSubmit(CRenderer&, RenderCommand* command, int flags) {
    if (!g_cell || flags != RSF_ALPHA || command->vertexCount != 4 || command->texture != g_cell->texture) return;
    if (!g_building.useRipples) {
      // BuildWaterPrimitive projected these corners at the partition's water level.
      Corners corners;
      const int start = g_cell->row * g_cell->stride + g_cell->column;
      for (int i = 0; i < 4; ++i) {
        std::copy_n(g_cell->cell->corners[i], 3, corners.world[i]);
        corners.shore[i] = g_shore[start + (i & 1) + (i >> 1) * g_cell->stride];
      }
      g_building.quads[command] = corners;
      RenderLayer_RequestDepth();
      return;
    }
    const float strength = g_water;
    for (int i = 0; i < 4; ++i) {
      auto& v = command->vertices[i];
      const int x = g_cell->column + (i & 1);
      const int z = g_cell->row + (i >> 1);
      const float a = std::sin(x * 0.87f + z * 0.44f - g_clock.rippleA);
      const float b = std::sin(z * 0.96f - x * 0.37f + g_clock.rippleB);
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

  bool InstallWater(const RoHostApi* host) {
    LARGE_INTEGER frequency;
    if (!QueryPerformanceFrequency(&frequency)) return false;
    g_secondsPerCount = 1.0 / frequency.QuadPart;
    PrepareWaterEffect();
    return GraphicsCore_RegisterCleanup(ForgetShore) && InstallWakes(host) &&
           ro::Hook(host, &CWorld::InitializeSpatial, &WorldHook::InitializeSpatialDetour, g_initializeSpatial, kName) &&
           ro::HookVirtual<&GroundGeometry::UpdateWater>(host, &GroundHook::UpdateDetour, g_update, kName) &&
           ro::Hook(host, &GroundGeometry::DrawWaterCell, &GroundHook::DrawDetour, g_draw, kName) &&
           RenderLayer_AddPublishCallback(&Publish, nullptr) && RenderLayer_AddDrawCallback(&DrawQuad, nullptr, &IsQuad) &&
           (RenderLayer_SetDrawDemand(&DrawQuad, &HasQuads), true) &&
           (!GpuTiming() || RenderLayer_AddStageCallback(&MarkWater, nullptr)) &&
           RenderLayer_AddReleaseCallback(&Release, nullptr);
  }
}
