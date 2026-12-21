// Density and Brightness: publish a field of world-space motes on the game thread. RenderLayer's
// alpha stage tests them against the finished world and sprites without writing depth or touching UI.
#include "RoPlugin.h"
#include "FoliageApi.h"
#include "GraphicsCoreApi.h"
#include "RenderLayerApi.h"
#include "Client/Mode/CGameMode.h"
#include "Client/Mode/ModeMgr.h"
#include "Contents/Camera/Camera.h"
#include "Contents/World/World.h"
#include "Render/Projection/RenderProjection.h"
#include "Render/Renderer.h"
#include "Resource/World/TerrainResource.h"

#include <algorithm>
#include <atomic>
#include <cmath>
#include <vector>

namespace {
  constexpr char kName[] = "AmbientParticles";
  const RoHostApi* g_host;
  float g_density, g_brightness;
  std::atomic<bool> g_failed{false};

  struct Air {
    float r, g, b, density, rise, drift;
  };

  Air Atmosphere() {
    const auto p = Foliage_Place(false);
    if (p.underwater) return {0.33f, 0.88f, 1.f, 1.1f, 42.f, 0.f};
    if (p.snow) return {0.72f, 0.87f, 1.f, 0.8f, -32.f, 1.f};
    if (p.cave) return {0.54f, 0.65f, 1.f, 0.65f, 12.f, 0.f};
    if (!Foliage_Outdoors()) return {1.f, 0.81f, 0.59f, 0.4f, 9.f, 0.f};
    if (p.sand) return {1.f, 0.64f, 0.26f, 1.25f, 8.f, 1.55f};
    if (p.swamp) return {0.52f, 1.f, 0.55f, 1.2f, 19.f, 0.5f};
    if (p.leaves == 2) return {1.f, 0.65f, 0.78f, 1.f, -13.f, 1.f};
    return {1.f, 0.86f, 0.43f, 1.f, 14.f, 1.f};
  }

  // Each site has its own clock and sequence. Visiting another tile, turning or zooming never
  // reseeds the surviving sites. A site changes position only at zero intensity.
  unsigned Mix(unsigned n) {
    n ^= n >> 16;
    n *= 0x7feb352du;
    n ^= n >> 15;
    n *= 0x846ca68bu;
    return n ^ (n >> 16);
  }
  float Unit(unsigned n) { return float(n >> 8) * (1.f / 16777216.f); }

  struct Vertex {
    float x, y, depth, u;
    float r, g, b, v;
  };
  std::vector<Vertex> g_slots[2];

  void Publish(void*) {
    auto& out = g_slots[RenderLayer_PublishIndex() & 1];
    out.clear();
    if (g_failed || !g_renderer || !RenderLayer_Active()) return;
    auto* mode = g_modeMgr.GetGameMode();
    if (!mode || !mode->camera || !mode->scene || !mode->scene->player || !mode->scene->terrain) return;
    const auto& vp = g_renderer->viewport;
    if (!vp.width || !vp.height) return;
    const auto& terrain = *mode->scene->terrain;
    const float halfX = float(terrain.width) * terrain.cellSize * 0.5f;
    const float halfZ = float(terrain.height) * terrain.cellSize * 0.5f;
    const auto& centre = mode->camera->camera.target;
    const auto* m = mode->camera->frame.view.values;
    const float fx = g_projectionDepthNumerator * vp.scaleX;
    const float fy = g_projectionDepthNumerator * vp.scaleY;
    const float farScale = 1.0067114f * g_projectionDepthNumerator;
    const float dx = 2.f / vp.width, dy = 2.f / vp.height;
    const double now = Foliage_Seconds();
    const Air air = Atmosphere();
    const auto wind = Foliage_WindAt(now);
    const float drift = Foliage_SharedWind() ? air.drift * wind.strength : 0.f;
    const float night = enhanced::GraphicsCore_SkyNight();
    const float red = air.r * (1.f - night * 0.46f);
    const float green = air.g * (1.f - night * 0.08f);
    const float blue = air.b + night * (1.f - air.b);
    const float density = g_density * air.density;
    const int sites = int(std::ceil(density));
    constexpr float tile = 80.f, radius = 390.f;
    // One extra ring covers wind displacement even at double wind strength.
    const int cx = int(std::floor(centre.x / tile)), cz = int(std::floor(centre.z / tile));
    for (int j = cz - 6; j <= cz + 6; ++j) {
      for (int i = cx - 6; i <= cx + 6; ++i) {
        const unsigned key = Mix(unsigned(i) * 0x9e3779b9u + unsigned(j) * 0x85ebca6bu);
        for (int s = 0; s < sites; ++s) {
          const unsigned site = Mix(key + s);
          if (s + Unit(site) >= density) continue;
          const double clock = now / (8.0 + 6.0 * Unit(Mix(site + 1))) + Unit(Mix(site + 2));
          const unsigned seed = Mix(site + unsigned(clock) * 0x27d4eb2du);
          const float age = float(clock - std::floor(clock));
          const float x0 = (i + Unit(seed)) * tile, z0 = (j + Unit(Mix(seed + 1))) * tile;
          if (std::abs(x0) >= halfX || std::abs(z0) >= halfZ) continue;
          const float phase = Unit(Mix(seed + 2)) * 6.2831853f;
          const float a = phase + 7.f * age;
          const float travel = (age - 0.5f) * 42.f * drift;
          const float x = x0 + wind.x * travel + 4.f * std::sin(a);
          const float z = z0 + wind.z * travel + 5.f * std::cos(a * 1.23f);
          const float rx = x - centre.x, rz = z - centre.z;
          const float range = (rx * rx + rz * rz) / (radius * radius);
          if (range >= 1.f) continue;
          // Anchor height at the site, not under the moving mote: crossing a cliff must not snap it up.
          const float y = terrain.Height(x0, z0) - 30.f - 93.f * Unit(Mix(seed + 3))
                        - air.rise * (age - 0.5f) + 3.f * std::sin(a * 1.7f);
          const float vz = x*m[2] + y*m[5] + z*m[8] + m[11];
          if (vz <= g_projectionDepthOffset) continue;
          const float inv = 1.f / vz;
          const float depth = farScale * (1.f - g_projectionDepthOffset * inv);
          if (depth >= 1.f) continue;
          const float px = vp.clipCenterX + 0.5f + (x*m[0] + y*m[3] + z*m[6] + m[9]) * fx * inv;
          const float py = vp.clipCenterY + 0.5f + (x*m[1] + y*m[4] + z*m[7] + m[10]) * fy * inv;
          const float size = std::clamp((1.2f + 2.f * Unit(Mix(seed + 4))) * fx * inv, 3.f, 16.f);
          if (px < -size || px > vp.width + size || py < -size || py > vp.height + size) continue;
          const float pulse = 0.66f + 0.34f * std::sin(phase + age * 19.f);
          const float fade = 4.f * age * (1.f - age);
          const float light = g_brightness * pulse * fade * fade * std::min(1.f, (1.f - range) * 2.f);
          auto emit = [&](float u, float v) {
            out.push_back({(px + u * size) * dx - 1.f, 1.f - (py + v * size) * dy, depth, u,
                           red * light, green * light, blue * light, v});
          };
          emit(-1,-1); emit(1,-1); emit(-1,1);
          emit(-1,1); emit(1,-1); emit(1,1);
        }
      }
    }
    if (!out.empty()) RenderLayer_RequestDepth();
  }

