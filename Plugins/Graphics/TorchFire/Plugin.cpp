// Torches (on by default): the map torches' fire drawn anew on DirectX 9 and 12. A map torch is map effect 47
// (EF_TORCH): CRagEffect launches a PP_3DPARTICLE primitive with effect\torch_01, whose frames are a 64x64 glow
// (32-bit image 0) the game blows up into a red blotch and seven 128x128 flame frames (images 1-7) drawn at twice
// their size. CEffectPrim::RenderSegmentSprites2 draws those cells; it is hooked for the primitives of EF_TORCH effects
// only: their cells are read as the original would place them (the quad CRenderObject::DrawQuad would submit), the
// glow is never drawn, the flame is drawn by the game only with Flame off, and each torch is noted for the pass.
// Each torch burns as two overlapping effects (launched every 125 ticks, each lasting 250): both sit at the same map
// place, so they are one torch here, drawn and lit as the two were. Every other primitive goes to the original.
// RenderLayer's publish callback hands each frame's torches over (followed across frames, TorchCore.h Keeper); its
// alpha stage callback draws them (TorchPass.cpp) after the sprites and water, before the additive effects and
// GraphicsCore's colour grading. With a time of day (GraphicsCore's light pool), the light goes into the night light
// pool the grade lights the ungraded picture with (warm, as the lit windows' is), and a world callback, run after
// GraphicsCore's since it depends on it, draws the flames and glow over the graded picture.
// A map may place a torch's effect beside or below the brazier or cup it burns in: once the map's models are loaded, each
// torch is set on the top centre of the model standing right under it, if any (Holders.cpp).
// Light > 0: GroundGeometry::Build (hooked) bakes each map torch's warm light into the ground's lightmap when the map
// loads (Lightmap.cpp), with the pass's falloff; the pass then adds only the rest of the light, which flickers.
// Settings: Torches (on/off), Flame, FlameBrightness, Glow, Light, Flicker. GameControl previews them live; each frame
// hands the pass its own copy (TorchFrame::settings), so the render thread never reads settings being changed.
#include "RoPlugin.h"
#include "../../System/GameControl/GameControlApi.h"
#include <cwchar>
#include <iterator>

#include "Holders.h"
#include "Lightmap.h"
#include "TorchPass.h"

#include "Client/Mode/CGameMode.h"
#include "Client/Mode/ModeMgr.h"
#include "Contents/Effects/Core/EffectTypes.h"
#include "Contents/Effects/Core/RagEffect.h"
#include "Contents/Effects/Primitives/EffectPrim.h"
#include "Contents/World/World.h"
#include "Render/Primitives/SpriteQuad.h"
#include "Render/Projection/RenderProjection.h"
#include "Render/Renderer.h"
#include "Render/Textures/Texture.h"
#include "Resource/Sprites/ActionResource.h"
#include "Resource/Sprites/SpriteResource.h"
#include "Utility/Math/AffineMatrix.h"

#include "GraphicsCoreApi.h"

#include <algorithm>
#include <chrono>
#include <cmath>

namespace torchfire {
  const RoHostApi* g_host;

  namespace {
    void (CEffectPrim::*g_renderSprites)(matrix&);

    struct Building {
      std::vector<Flame> flames;
      std::vector<uint32_t> seeds;
      Projection projection{};
      float viewportWidth = 0;
      unsigned frame = 0;  // g_renderer->frame when gathered
    } g_building;
    TorchFrame g_published[2];
    Keeper g_keeper;
    Settings startup;
    using gamecontrol::ControlKind;

    template<int Settings::*field>
    constexpr gamecontrol::PanelControl Amount(const wchar_t* label, int limit = 200) {
      return {label, ControlKind::Range, nullptr, 0, limit,
              [](CGameMode&) { return g_settings.*field; }, [](CGameMode&, int v) { g_settings.*field = v; }};
    }
    const gamecontrol::PanelControl controls[] = {
      {L"New flame", ControlKind::Toggle, nullptr, 0, 1,
       [](CGameMode&) { return int(g_settings.flame); }, [](CGameMode&, int v) { g_settings.flame = v != 0; }},
      Amount<&Settings::brightness>(L"New flame brightness (%)"), Amount<&Settings::glow>(L"Glow (%)"),
      Amount<&Settings::light>(L"Light (%)"), Amount<&Settings::flicker>(L"Flicker (%)", 100),
      {L"Restore startup values", ControlKind::Action, nullptr, 0, 0, nullptr,
       [](CGameMode&, int) { g_settings = startup; }},
    };
    const gamecontrol::ExtensionPanel panel{L"Torches", L"Map torches only. Brightness applies to the new flame.",
      controls, unsigned(std::size(controls)), [](CGameMode&, wchar_t* text, unsigned size) {
        swprintf_s(text, size, L"%s", g_failed ? L"Renderer unavailable: original torches" :
                   g_settings.flame ? L"New flame" : L"Original flame with custom lighting");
      }};

