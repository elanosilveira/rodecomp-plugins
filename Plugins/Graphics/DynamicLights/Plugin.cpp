// Rim: CGameActor::SetRenderInfo supplies the visible player and monster bounds. SpellLight:
// CRagEffect::RenderAniClip supplies visible spell anchors. RenderLayer draws their light together
// after the world sprites, before additive effects and UI. Neither hook changes the game's drawing.
#include "Lighting.h"
#include "LightingShader.h"
#include "GraphicsCoreApi.h"
#include "RenderLayerApi.h"
#include "Client/Mode/CGameMode.h"
#include "Client/Mode/ModeMgr.h"
#include "Contents/Camera/Camera.h"
#include "Render/Projection/RenderProjection.h"
#include "Render/Renderer.h"
#include <algorithm>
#include <atomic>
#include <cmath>
#include <vector>

namespace lighting {
  namespace {
    using namespace reshade::api;
    const RoHostApi* g_host;
    float g_rim, g_spell;
    std::atomic<bool> g_failed{false};
    struct Vertex {
      float u, v;
      float x, y, z, radius;
      float red, green, blue, rim;
    };
    struct Frame {
      std::vector<Vertex> vertices;
      float camera[16];
      unsigned actors = 0;
    } g_slots[2];
    struct Light {
      Vertex vertex;
      float priority;
    };
    constexpr unsigned kBudget = 24;
    struct Collection {
      Frame frame;
      float view[12], night, sun[3];
      Light lights[kBudget];
      unsigned count = 0;
      int number = -1;
      bool ready = false;
    } g_scene;

    bool Begin() {
      if (!g_renderer || g_failed || !enhanced::GraphicsCore_InWorldRender() || !RenderLayer_Active()) return false;
      auto& s = g_scene;
      if (s.ready && s.number == g_renderer->frame) return true;
      auto* game = g_modeMgr.GetGameMode();
      const auto& vp = g_renderer->viewport;
      if (!game || !game->camera || !vp.width || !vp.height) return false;
      s.frame.vertices.clear();
      s.frame.actors = ~0u;
      s.count = 0;
      s.number = g_renderer->frame;
      s.ready = true;
      std::copy_n(game->camera->frame.view.values, 12, s.view);
      float* c = s.frame.camera;
      c[0] = g_projectionDepthNumerator * vp.scaleX / vp.width;
      c[1] = g_projectionDepthNumerator * vp.scaleY / vp.height;
      c[2] = (vp.clipCenterX + 0.5f) / vp.width;
      c[3] = (vp.clipCenterY + 0.5f) / vp.height;
      c[6] = g_projectionDepthOffset;
      c[7] = 1.0067114f * g_projectionDepthNumerator;
      float sun[3];
      enhanced::GraphicsCore_SunTowards(sun, -0.34f);
      const auto* m = s.view;
      float dx = sun[0]*m[0] + sun[1]*m[3] + sun[2]*m[6];
      float dy = sun[0]*m[1] + sun[1]*m[4] + sun[2]*m[7];
      const float len = std::max(0.1f, std::hypot(dx, dy));
      c[8] = dx / len;
      c[9] = dy / len;
      s.night = enhanced::GraphicsCore_SkyNight();
      const auto& look = enhanced::GraphicsCore_SkyLook();
      for (int i = 0; i < 3; ++i) s.sun[i] = look.sun[i];
      return true;
    }

    Vertex Project(float x, float y, float z) {
      const auto* m = g_scene.view;
      Vertex v{};
      v.x = x*m[0] + y*m[3] + z*m[6] + m[9];
      v.y = x*m[1] + y*m[4] + z*m[7] + m[10];
      v.z = x*m[2] + y*m[5] + z*m[8] + m[11];
      if (v.z > 0) {
        const float* c = g_scene.frame.camera;
        v.u = c[2] + v.x * c[0] / v.z;
        v.v = c[3] + v.y * c[1] / v.z;
      }
      return v;
    }

    void Quad(Vertex v, float w, float above, float below) {
      const float l = std::max(0.f, v.u-w), r = std::min(1.f, v.u+w);
      const float t = std::max(0.f, v.v-above), b = std::min(1.f, v.v+below);
      if (l >= r || t >= b) return;
      auto& out = g_scene.frame.vertices;
      auto emit = [&](float u, float y) { v.u = u; v.v = y; out.push_back(v); };
      emit(l,t); emit(r,t); emit(l,b); emit(l,b); emit(r,t); emit(r,b);
    }

