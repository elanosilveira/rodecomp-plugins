// Strength and Radius control shading at the late opaque stage, after shadow restoration but
// before any sprites, water or interface. Samples fixes the shader's work per pixel. No exe hooks.
#include "RoPlugin.h"
#include "RenderLayerApi.h"
#include "OcclusionShader.h"
#include "Client/Mode/ModeMgr.h"
#include "Render/Projection/RenderProjection.h"
#include "Render/Renderer.h"
#include <atomic>
#include <string>
#include <vector>

namespace {
  using namespace reshade::api;
  constexpr const char* kName = "AmbientOcclusion";
  const RoHostApi* g_host;
  std::string g_source;
  float g_radius, g_strength;
  std::atomic<bool> g_failed{false};
  struct Camera {
    float fx, fy, cx, cy;
    float pixelX, pixelY, offset, inverseScale;
    float radius, inverseRadiusSquared, strength, padding;
  } g_slots[2];

  void Publish(void*) {
    auto& c = g_slots[RenderLayer_PublishIndex() & 1];
    c = {};
    if (g_failed || !g_renderer || !g_modeMgr.GetGameMode() || !RenderLayer_Active()) return;
    const auto& vp = g_renderer->viewport;
    if (!vp.width || !vp.height || !vp.scaleX || !vp.scaleY || !g_projectionDepthNumerator) return;
    c.fx = g_projectionDepthNumerator * vp.scaleX / vp.width;
    c.fy = g_projectionDepthNumerator * vp.scaleY / vp.height;
    c.cx = (vp.clipCenterX + 0.5f) / vp.width;
    c.cy = (vp.clipCenterY + 0.5f) / vp.height;
    c.offset = g_projectionDepthOffset;
    c.inverseScale = 1.f / (1.0067114f * g_projectionDepthNumerator);
    c.radius = g_radius;
    c.inverseRadiusSquared = 1.f / (g_radius * g_radius);
    c.strength = g_strength;
    RenderLayer_RequestDepth();
  }

  bool Demand(unsigned index, unsigned stage) {
    return stage == RenderLayerStage_Opaque && g_slots[index & 1].strength > 0.f;
  }

  RenderLayerProgram* g_program;
  int g_offset;
  std::vector<unsigned char> g_uniforms;
  void Release(device*, void*) {
    if (g_program) RenderLayer_DestroyProgram(g_program);
    g_program = nullptr;
    g_failed = false;
  }

  void Stage(const RenderLayerFrame& frame, RenderLayerStage stage, void*) {
    if (!Demand(frame.publishedIndex, stage) || g_failed) return;
    const auto depth = RenderLayer_ReadDepth(frame);
    if (depth == 0) return;
    if (!g_program) {
      const input_element inputs[] = {{0, "TEXCOORD", 0, format::r32g32_float, 0, 0}};
      std::string errors;
      g_program = RenderLayer_CreateProgram(frame.device, frame.format, g_source.c_str(), inputs, 1, errors);
      if (!g_program || (g_offset = RenderLayer_Uniform(g_program, "Camera")) < 0 ||
          RenderLayer_Texture(g_program, "DepthTexture") != 0) {
        g_host->Log("%s: shader unavailable: %s", kName, errors.c_str());
        g_failed = true;
        return;
      }
      g_uniforms.resize(RenderLayer_UniformSize(g_program));
      g_host->Log("%s: shader ready", kName);
    }
    auto& c = g_slots[frame.publishedIndex & 1];
    c.pixelX = 1.f / frame.width;
    c.pixelY = 1.f / frame.height;
    std::memcpy(g_uniforms.data() + g_offset, &c, sizeof(c));
    constexpr float triangle[3][2] = {{-1.f, 1.f}, {3.f, 1.f}, {-1.f, -3.f}};
    RenderLayer_MarkGpu(frame, "before ambient occlusion");
    RenderLayer_BindPass(g_program, frame, 0, g_uniforms.data(), &depth);
    if (!RenderLayer_Draw(frame, triangle, 3, sizeof(triangle[0]))) {
      g_host->Log("%s: draw failed; disabling occlusion", kName);
      g_failed = true;
    }
    RenderLayer_MarkGpu(frame, "ambient occlusion");
  }
}

RO_PLUGIN_EXPORT bool RoPlugin_Init(const RoHostApi* host) {
  if (host->version < 6) return false;
  g_host = host;
  g_strength = static_cast<float>(host->SettingInt(kName, "Strength")) / 100.f;
  if (!g_strength) {
    host->Log("%s: shading off, nothing to do", kName);
    return true;
  }
  g_radius = 5.f * static_cast<float>(host->SettingFloat(kName, "Radius")); // One walkable cell is five world units.
  const int samples = static_cast<int>(host->SettingInt(kName, "Samples"));
  g_source = "#define SAMPLE_COUNT " + std::to_string(samples) + "\n" + kShader;
  RenderLayer_PrepareProgram(g_source.c_str());
  host->Log("%s: %.0f%% strength, %.2f cells, %d samples", kName, g_strength * 100.f, g_radius / 5.f, samples);
  RenderLayer_SetStageDemand(Stage, Demand);
  return RenderLayer_AddPublishCallback(Publish, nullptr) && RenderLayer_AddLateStageCallback(Stage, nullptr) &&
         RenderLayer_AddReleaseCallback(Release, nullptr);
}