    double Now() {
      return std::chrono::duration<double>(std::chrono::steady_clock::now().time_since_epoch()).count();
    }

    // A flame of the game's two effects of one torch: the same place, the same seed; the brighter fade kept.
    bool Take(const Flame& f, uint32_t seed) {
      for (size_t i = 0; i < g_building.seeds.size(); ++i)
        if (g_building.seeds[i] == seed) {
          g_building.flames[i].alpha = std::max(g_building.flames[i].alpha, f.alpha);
          return true;
        }
      if (g_building.flames.size() >= kMaxTorches) return false;
      g_building.flames.push_back(f);
      g_building.seeds.push_back(seed);
      return true;
    }

    struct PrimHook : CEffectPrim {
      // The corners CRenderObject::DrawQuad gives a cell's quad (without its half-pixel shift) and its texture
      // coordinates; false when the image is in the sprite atlas (not a texture of its own).
      static bool Corners(const SpriteQuad& quad, Corner out[4]) {
        const auto* texture = static_cast<const CTexture*>(quad.image->surface);
        if (!texture) return false;
        const float u1 = float(texture->ImageWidth()) / float(texture->TextureWidth());
        const float v1 = float(texture->ImageHeight()) / float(texture->TextureHeight());
        float x[4] = {quad.left, quad.right, quad.left, quad.right}, y[4] = {quad.top, quad.top, quad.bottom, quad.bottom};
        if (quad.angle != 0.0f) {
          const float c = ClientCosine(static_cast<int>(quad.angle)), s = ClientSine(static_cast<int>(quad.angle));
          const float hw = (quad.right - quad.left) * 0.5f, hh = (quad.bottom - quad.top) * 0.5f;
          const float mx = quad.left + hw, my = quad.top + hh;
          const float dx[4] = {-hw, hw, -hw, hw}, dy[4] = {-hh, -hh, hh, hh};
          for (int i = 0; i < 4; ++i) {
            x[i] = mx + dx[i] * c - dy[i] * s;
            y[i] = my + dx[i] * s + dy[i] * c;
          }
        }
        const float u[4] = {0.0f, u1, 0.0f, u1}, v[4] = {0.0f, 0.0f, v1, v1};
        const float rhw[4] = {quad.topRhw, quad.topRhw, quad.bottomRhw, quad.bottomRhw};
        for (int i = 0; i < 4; ++i) out[i] = {x[i], y[i], rhw[i], u[i], v[i]};
        return true;
      }