    void FinishLights() {
      auto& s = g_scene;
      if (!s.count) return;
      s.frame.actors = static_cast<unsigned>(s.frame.vertices.size());
      for (unsigned i = 0; i < s.count; ++i) {
        const auto& v = s.lights[i].vertex;
        const float extent = v.radius / std::max(1.f, v.z - v.radius);
        const float w = extent * (s.frame.camera[0] + std::abs(v.u - s.frame.camera[2]));
        const float h = extent * (s.frame.camera[1] + std::abs(v.v - s.frame.camera[3]));
        Quad(v, w, h, h);
      }
      s.count = 0;
    }

    bool Current() { return g_scene.ready && g_renderer && g_scene.number == g_renderer->frame; }
    void Forget() {
      g_scene.ready = false;
    }
    void Publish(void*) {
      auto& dst = g_slots[RenderLayer_PublishIndex() & 1];
      dst.vertices.clear();
      if (Current() && !g_failed) {
        FinishLights();
        std::swap(dst, g_scene.frame);
        if (!dst.vertices.empty()) RenderLayer_RequestDepth();
      }
      g_scene.ready = false;
    }

    RenderLayerProgram* g_program;
    std::vector<unsigned char> g_uniforms;
    int g_offset, g_shadow;
    void Release(device*, void*) {
      if (g_program) RenderLayer_DestroyProgram(g_program);
      g_program = nullptr;
    }
    bool Demand(unsigned index, unsigned stage) {
      return stage == RenderLayerStage_Alpha && !g_slots[index & 1].vertices.empty();
    }
    void Stage(const RenderLayerFrame& frame, RenderLayerStage stage, void*) {
      if (!Demand(frame.publishedIndex, stage) || g_failed) return;
      const resource_view depth = RenderLayer_ReadDepth(frame);
      if (depth == 0) return;
      if (!g_program) {
        const input_element inputs[] = {
          {0, "TEXCOORD", 0, format::r32g32_float, 0, offsetof(Vertex, u)},
          {1, "TEXCOORD", 1, format::r32g32b32a32_float, 0, offsetof(Vertex, x)},
          {2, "TEXCOORD", 2, format::r32g32b32a32_float, 0, offsetof(Vertex, red)},
        };
        std::string errors;
        g_program = RenderLayer_CreateProgram(frame.device, frame.format, kShader, inputs, 3, errors, "Lighting");
        if (!g_program || (g_offset = RenderLayer_Uniform(g_program, "Camera")) < 0 || RenderLayer_Texture(g_program, "DepthTexture") != 0 ||
            (g_shadow = RenderLayer_Texture(g_program, "ShadowTexture")) < 0) {
          g_host->Log("%s: lighting shader unavailable: %s", kName, errors.c_str());
          g_failed = true;
          Release(frame.device, nullptr);
          return;
        }
        g_uniforms.resize(RenderLayer_UniformSize(g_program));
        g_host->Log("%s: lighting shader ready", kName);
      }
      auto& data = g_slots[frame.publishedIndex & 1];
      float* c = data.camera;
      c[4] = 1.f / frame.width;
      c[5] = 1.f / frame.height;
      const float width = std::max(2.f, frame.height / 300.f);
      c[10] = width * c[4]; c[11] = width * c[5];
      const auto mask = RenderLayer_GetShadowMask(frame);
      c[12] = mask.texture != 0 ? 1.f : 0.f;
      std::memcpy(g_uniforms.data() + g_offset, c, sizeof(data.camera));
      resource_view views[2];
      views[0] = depth;
      views[g_shadow] = mask.texture != 0 ? mask.texture : depth;
      // Keep sun rims in the graded world. At night, combine spells with torchlight so
      // the same surface is lifted just once, even where several lights overlap.
      const unsigned total = static_cast<unsigned>(data.vertices.size());
      auto* pool = data.actors < total ? enhanced::GraphicsCore_TorchPool(frame) : nullptr;
      const unsigned direct = pool ? data.actors : total;
      bool ok = true;
      if (direct) {
        RenderLayer_BindPass(g_program, frame, 0, g_uniforms.data(), views);
        ok = RenderLayer_Draw(frame, data.vertices.data(), direct, sizeof(Vertex));
      }
      if (pool && ok) {
        RenderLayer_BindPassTo(g_program, frame, 1, pool, g_uniforms.data(), views);
        ok = RenderLayer_Draw(frame, data.vertices.data() + direct, total - direct, sizeof(Vertex));
      }
      if (!ok) {
        g_host->Log("%s: light draw failed; disabling lighting", kName);
        g_failed = true;
      }
    }
  }