  constexpr char kShader[] = R"(
struct Mote { float4 position : SV_Position; float2 uv : TEXCOORD0; float3 tint : TEXCOORD1; };
Mote VS(float4 pointU : TEXCOORD0, float4 tintV : TEXCOORD1) {
  Mote o;
  o.position = float4(pointU.xyz, 1.0);
  o.uv = float2(pointU.w, tintV.w);
  o.tint = tintV.xyz;
  return o;
}
float4 PS(Mote i) : SV_Target {
  float r2 = dot(i.uv, i.uv);
  float glow = saturate(1.0 - r2);
  float core = exp2(-38.0 * r2);
  return float4(saturate(i.tint * (core + 0.14 * glow * glow * glow)), 0.0);
}
technique AmbientParticles {
  pass { VertexShader = VS; PixelShader = PS; BlendEnable = true; SrcBlend = INVDESTCOLOR; DestBlend = ONE; RenderTargetWriteMask = 7; }
}
)";
  RenderLayerProgram* g_program;
  void Release(reshade::api::device*, void*) {
    if (g_program) RenderLayer_DestroyProgram(g_program);
    g_program = nullptr;
  }
  bool Demand(unsigned index, unsigned stage) {
    return stage == RenderLayerStage_Alpha && !g_slots[index & 1].empty();
  }
  void Draw(const RenderLayerFrame& frame, RenderLayerStage stage, void*) {
    using namespace reshade::api;
    if (!Demand(frame.publishedIndex, stage) || g_failed) return;
    if (!g_program) {
      const input_element inputs[] = {
        {0, "TEXCOORD", 0, format::r32g32b32a32_float, 0, offsetof(Vertex, x)},
        {1, "TEXCOORD", 1, format::r32g32b32a32_float, 0, offsetof(Vertex, r)},
      };
      std::string errors;
      g_program = RenderLayer_CreateProgram(frame.device, frame.format, kShader, inputs, 2, errors, kName);
      if (!g_program) {
        g_host->Log("%s: particle shader unavailable: %s", kName, errors.c_str());
        g_failed = true;
        return;
      }
    }
    if (!RenderLayer_BindPassDepth(g_program, frame, 0, nullptr, nullptr)) return;
    const auto& vertices = g_slots[frame.publishedIndex & 1];
    if (!RenderLayer_Draw(frame, vertices.data(), unsigned(vertices.size()), sizeof(Vertex))) {
      g_host->Log("%s: particle draw failed; disabling particles", kName);
      g_failed = true;
    }
  }
}

RO_PLUGIN_EXPORT bool RoPlugin_Init(const RoHostApi* host) {
  if (host->version < 6) return false;
  g_host = host;
  const auto density = host->SettingInt(kName, "Density");
  const auto brightness = host->SettingInt(kName, "Brightness");
  if (!density || !brightness) {
    host->Log("%s: particles off, nothing to do", kName);
    return true;
  }
  g_density = float(density) * 0.05f;
  g_brightness = float(brightness) * 0.008f;
  host->Log("%s: density %lld%%, brightness %lld%%", kName, density, brightness);
  RenderLayer_PrepareProgram(kShader, kName);
  RenderLayer_SetStageDemand(Draw, Demand);
  return RenderLayer_AddPublishCallback(Publish, nullptr) && RenderLayer_AddStageCallback(Draw, nullptr) &&
         RenderLayer_AddReleaseCallback(Release, nullptr);
}