      void RenderSegmentSprites2Detour(matrix& wtm) {
        CRagEffect* master = this->state.master;
        if (!master || master->state.type != EF_TORCH || g_failed || !enhanced::GraphicsCore_InWorldRender() || !RenderLayer_Active() || !g_renderer) {
          (this->*g_renderSprites)(wtm);
          return;
        }
        CSprRes* sprite = this->GetSprite();
        CActRes* action = this->GetActRes();
        if (!sprite || !action) return;
        if (g_building.frame != g_renderer->frame) {
          g_building.flames.clear();
          g_building.seeds.clear();
          g_building.frame = g_renderer->frame;
        }
        const RendererViewport& vp = g_renderer->viewport;
        // The game projects x * numerator / z * scaleX (as Critters and FrameMeasure do): f0 = numerator * scaleX.
        g_building.projection = {g_projectionDepthNumerator * vp.scaleX, g_projectionDepthNumerator * vp.scaleY, float(vp.clipCenterX),
                                 float(vp.clipCenterY), g_projectionDepthOffset};
        g_building.viewportWidth = float(vp.width);
        const float* m = wtm.values;
        // The torch's place: its map effect's (the primitive's master), its seed and its upright line out of the wall.
        float place[3] = {master->placement.position.x, master->placement.position.y, master->placement.position.z};
        const uint32_t seed = SeedAt(place[0], place[2]);
        CGameMode* mode = g_modeMgr.GetGameMode();
        // On a holder: the flame's base set on the holder's top seen on the screen; at the effect's own height (the top
        // too far from it), the game's flame moved across as its place moved.
        bool onTop = false;
        float shiftX = 0.0f, shiftY = 0.0f, topX = 0.0f, topY = 0.0f;
        const float effect[3] = {place[0], place[1], place[2]};
        if (mode && OnHolder(*mode, seed, place)) {
          float x0, y0, r0, r1;
          g_renderer->ProjectViewport(effect, m, &x0, &y0, &r0);
          g_renderer->ProjectViewport(place, m, &topX, &topY, &r1);
          if (r0 > 0.0f && r1 > 0.0f && std::isfinite(topX) && std::isfinite(topY)) {
            onTop = place[1] != effect[1];
            shiftX = topX - x0;
            shiftY = topY - y0;
          } else {
            std::copy(effect, effect + 3, place);
          }
        } else if (mode && mode->scene && mode->scene->ground) {
          OutOfWall(*mode->scene->ground, place);
        }
        const float anchor[3] = {m[0] * place[0] + m[3] * place[1] + m[6] * place[2] + m[9],
                                 m[1] * place[0] + m[4] * place[1] + m[7] * place[2] + m[10],
                                 m[2] * place[0] + m[5] * place[1] + m[8] * place[2] + m[11]};
        const float up[3] = {-m[3], -m[4], -m[5]};  // the world's up (-y) in the view

        for (int seg = 0; seg < this->state.numSegment; ++seg) {
          const EffectPrimitiveRecord& record = this->state.records[seg];
          const vector3d& position = record.position;
          const float depth = position.y * m[5] + m[2] * position.x + m[8] * position.z + m[11];
          float screenX, screenY, reciprocalDepth;
          g_renderer->ProjectViewport(&position.x, m, &screenX, &screenY, &reciprocalDepth);
          float distanceScale = g_renderer->ScaleDistance(reciprocalDepth);
          this->ScaleByMaster(distanceScale);
          const ActionFrame& frame = action->Frame(this->render.previousAnimation, this->render.curMotion);
          for (int index = 0; index < frame.cellCount; ++index) {
            const SpriteFrameCell& cell = frame.Cell(index);
            if (cell.image == -1) continue;
            if (cell.imageType == 1 && cell.image == 0) continue;  // the glow: the pass draws its own
            const SpriteRleImage* image = sprite->images[cell.imageType][cell.image];
            const double scale = double(record.scale) * distanceScale;
            SpriteQuad quad{};
            quad.top = float(cell.y * scale * cell.scaleY + screenY);
            quad.bottom = float(((image->doubleHeight + 1) * image->height + cell.y) * scale * cell.scaleY + screenY);
            const float a = float(cell.x * scale * cell.scaleX + screenX);
            const float b = float(((image->doubleWidth + 1) * image->width + cell.x) * scale * cell.scaleX + screenX);
            quad.left = (cell.mirrored & 1) ? b : a;
            quad.right = (cell.mirrored & 1) ? a : b;
            quad.image = image;
            quad.bottomRhw = 1.0f / ((quad.bottom - screenY) * g_tangent + depth) + 0.0001f;
            quad.topRhw = 1.0f / ((quad.top - screenY) * g_tangent + depth) + 0.0001f;
            quad.color = (this->state.pattern & 0x200) != 0
                           ? (cell.colorChannels.alpha << 24) + (cell.colorChannels.red << 16) + (cell.colorChannels.green << 8) + cell.colorChannels.blue
                           : record.color;
            quad.angle = float(cell.rotation) + this->state.roll;
            Corner corners[4];
            Flame f;
            if (cell.imageType == 1 && Corners(quad, corners) && FlameOf(corners, f)) {
              f.baseX = onTop ? topX : f.baseX + shiftX;
              f.baseY = onTop ? topY : f.baseY + shiftY;
              f.alpha = std::min(1.0f, float(quad.color >> 24) / 240.0f);  // the .act shows the flame at 240
              f.upright = UprightPoints(f, anchor, up, g_building.projection, f.base3, f.tip3);
              if (Take(f, seed) && g_settings.flame) continue;
            }
            // The game's own flame (Flame off, a cell not read, no room): culled and drawn as the original does.
            if (quad.top >= float(vp.height) || quad.bottom <= 0.0f || std::min(quad.left, quad.right) >= float(vp.width) ||
                std::max(quad.left, quad.right) <= 0.0f)
              continue;
            this->DrawQuad(quad, sprite->palette, this->state.renderFlag, 0.0f, 0.0f, 0);
          }
        }
      }
    };

