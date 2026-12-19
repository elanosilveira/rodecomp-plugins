// The game side of the trees. C3dActorV1::Draw and C3dActorV2::Draw (hooked) draw a map model; every command its nodes
// queue is taken from the renderer's command pool, so after the original the commands it acquired are the model's.
// For each one whose texture is leaves (Crowns.h Leafy, once per texture name, from the client's own bitmap) and that
// the game draws opaque (not blended: the model fully shown, a texture without alpha), the vertices the game projected
// sway (Sway), and its crown's look is remembered for the frame (Looks). RenderLayer's publish callback hands the
// frame's looks to the draw callback, which draws those commands with the leaf pass (LeafEffect.cpp).
#include "Trees.h"

#include "Crowns.h"

#include "FoliageApi.h"
#include "GraphicsCoreApi.h"
#include "RenderLayerApi.h"

#include "RoPlugin.h"

#include "Client/Mode/CGameMode.h"
#include "Client/Mode/ModeMgr.h"
#include "Contents/Camera/Camera.h"
#include "Contents/Models/ModelActor.h"
#include "Render/Primitives/RenderPrimitive.h"
#include "Render/Primitives/TextureQuad.h"
#include "Render/Projection/RenderProjection.h"
#include "Render/Renderer.h"
#include "Render/Textures/Texture.h"
#include "Resource/Bitmap/BitmapResource.h"
#include "Resource/ResourceMgr.h"
#include "Utility/Threading/CSyncObject.h"

#include <algorithm>
#include <cfloat>
#include <cmath>
#include <cstring>
#include <ctime>
#include <string>
#include <unordered_map>
#include <vector>

namespace trees {
  namespace {
    void (C3dActorV1::*g_drawV1)(const float*, bool);
    void (C3dActorV2::*g_drawV2)(const float*, bool);

    // Each texture's verdict by its name (the same file is the same picture, whichever CTexture holds it).
    std::unordered_map<std::string, bool> g_leafy;

    bool IsLeafy(const CTexture* texture) {
      const char* name = texture->m_name;
      if (!*name) return false;
      const auto found = g_leafy.find(name);
      if (found != g_leafy.end()) return found->second;
      bool leafy = false;
      const char* ext = std::strrchr(name, '.');
      if (ext && (!_stricmp(ext, ".bmp") || !_stricmp(ext, ".tga") || !_stricmp(ext, ".png") || !_stricmp(ext, ".jpg"))) {
        ResourceMgr& resources = ResourceMgr::Instance();
        CSyncObject lock(&resources.m_lock);
        if (auto* bitmap = static_cast<CBitmapRes*>(resources.Load(name))) {
          const BitmapImage& image = bitmap->image;
          // As the game uploads it: magenta is the colour key's hole, and an alpha picture's alpha under a half.
          const unsigned bits = image.alpha ? 0x00F0F0F0u : 0x00F8F8F8u;
          std::vector<std::uint32_t> argb(size_t(image.width) * image.height);
          for (size_t i = 0; i < argb.size(); ++i) {
            const std::uint32_t c = image.pixels[i];
            const bool hole = (c & bits) == (0x00FF00FFu & bits) || (image.alpha && c < 0x80000000u);
            argb[i] = hole ? (c & 0x00FFFFFFu) : (c | 0xFF000000u);
          }
          leafy = Leafy(argb.data(), image.width, image.height);
          if (!bitmap->references) resources.Remove(bitmap);
        }
      }
      g_leafy.emplace(name, leafy);
      if (leafy) g_host->Log("%s: leaves: %s", kName, name);
      return leafy;
    }

    // What the frame's model draws need, read once a frame.
    struct FrameInputs {
      unsigned frame = ~0u;
      bool camera = false;
      float toWorld[12];      // view -> world, row vectors
      float sun[2];           // the way to the sun on the screen
      float through;          // trees::ThroughLight
      Season season = Season::Green;
      float caps = 0.0f;      // the snow on the crowns
      float time = 0.0f;      // the sway's clock
      std::string map;
    } g_inputs;

    using LookMap = std::unordered_map<const RenderCommand*, LeafLook>;
    struct Building {
      LookMap looks;
      unsigned frame = ~0u;
    } g_building;
    struct Published {
      LookMap looks;
      LeafFrame frame;
    } g_published[2];

