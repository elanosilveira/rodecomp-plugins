// Sparks, Critical and Shockwaves: CGameActor::SpawnDamageDigits fires once per displayed
// hit, before digit splitting. SpellDistortion: CRagEffect::RenderAniClip tracks active spells.
// RenderLayer refracts the alpha stage before adding the sparks, never the interface.
#include "Impact.h"
#include "Effects.h"
#include "GraphicsCoreApi.h"
#include "RenderLayerApi.h"
#include "Client/Mode/GameModeEnums.h"
#include "Client/Mode/CGameMode.h"
#include "Client/Mode/ModeMgr.h"
#include "Contents/Actors/GameActor.h"
#include "Contents/Camera/Camera.h"
#include "Render/Renderer.h"
#include <algorithm>
#include <atomic>
#include <cmath>
#include <vector>
#include <windows.h>

namespace impact {
  namespace {
    using namespace reshade::api;
    const RoHostApi* g_host;
    bool g_sparks, g_critical, g_waves, g_spells;
    std::atomic<bool> g_failed{false};
    struct Point { float x, y, z; };
    struct Hit {
      Point p;
      ULONGLONG start;
      float rotation;
      bool critical;
    } g_hits[48];
    unsigned g_count, g_sequence;
    struct Spell { Point p; float radius, opacity; };
    struct Spells { Spell items[24]; unsigned count; } g_current;
    decltype(&CGameActor::SpawnDamageDigits) g_digits;
    struct ActorHook : CGameActor {
      void Digits(int sender, int damage, std::uint32_t color, int type) {
        (this->*g_digits)(sender, damage, color, type);
        if (damage <= 0 || !render.visible || !render.enabled || g_failed || !RenderLayer_Active()) return;
        if (type != MET_NUMBER && type != MET_NUMBER_HALF && type != MET_NUMBER_CRITICAL) return;
        const bool critical = g_critical && type == MET_NUMBER_CRITICAL;
        if (!critical && !g_sparks && !g_waves) return;
        const auto& p = placement.position;
        const auto now = GetTickCount64();
        unsigned slot = 0;
        for (unsigned i = 0; i < g_count; ++i) {
          auto& hit = g_hits[i];
          // Dual wield and simultaneous strikes at one anchor share one burst.
          if (now - hit.start < 36 && p.x == hit.p.x && p.z == hit.p.z) {
            hit.critical |= critical;
            return;
          }
          if (hit.start < g_hits[slot].start) slot = i;
        }
        if (g_count < _countof(g_hits)) slot = g_count++;
        g_hits[slot] = {{p.x, p.y - 5.f, p.z}, now, (g_sequence++ % 71) * .0885f, critical};
      }
    };

    struct Params { float x,y,z,w; };
    struct Vertex { float u,v,s,t; Params data; };
    using Batch = std::vector<Vertex>;
    struct Frame { Batch distort, sparks; } g_frames[2];
    struct Screen {
      float x, y, scale, iw, ih;
      bool Project(const Point& p, const float* view) {
        float rhw;
        g_renderer->ProjectViewport(&p.x, view, &x, &y, &rhw);
        const auto& vp = g_renderer->viewport;
        if (!(rhw > 0.f) || !vp.width || !vp.height) return false;
        iw = 1.f / vp.width;
        ih = 1.f / vp.height;
        scale = std::min(vp.scaleY * rhw, vp.height * .018f);
        const float extent = 20.f * scale;
        return x > -extent && y > -extent && x < vp.width + extent && y < vp.height + extent;
      }
      void Quad(Batch& batch, float dx, float dy, float c, float s, float w, float h, Params data) const {
        auto emit = [&](float a, float b) {
          batch.push_back({(x + .5f + dx + a*w*c - b*h*s)*iw, (y + .5f + dy + a*w*s + b*h*c)*ih, a, b, data});
        };
        emit(-1,-1); emit(1,-1); emit(-1,1); emit(-1,1); emit(1,-1); emit(1,1);
      }
      void Burst(Frame& frame, const Hit& hit, float t) const {
        const float size = scale * (hit.critical ? 1.45f : 1.f);
        const float fade = 1.f - t;
        if (g_waves) {
          const float r = 11.f * size;
          Quad(frame.distort, 0,0,1,0,r,r,{size*iw, size*ih, .08f + .92f*t, .85f});
        }
        if (hit.critical && t < .55f) {
          const float glow = (1.f - t/.55f);
          const float w = size * (3.f + 6.f*glow);
          const Params gold{1.f,.63f,.12f,glow};
          Quad(frame.sparks,0,0,1,0,w,size,gold);
          Quad(frame.sparks,0,0,0,1,w*.68f,size*.65f,gold);
        }
        if (!g_sparks) return;
        const int n = hit.critical ? 13 : 8;
        for (int i = 0; i < n; ++i) {
          const float angle = hit.rotation + i*2.4f;
          const float c = std::cos(angle), s = std::sin(angle);
          const float reach = (1.f + (1.f-fade*fade)*(5.f + (i*3 % 5))) * size;
          const float halfWidth = std::max(.9f, size*.39f*fade);
          Quad(frame.sparks, reach*c, reach*s + size*3.f*t*t, c,s, size*(.4f + 1.65f*fade), halfWidth,
               {1.f, hit.critical ? .72f : .45f, .12f, fade});
        }
      }
    };