  void AddActor(float x, float y, float z, float halfWidth, float height) {
    if (!Begin()) return;
    Vertex v = Project(x, y, z);
    if (v.z <= 0) return;
    v.radius = -(height + 0.00015f * v.z * v.z);
    // A brighter key on the silhouette, not on the entire sprite. Leave headroom for spells.
    // Take the hue of the sky provider's sun so sunset rims turn gold and moonlit rims blue.
    // A low sun backlights silhouettes most; warmth (red over blue) stands in for elevation.
    const float n = g_scene.night, * sun = g_scene.sun;
    const float low = std::clamp((sun[0] - sun[2]) * 2.f, 0.f, 1.f) * (1.f - n);
    // Only a bright sun earns a visible highlight: overcast, dusk and indoor light fade it out.
    const float lum = 0.3f * sun[0] + 0.59f * sun[1] + 0.11f * sun[2];
    const float bright = std::clamp((lum - 0.45f) * 2.5f, 0.f, 1.f) * (1.f - n) + 0.3f * n;
    // Subtle by default: at noon with Rim at 32% the edge gains about a fifth of the sun colour.
    const float key = g_rim * 0.7f * (1.f + 0.6f * low) * bright;
    v.red = key * (sun[0] * (1.f - n) + 0.45f * n);
    v.green = key * (sun[1] * 0.92f * (1.f - n) + 0.62f * n);
    v.blue = key * (sun[2] * 0.72f * (1.f - n) + 1.0f * n);
    const float* c = g_scene.frame.camera;
    v.rim = std::max(0.001f, halfWidth * c[0] / v.z);
    Quad(v, (halfWidth + 0.5f) * c[0] / v.z, (height + 0.5f) * c[1] / v.z, c[1] / v.z);
  }

  void AddLight(float x, float y, float z, float radius, float red, float green, float blue) {
    if (!Begin()) return;
    Vertex v = Project(x, y, z);
    if (v.z <= 0) return;
    v.radius = radius;
    v.red = red * g_spell; v.green = green * g_spell; v.blue = blue * g_spell;
    v.rim = g_rim * 3.f * 0.42f * 4.35f;
    // Coalesce overlapping casts at one anchor. When crowded keep bright, nearby sources.
    const float score = radius * std::max({red, green, blue}) / v.z;
    auto& s = g_scene;
    unsigned weakest = 0;
    for (unsigned i = 0; i < s.count; ++i) {
      auto& old = s.lights[i];
      const float dx = old.vertex.x-v.x, dy = old.vertex.y-v.y, dz = old.vertex.z-v.z;
      if (dx*dx + dy*dy + dz*dz < 9.f) {
        if (score > old.priority) old = {v, score};
        return;
      }
      if (old.priority < s.lights[weakest].priority) weakest = i;
    }
    if (s.count < kBudget) s.lights[s.count++] = {v, score};
    else if (score > s.lights[weakest].priority) s.lights[weakest] = {v, score};
  }
}

RO_PLUGIN_EXPORT bool RoPlugin_Init(const RoHostApi* host) {
  using namespace lighting;
  if (host->version < 6) return false;
  g_host = host;
  g_rim = static_cast<float>(host->SettingInt(kName, "Rim")) / 100.f;
  g_spell = static_cast<float>(host->SettingInt(kName, "SpellLight")) / 100.f;
  if (!g_rim && !g_spell) {
    host->Log("%s: lights off, nothing to do", kName);
    return true;
  }
  host->Log("%s: rim %.0f%%, spells %.0f%%, up to %u lights", kName, g_rim*100, g_spell*100, kBudget);
  if (g_spell) enhanced::GraphicsCore_RegisterLightPool();
  RenderLayer_PrepareProgram(kShader, "Lighting");
  RenderLayer_SetStageDemand(&Stage, &Demand);
  return (!g_rim || InstallActors(host)) && (!g_spell || InstallSpells(host)) &&
         RenderLayer_AddPublishCallback(Publish, nullptr) && RenderLayer_AddStageCallback(Stage, nullptr) &&
         RenderLayer_AddReleaseCallback(Release, nullptr) && enhanced::GraphicsCore_RegisterCleanup(Forget);
}
