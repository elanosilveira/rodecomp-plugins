// VolumetricLighting lights opaque surfaces through the current shadow mask before sprites, and
// ray-marches RealTimeShadows' sun depth map for beams (screen-space shafts when it is absent).
// RenderLayer's alpha stage sees trees, roofs and actors but not the UI. VolumetricLighting
// samples towards the shared sun. DistanceHaze, HeightHaze and Mist use the same depth and
// camera snapshot; the mist moves in map coordinates even when world geometry is replayed.
#include "RoPlugin.h"
#include "GraphicsCoreApi.h"
#include "CameraProjection.h"
#include "RenderLayerApi.h"
#include "AtmosphereShader.h"
#include "Client/Mode/CGameMode.h"
#include "Client/Mode/ModeMgr.h"
#include "Contents/Camera/Camera.h"
#include "Render/Projection/RenderProjection.h"
#include "Render/Renderer.h"
#include <algorithm>
#include <atomic>
#include <cmath>
#include <vector>

namespace {
  using namespace reshade::api;
  constexpr char kName[] = "Atmosphere";
  const RoHostApi* g_host;
  float g_strength[4];
  std::atomic<bool> g_failed{false};
  struct Published {
    float air[14][4];
    bool active;
  } g_slots[2];

  void Publish(void*) {
    auto& slot = g_slots[RenderLayer_PublishIndex() & 1];
    slot.active = false;
    if (g_failed || !g_renderer || !RenderLayer_Active()) return;
    const auto* game = g_modeMgr.GetGameMode();
    if (!game || !game->camera || !game->camera->scene) return;
    const auto& vp = g_renderer->viewport;
    if (!vp.width || !vp.height || !vp.scaleX || !vp.scaleY || !g_projectionDepthNumerator) return;
    const auto& view = *game->camera;
    const auto& target = view.camera.target;
    const auto* m = view.frame.view.values;
    const float focus = target.x*m[2] + target.y*m[5] + target.z*m[8] + m[11];
    if (focus <= 0.f) return;
    auto& a = slot.air;
    a[0][0] = g_projectionDepthNumerator * vp.scaleX / vp.width;
    a[0][1] = g_projectionDepthNumerator * vp.scaleY / vp.height;
    a[0][2] = (vp.clipCenterX + 0.5f) / vp.width;
    a[0][3] = (vp.clipCenterY + 0.5f) / vp.height;
    a[1][2] = g_projectionDepthOffset;
    a[1][3] = 1.0067114f * g_projectionDepthNumerator;

    // Invert the linear part of the view; y grows downwards and is relative to the
    // focus plane. Keep absolute x/z so moving the camera does not drag the banks.
    enhanced::PlaneProjection basis, inverse;
    for (int i = 0; i < 3; ++i)
      for (int j = 0; j < 3; ++j) basis.m[i][j] = m[3*j+i];
    if (!basis.Invert(inverse)) return;
    float sun[3];
    enhanced::GraphicsCore_SunTowards(sun, -0.34f);
    const auto& sky = enhanced::GraphicsCore_SkyLook();
    const float night = enhanced::GraphicsCore_SkyNight();
    for (int i = 0; i < 3; ++i) {
      auto& row = a[2+i];
      row[3] = i == 1 ? -target.y : 0.f;
      for (int j = 0; j < 3; ++j) {
        row[j] = static_cast<float>(inverse.m[i][j]);
        row[3] -= row[j] * m[9+j];
      }
      a[5][i] = sun[0]*m[i] + sun[1]*m[i+3] + sun[2]*m[i+6];
      a[7][i] = 0.8f * sky.sky[i] + 0.2f * sky.sun[i];
      a[8][i] = sky.sun[i] * (1.f - 0.65f * night);
    }
    a[5][3] = focus;
    // Warmth follows the sky provider's sun, not the map name or wall clock.
    a[7][3] = std::clamp((sky.sun[0] - sky.sun[2] - 0.15f) * 2.5f, 0.f, 1.f) * (1.f - night);
    std::memcpy(a[6], g_strength, sizeof(g_strength));
    if (g_strength[3]) {
      const double t = GetTickCount64() * 0.001;
      a[9][0] = static_cast<float>(3.0 * std::sin(t * 0.037));
      a[9][1] = static_cast<float>(1.5 * std::cos(t * 0.037));
      a[9][2] = static_cast<float>(std::cos(t * 0.13));
      a[9][3] = static_cast<float>(std::sin(t * 0.13));
    }
    slot.active = true;
    RenderLayer_RequestDepth();
  }