    bool Invert(const float* m, float* out) {
      const double b[3][3] = {{m[0], m[1], m[2]}, {m[3], m[4], m[5]}, {m[6], m[7], m[8]}};
      const double det = b[0][0] * (b[1][1] * b[2][2] - b[1][2] * b[2][1]) - b[0][1] * (b[1][0] * b[2][2] - b[1][2] * b[2][0]) +
                         b[0][2] * (b[1][0] * b[2][1] - b[1][1] * b[2][0]);
      if (!(std::fabs(det) > 1e-12)) return false;
      double n[3][3];
      for (int i = 0; i < 3; ++i)
        for (int j = 0; j < 3; ++j) {
          const int r0 = (j + 1) % 3, r1 = (j + 2) % 3, c0 = (i + 1) % 3, c1 = (i + 2) % 3;
          n[i][j] = (b[r0][c0] * b[r1][c1] - b[r0][c1] * b[r1][c0]) / det;
        }
      for (int i = 0; i < 3; ++i)
        for (int j = 0; j < 3; ++j) out[3 * i + j] = static_cast<float>(n[i][j]);
      for (int j = 0; j < 3; ++j) out[9 + j] = static_cast<float>(-(m[9] * n[0][j] + m[10] * n[1][j] + m[11] * n[2][j]));
      return true;
    }

    int MonthNow() {
      const std::time_t now = std::time(nullptr);
      std::tm t;
      return localtime_s(&t, &now) == 0 ? t.tm_mon + 1 : 1;
    }

    void ReadInputs() {
      const unsigned frame = g_renderer->frame;
      if (g_inputs.frame == frame) return;
      g_inputs.frame = frame;
      g_inputs.time = Foliage_ShaderTime();
      const CGameMode* mode = g_modeMgr.GetGameMode();
      const CView* view = mode ? mode->camera : nullptr;
      g_inputs.camera = view && Invert(view->frame.view.values, g_inputs.toWorld);
      if (!g_settings.Looks()) return;
      const std::string map = Foliage_MapName();
      if (map != g_inputs.map) {
        g_inputs.map = map;
        const int month = MonthNow();
        g_inputs.season = g_settings.treeSeasons ? SeasonShown(map, month, g_settings.seasons, g_settings.blossom) : Season::Green;
        g_inputs.caps = g_settings.seasons ? SnowCapsOf(SnowIn(WinterOf(map), month)) : 0.0f;
        if (!map.empty()) g_host->Log("%s: %s - the crowns %s", kName, map.c_str(), Word(g_inputs.season));
      }
      // The way to the light on the screen: its part over the ground in the view's x and y.
      float towards[3];
      enhanced::GraphicsCore_SunTowards(towards, -0.05f);
      g_inputs.sun[0] = 0.0f;
      g_inputs.sun[1] = -1.0f;
      if (view) {
        const float* m = view->frame.view.values;
        const float sx = towards[0] * m[0] + towards[2] * m[6], sy = towards[0] * m[1] + towards[2] * m[7];
        const float len = std::sqrt(sx * sx + sy * sy);
        if (len > 1e-4f) g_inputs.sun[0] = sx / len, g_inputs.sun[1] = sy / len;
      }
      const float ground = std::sqrt(towards[0] * towards[0] + towards[2] * towards[2]);
      g_inputs.through = ThroughLight(ground / std::max(-towards[1], 0.05f), 0.0f);
    }

    // The crown's place in the world: its vertices turned back by the camera, their mean.
    bool CrownPlace(const RenderCommand& c, float& x, float& z) {
      const float* m = g_inputs.toWorld;
      const RendererViewport& vp = g_renderer->viewport;
      double sx = 0.0, sz = 0.0;
      int n = 0;
      for (int i = 0; i < c.vertexCount; ++i) {
        const RenderVertex& v = c.vertices[i];
        if (!(v.rhw > 0.0f)) continue;
        const float vz = g_projectionDepthNumerator / v.rhw;
        const float vx = (v.x - vp.centerX) / (v.rhw * vp.scaleX), vy = (v.y - vp.centerY) / (v.rhw * vp.scaleY);
        sx += vx * m[0] + vy * m[3] + vz * m[6] + m[9];
        sz += vx * m[2] + vy * m[5] + vz * m[8] + m[11];
        ++n;
      }
      if (!n) return false;
      x = float(sx / n);
      z = float(sz / n);
      return true;
    }