    void Forget() { g_count = g_current.count = 0; }
    void Publish(void*) {
      auto& frame = g_frames[RenderLayer_PublishIndex() & 1];
      frame.distort.clear();
      frame.sparks.clear();
      const unsigned spells = g_current.count;
      g_current.count = 0;
      if ((!spells && !g_count) || g_failed || !RenderLayer_Active()) return;
      auto* game = g_modeMgr.GetGameMode();
      if (!game || !game->camera || !g_renderer) return;
      const auto* view = game->camera->frame.view.values;
      const auto now = GetTickCount64();
      Screen screen;
      for (unsigned i = 0; i < spells; ++i) {
        const auto& spell = g_current.items[i];
        if (!screen.Project(spell.p, view)) continue;
        const float r = spell.radius * screen.scale;
        const float phase = static_cast<float>(now % 62832) * .01f + spell.p.x*.5f;
        screen.Quad(frame.distort,0,0,1,0,r*.78f,r,{screen.iw*r*.048f,screen.ih*r*.048f,phase,-spell.opacity*.78f});
      }
      for (unsigned i = 0; i < g_count;) {
        auto& hit = g_hits[i];
        const float t = static_cast<float>(now-hit.start) / (hit.critical ? 380.f : 280.f);
        if (t >= 1.f) {
          hit = g_hits[--g_count];
          continue;
        }
        if (screen.Project(hit.p, view)) screen.Burst(frame, hit, t);
        ++i;
      }
    }