  RenderLayerProgram* g_program;
  std::vector<unsigned char> g_uniforms;
  int g_offset, g_depth, g_shadow, g_sunMap;
  void Release(device*, void*) {
    if (g_program) RenderLayer_DestroyProgram(g_program);
    g_program = nullptr;
    g_failed = false;
  }
  bool Demand(unsigned index, unsigned stage) {
    const auto& slot = g_slots[index & 1];
    return slot.active && (stage == RenderLayerStage_Alpha || (slot.air[6][0] > 0.f && slot.air[7][3] > 0.f));
  }
  void Stage(const RenderLayerFrame& frame, RenderLayerStage stage, void*) {
    if (!Demand(frame.publishedIndex, stage) || g_failed) return;
    const auto mask = RenderLayer_GetShadowMask(frame);
    if (stage == RenderLayerStage_Opaque && mask.texture == 0) return;
    const auto depth = RenderLayer_ReadDepth(frame);
    if (depth == 0) return;
    if (!g_program) {
      const input_element input{0, "TEXCOORD", 0, format::r32g32_float, 0, 0};
      std::string errors;
      g_program = RenderLayer_CreateProgram(frame.device, frame.format, kShader, &input, 1, errors);
      if (!g_program || (g_offset = RenderLayer_Uniform(g_program, "Air")) < 0 ||
          (g_depth = RenderLayer_Texture(g_program, "DepthTexture")) < 0 ||
          (g_shadow = RenderLayer_Texture(g_program, "ShadowTexture")) < 0 ||
          (g_sunMap = RenderLayer_Texture(g_program, "SunMapTexture")) < 0) {
        g_host->Log("%s: shader unavailable: %s", kName, errors.c_str());
        g_failed = true;
        return;
      }
      g_uniforms.resize(RenderLayer_UniformSize(g_program));
      g_host->Log("%s: shader ready", kName);
    }
    auto& a = g_slots[frame.publishedIndex & 1].air;
    a[1][0] = 1.f / frame.width;
    a[1][1] = 1.f / frame.height;
    a[8][3] = mask.texture != 0 ? 1.f : 0.f;
    const auto map = RenderLayer_GetShadowMap(frame);
    std::memcpy(a[10], map.mapU, sizeof(map.mapU));
    std::memcpy(a[11], map.mapV, sizeof(map.mapV));
    std::memcpy(a[12], map.mapZ, sizeof(map.mapZ));
    a[13][0] = map.bias;
    a[13][1] = map.texture != 0 ? 1.f : 0.f;
    std::memcpy(g_uniforms.data() + g_offset, a, sizeof(a));
    resource_view views[3];
    views[g_depth] = depth;
    views[g_shadow] = mask.texture != 0 ? mask.texture : depth;
    views[g_sunMap] = map.texture != 0 ? map.texture : depth;
    RenderLayer_BindPass(g_program, frame, stage == RenderLayerStage_Opaque ? 1 : 0, g_uniforms.data(), views);
    static constexpr float triangle[3][2] = {{0, 0}, {2, 0}, {0, 2}};
    if (!RenderLayer_Draw(frame, triangle, 3, sizeof(triangle[0]))) {
      g_host->Log("%s: draw failed; disabling atmosphere", kName);
      g_failed = true;
    }
  }
}

RO_PLUGIN_EXPORT bool RoPlugin_Init(const RoHostApi* host) {
  if (host->version < 6) return false;
  g_host = host;
  constexpr const char* keys[] = {"VolumetricLighting", "DistanceHaze", "HeightHaze", "Mist"};
  for (int i = 0; i < 4; ++i) g_strength[i] = static_cast<float>(host->SettingInt(kName, keys[i])) / 100.f;
  if (!g_strength[0] && !g_strength[1] && !g_strength[2] && !g_strength[3]) {
    host->Log("%s: all effects off, nothing to do", kName);
    return true;
  }
  host->Log("%s: shafts %.0f%%, distance %.0f%%, lowlands %.0f%%, mist %.0f%%", kName,
            g_strength[0]*100, g_strength[1]*100, g_strength[2]*100, g_strength[3]*100);
  RenderLayer_PrepareProgram(kShader);
  RenderLayer_SetStageDemand(Stage, Demand);
  return RenderLayer_AddPublishCallback(Publish, nullptr) && RenderLayer_AddLateStageCallback(Stage, nullptr) &&
         RenderLayer_AddReleaseCallback(Release, nullptr);
}