    // The crowns drawn this frame, for Trees_Crowns (the other plugins' leaves falling from them).
    struct Crowns {
      unsigned frame = ~0u;
      std::vector<TreesCrown> list;
    } g_crowns;

    // A leafy draw's crown in the world: the middle of its box on the screen at its mean depth, turned back by the
    // camera; its radius half the box's width there (1 to 12 units). Boxes under 8 pixels wide are left out.
    void NoteCrown(const RenderCommand& c, float x0, float y0, float x1, float y1) {
      if (g_crowns.frame != g_renderer->frame) {
        g_crowns.list.clear();
        g_crowns.frame = g_renderer->frame;
      }
      if (!g_inputs.camera || g_crowns.list.size() >= kTreesMostCrowns || x1 - x0 < 8.0f) return;
      float rhw = 0.0f;
      for (int i = 0; i < c.vertexCount; ++i) rhw += c.vertices[i].rhw;
      if (!(rhw > 0.0f)) return;
      rhw /= float(c.vertexCount);
      const RendererViewport& vp = g_renderer->viewport;
      const float* m = g_inputs.toWorld;
      const float vz = g_projectionDepthNumerator / rhw;
      const float vx = ((x0 + x1) * 0.5f - vp.centerX) / (rhw * vp.scaleX), vy = ((y0 + y1) * 0.5f - vp.centerY) / (rhw * vp.scaleY);
      TreesCrown crown;
      crown.x = vx * m[0] + vy * m[3] + vz * m[6] + m[9];
      crown.y = vx * m[1] + vy * m[4] + vz * m[7] + m[10];
      crown.z = vx * m[2] + vy * m[5] + vz * m[8] + m[11];
      crown.radius = std::clamp((x1 - x0) * 0.5f / (rhw * vp.scaleX), 1.0f, 12.0f);
      g_crowns.list.push_back(crown);
    }

    void Remember(const RenderCommand& c, float x0, float y0, float x1, float y1) {
      if (x1 - x0 < 2.0f || y1 - y0 < 2.0f) return;
      LeafLook look{{x0, y0, x1, y1}, {g_inputs.sun[0], g_inputs.sun[1]}, g_settings.volume ? 1.0f : 0.0f,
                    g_settings.through ? g_inputs.through : 0.0f, {1.0f, 1.0f, 1.0f}, {1.0f, 1.0f, 1.0f}, 0.0f,
                    PackRimeAndCaps(0.0f, g_inputs.caps)};
      float crown[2];
      if (g_settings.tints && g_inputs.camera && CrownPlace(c, crown[0], crown[1])) {
        const Shade shade = ShadeAt(crown[0], crown[1], g_inputs.season);
        std::copy_n(shade.tint, 3, look.tint);
        std::copy_n(shade.autumn, 3, look.autumn);
        look.turn = PackTurn(shade);
        look.rimeCaps = PackRimeAndCaps(shade.rime, g_inputs.caps);
      }
      if (g_building.frame != g_renderer->frame) {
        g_building.looks.clear();
        g_building.frame = g_renderer->frame;
      }
      g_building.looks[&c] = look;
    }

    // The commands the model queued: [first, last) of the renderer's pool.
    void Treat(const C3dActor& model, size_t first) {
      RenderCommandPool& pool = g_renderer->commands;
      const size_t last = static_cast<size_t>(pool.m_current - pool.m_commands.begin());
      if (last <= first || model.alpha < 255) return;
      ReadInputs();
      for (size_t i = first; i < last; ++i) {
        RenderCommand& c = pool.m_commands[i];
        // Leaves as the game draws a tree's: cut by the alpha test, never blended over.
        if (c.vertexCount < 3 || !c.vertices || !c.texture || c.texture->Format() == TextureFormat::A4R4G4B4 || !IsLeafy(c.texture))
          continue;
        float x0 = FLT_MAX, y0 = FLT_MAX, x1 = -FLT_MAX, y1 = -FLT_MAX;
        for (int k = 0; k < c.vertexCount; ++k) {
          const RenderVertex& v = c.vertices[k];
          x0 = std::min(x0, v.x), x1 = std::max(x1, v.x);
          y0 = std::min(y0, v.y), y1 = std::max(y1, v.y);
        }
        if (g_settings.swing > 0.0f && y1 - y0 > 2.0f)
          for (int k = 0; k < c.vertexCount; ++k) {
            RenderVertex& v = c.vertices[k];
            v.x += SwayAt(v.x, v.y, y1, y1 - y0, g_settings.swing, g_inputs.time);
          }
        NoteCrown(c, x0, y0, x1, y1);
        if (g_settings.Looks() && RenderLayer_Active()) Remember(c, x0, y0, x1, y1);
      }
    }

