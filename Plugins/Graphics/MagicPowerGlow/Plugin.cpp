// Glow: SpriteLayerRenderer::QueueQuad and SpriteLayerRenderer::Render. EF_LIGHTBLADE (Mystical
// Amplification, @effect 382) sets render flag 4, and CPc::ApplyLayerEffects draws the weapon layer (5) once
// more with additive blend 5 on every other frame, immediately, before the normal weapon. The 2026 client queues
// layer quads and draws them at the end of Render (DrawQueuedLayers, inlined), so the solid weapon covers that
// early copy and the glow is lost. QueueQuad remembers the weapon image; after Render the queued weapon quad is
// drawn again additively at its own depth index, so the solid weapon brightens (never turns see-through) and
// layers in front of it still cover the glow. The blink is timed (33 ms, the original's every other frame at
// 60 fps): toggling every frame at a high frame rate blends into a steady tint.
#include "RoPlugin.h"

#include "Contents/Actors/Pc.h"
#include "Contents/Sprites/SpriteLayerDrawing.h"
#include "Contents/Sprites/SpriteLayerOrder.h"
#include "../../System/GameControl/GameControlApi.h"

#include <cstdio>
#include <iterator>

namespace {
constexpr const char* kName = "MagicPowerGlow";
constexpr DWORD kBlinkMs = 33;
void (SpriteLayerRenderer::*g_queueQuad)(int, const SpriteQuad*, const std::uint32_t*, int);
void (SpriteLayerRenderer::*g_render)(const float*, int, char);
const SpriteLayerRenderer* g_weaponOwner = nullptr;  // main thread only
const SpriteRleImage* g_weaponImage = nullptr;
bool g_glow = true;  // panel switch; the hooks exist only when the setting is on
bool g_installed;

struct GlowHook : SpriteLayerRenderer {
  void QueueQuadDetour(int layer, const SpriteQuad* quad, const std::uint32_t* palette, int blend) {
    if (layer == SPRITE_LAYER_WEAPON && quad) {
      g_weaponOwner = this;
      g_weaponImage = quad->image;
    }
    (this->*g_queueQuad)(layer, quad, palette, blend);
  }

  void RenderDetour(const float* matrix, int blendMode, char blendVariant) {
    g_weaponOwner = nullptr;
    (this->*g_render)(matrix, blendMode, blendVariant);
    if (!g_glow || g_weaponOwner != this || !this->pc || (this->pc->render.flags & 4) == 0 || (GetTickCount() / kBlinkMs) % 2 != 0) return;
    int depth = 0;
    for (auto it = this->quads.begin(); it != this->quads.end(); ++it, ++depth) {
      if (it->second.quad.image != g_weaponImage) continue;
      this->pc->DrawQuad(it->second.quad, it->second.palette, 5, 0.0f, 0.0f, depth);
      break;
    }
  }
};

const gamecontrol::PanelControl controls[] = {
  {L"Weapon glow", gamecontrol::ControlKind::Toggle, nullptr, 0, 1, [](CGameMode&) { return int(g_glow); },
   [](CGameMode&, int v) { g_glow = v != 0; }},
};
const gamecontrol::ExtensionPanel panel = {L"Magic glow", L"Mystical Amplification weapon blink.", controls,
                                           unsigned(std::size(controls)), [](CGameMode&, wchar_t* text, unsigned size) {
                                             swprintf_s(text, size, L"%ls, blinking every %lu ms while the skill is active",
                                                        g_glow ? L"On" : L"Off", kBlinkMs);
                                           }};
}

RO_PLUGIN_EXPORT const wchar_t* GameControl_PageV1() { return L"Character effects"; }

RO_PLUGIN_EXPORT const gamecontrol::ExtensionPanel* GameControl_GetPanelV1() { return g_installed ? &panel : nullptr; }

RO_PLUGIN_EXPORT bool RoPlugin_Init(const RoHostApi* host) {
  if (host->version < 6) {
    host->Log("%s: needs RoPluginHost API 6 for settings, found %u", kName, host->version);
    return false;
  }
  if (!host->SettingBool(kName, "Glow")) {
    host->Log("%s: Glow off, nothing to do", kName); return true;
  }
  host->Log("%s: Mystical Amplification glow blinks over the solid weapon every %lu ms", kName, kBlinkMs);
  g_installed = ro::Hook(host, &SpriteLayerRenderer::QueueQuad, &GlowHook::QueueQuadDetour, g_queueQuad, kName) &&
                ro::Hook(host, &SpriteLayerRenderer::Render, &GlowHook::RenderDetour, g_render, kName);
  return g_installed;
}