    void Publish(void*) {
      TorchFrame& out = g_published[RenderLayer_PublishIndex() & 1];
      out.flames.clear();
      out.seeds.clear();
      const bool current = g_renderer && g_building.frame == g_renderer->frame;
      if (current) {
        out.flames.swap(g_building.flames);
        out.seeds.swap(g_building.seeds);
      }
      g_building.flames.clear();
      g_building.seeds.clear();
      if (!current && g_keeper.Empty()) return;
      out.settings = g_settings;
      out.time = Now();
      g_keeper.Update(out.flames, out.seeds, out.time);
      out.projection = g_building.projection;
      out.viewportWidth = g_building.viewportWidth;
      out.depthOffset = g_projectionDepthOffset;
      out.depthScale = 1.0067114f * g_projectionDepthNumerator;
      if (!out.flames.empty()) RenderLayer_RequestDepth();
    }

    void Stage(const RenderLayerFrame& frame, RenderLayerStage stage, void*) {
      if (stage == RenderLayerStage_Alpha) DrawTorches(frame, g_published[frame.publishedIndex & 1]);
    }

    void World(const RenderLayerFrame& frame, void*) {
      DrawLateFlames(frame);
    }

    void Release(reshade::api::device* device, void*) {
      ReleaseTorches(device);
    }

    // A new map: no torch of the last one is bridged into it.
    void Forget() {
      g_keeper = Keeper{};
      ForgetHolders();
    }
  }
}

RO_PLUGIN_EXPORT const wchar_t* GameControl_PageV1() { return L"Lighting"; }

RO_PLUGIN_EXPORT const gamecontrol::ExtensionPanel* GameControl_GetPanelV1() {
  return torchfire::g_renderSprites ? &torchfire::panel : nullptr;
}

RO_PLUGIN_EXPORT bool RoPlugin_Init(const RoHostApi* host) {
  using namespace torchfire;
  if (host->version < 6) {
    host->Log("%s: needs RoPluginHost API 6 for settings, found %u", kName, host->version);
    return false;
  }
  g_host = host;
  if (!host->SettingBool(kName, "Torches")) {
    host->Log("%s: Torches off, nothing to do", kName);
    return true;
  }
  g_settings.flame = host->SettingBool(kName, "Flame");
  g_settings.brightness = static_cast<int>(std::clamp<long long>(host->SettingInt(kName, "FlameBrightness"), 0, 200));
  g_settings.glow = static_cast<int>(std::clamp<long long>(host->SettingInt(kName, "Glow"), 0, 200));
  g_settings.light = static_cast<int>(std::clamp<long long>(host->SettingInt(kName, "Light"), 0, 200));
  g_settings.flicker = static_cast<int>(std::clamp<long long>(host->SettingInt(kName, "Flicker"), 0, 100));
  host->Log("%s: new flame %s, brightness %d%%, glow %d%%, light %d%%, flicker %d%%", kName, g_settings.flame ? "on" : "off",
            g_settings.brightness, g_settings.glow, g_settings.light, g_settings.flicker);
  startup = g_settings;
  PrepareTorches();
  enhanced::GraphicsCore_RegisterLightPool();
  return ro::Hook(host, &CEffectPrim::RenderSegmentSprites2, &PrimHook::RenderSegmentSprites2Detour, g_renderSprites, kName) &&
         RenderLayer_AddPublishCallback(&Publish, nullptr) && RenderLayer_AddStageCallback(&Stage, nullptr) &&
         RenderLayer_AddWorldCallback(&World, nullptr) && InstallLightmap(host) &&
         RenderLayer_AddReleaseCallback(&Release, nullptr) && enhanced::GraphicsCore_RegisterCleanup(&Forget);
}