    bool Wanted() { return g_renderer && enhanced::GraphicsCore_InWorldRender(); }
    size_t Cursor() {
      RenderCommandPool& pool = g_renderer->commands;
      return static_cast<size_t>(pool.m_current - pool.m_commands.begin());
    }

    struct ActorV1Hook : C3dActorV1 {
      void DrawDetour(const float* matrix, bool clip) {
        if (!Wanted()) return (this->*g_drawV1)(matrix, clip);
        const size_t first = Cursor();
        (this->*g_drawV1)(matrix, clip);
        Treat(*this, first);
      }
    };
    struct ActorV2Hook : C3dActorV2 {
      void DrawDetour(const float* matrix, bool clip) {
        if (!Wanted()) return (this->*g_drawV2)(matrix, clip);
        const size_t first = Cursor();
        (this->*g_drawV2)(matrix, clip);
        Treat(*this, first);
      }
    };

    void Publish(void*) {
      Published& out = g_published[RenderLayer_PublishIndex() & 1];
      if (!g_renderer || g_building.frame != g_renderer->frame) g_building.looks.clear();
      out.looks.swap(g_building.looks);
      g_building.looks.clear();
      g_building.frame = ~0u;
      if (out.looks.empty()) return;
      out.frame.fog = g_renderer->fog.enabled == 1 && g_renderer->fog.supported;
      out.frame.fogColor[0] = ((g_worldOverlayColor >> 16) & 255) / 255.0f;
      out.frame.fogColor[1] = ((g_worldOverlayColor >> 8) & 255) / 255.0f;
      out.frame.fogColor[2] = (g_worldOverlayColor & 255) / 255.0f;
      RenderLayer_RequestDepth();
    }

    bool IsLeaves(const void* command, void*) {
      const LookMap& looks = g_published[RenderLayer_DrawingIndex() & 1].looks;
      return !looks.empty() && looks.count(static_cast<const RenderCommand*>(RenderLayer_OriginalCommand(command)));
    }

    // A frame without leaves: IsLeaves accepts nothing in it.
    bool HasLeaves(unsigned published, unsigned) { return !g_published[published & 1].looks.empty(); }

    bool Draw(const RenderLayerDraw& draw, void*) {
      const Published& in = g_published[draw.frame->publishedIndex & 1];
      const auto found = in.looks.find(static_cast<const RenderCommand*>(RenderLayer_OriginalCommand(draw.command)));
      return found != in.looks.end() && DrawLeaves(draw, in.frame, found->second);
    }

    void Release(reshade::api::device* device, void*) { ReleaseLeafEffect(device); }
  }

  unsigned CrownsNow(TreesCrown* out, unsigned most) {
    // This frame's crowns, or the last frame's when asked after the renderer moved on to the next.
    if (!g_renderer || g_renderer->frame - g_crowns.frame > 1u) return 0;
    const unsigned n = static_cast<unsigned>(std::min<size_t>(most, g_crowns.list.size()));
    std::copy_n(g_crowns.list.begin(), n, out);
    return n;
  }

  extern "C" TREES_API unsigned Trees_Crowns(TreesCrown* out, unsigned most) { return CrownsNow(out, most); }

  bool InstallTrees(const RoHostApi* host) {
    if (!ro::HookVirtual<&C3dActorV1::Draw>(host, &ActorV1Hook::DrawDetour, g_drawV1, kName) ||
        !ro::HookVirtual<&C3dActorV2::Draw>(host, &ActorV2Hook::DrawDetour, g_drawV2, kName))
      return false;
    if (!RenderLayer_AddDrawCallback(&Draw, nullptr, &IsLeaves)) return false;
    RenderLayer_SetDrawDemand(&Draw, &HasLeaves);
    if (!g_settings.Looks()) return true;
    PrepareLeafEffect();
    return RenderLayer_AddPublishCallback(&Publish, nullptr) && RenderLayer_AddReleaseCallback(&Release, nullptr);
  }
}