    RenderLayerProgram *g_refract, *g_glow;
    resource g_copy{};
    resource_view g_view{};
    unsigned g_width, g_height;
    format g_format = format::unknown;
    void Release(device* dev, void*) {
      if (g_view != 0) dev->destroy_resource_view(g_view);
      if (g_copy != 0) dev->destroy_resource(g_copy);
      g_view = {}; g_copy = {};
      if (g_refract) RenderLayer_DestroyProgram(g_refract);
      if (g_glow) RenderLayer_DestroyProgram(g_glow);
      g_refract = g_glow = nullptr;
    }
    bool CopyScene(const RenderLayerFrame& f) {
      if (g_copy == 0) {
        const resource_desc desc(f.width,f.height,1,1,f.format,1,memory_heap::default_,
                                 resource_usage::copy_dest | resource_usage::shader_resource);
        if (!f.device->create_resource(desc,nullptr,resource_usage::shader_resource,&g_copy) ||
            !f.device->create_resource_view(g_copy,resource_usage::shader_resource,
                 resource_view_desc(format_to_default_typed(f.format)),&g_view)) return false;
      }
      return RenderLayer_CopyTarget(f,g_copy);
    }
    bool Draw(const RenderLayerFrame& f, const Batch& batch, RenderLayerProgram*& program,
              const char* source, const char* name, const resource_view* texture) {
      if (!program) {
        const input_element inputs[] = {
          {0,"TEXCOORD",0,format::r32g32b32a32_float,0,0},
          {1,"TEXCOORD",1,format::r32g32b32a32_float,0,offsetof(Vertex,data)},
        };
        std::string errors;
        program = RenderLayer_CreateProgram(f.device,f.format,source,inputs,2,errors,name);
        if (!program || (texture && RenderLayer_Texture(program,"SceneTexture") != 0)) {
          g_host->Log("%s: %s shader unavailable: %s",kName,name,errors.c_str());
          return false;
        }
      }
      RenderLayer_BindPass(program,f,0,nullptr,texture);
      return RenderLayer_Draw(f,batch.data(),static_cast<unsigned>(batch.size()),sizeof(Vertex));
    }
    bool Demand(unsigned index, unsigned stage) {
      const auto& frame = g_frames[index & 1];
      return stage == RenderLayerStage_Alpha && (!frame.distort.empty() || !frame.sparks.empty());
    }
    void Stage(const RenderLayerFrame& f, RenderLayerStage stage, void*) {
      if (!Demand(f.publishedIndex,stage) || g_failed) return;
      if (g_width != f.width || g_height != f.height || g_format != f.format) {
        Release(f.device,nullptr);
        g_width = f.width; g_height = f.height; g_format = f.format;
      }
      const auto& frame = g_frames[f.publishedIndex & 1];
      if ((!frame.distort.empty() && (!CopyScene(f) || !Draw(f,frame.distort,g_refract,kDistortion,"DistortionEffects",&g_view))) ||
          (!frame.sparks.empty() && !Draw(f,frame.sparks,g_glow,kSparks,"Sparks",nullptr))) {
        g_host->Log("%s: scene copy or draw failed; disabling combat effects",kName);
        g_failed = true;
      }
    }
  }

  void AddSpell(float x, float y, float z, float radius, float opacity) {
    if (g_failed || !enhanced::GraphicsCore_InWorldRender() || !RenderLayer_Active()) return;
    for (unsigned i = 0; i < g_current.count; ++i) {
      auto& old = g_current.items[i];
      if (old.p.x == x && old.p.z == z) {
        if (radius*opacity > old.radius*old.opacity) old = {{x,y,z},radius,opacity};
        return;
      }
    }
    if (g_current.count < _countof(g_current.items)) g_current.items[g_current.count++] = {{x,y,z},radius,opacity};
  }

}

RO_PLUGIN_EXPORT bool RoPlugin_Init(const RoHostApi* host) {
  using namespace impact;
  if (host->version < 6) return false;
  g_host = host;
  g_sparks = host->SettingBool(kName,"Sparks");
  g_critical = host->SettingBool(kName,"Critical");
  g_waves = host->SettingBool(kName,"Shockwaves");
  g_spells = host->SettingBool(kName,"SpellDistortion");
  const bool hits = g_sparks || g_critical || g_waves;
  if (!hits && !g_spells) {
    host->Log("%s: all effects off, nothing to do",kName);
    return true;
  }
  host->Log("%s: sparks %d, critical %d, shockwaves %d, spell distortion %d",kName,g_sparks,g_critical,g_waves,g_spells);
  if (g_sparks || g_critical) RenderLayer_PrepareProgram(kSparks,"Sparks");
  if (g_waves || g_spells) RenderLayer_PrepareProgram(kDistortion,"DistortionEffects");
  RenderLayer_SetStageDemand(Stage,Demand);
  return (!hits || ro::Hook(host,&CGameActor::SpawnDamageDigits,&ActorHook::Digits,g_digits,kName)) &&
         (!g_spells || InstallSpells(host)) &&
         enhanced::GraphicsCore_RegisterCleanup(Forget) && RenderLayer_AddPublishCallback(Publish,nullptr) &&
         RenderLayer_AddStageCallback(Stage,nullptr) && RenderLayer_AddReleaseCallback(Release,nullptr);
}
