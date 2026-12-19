// Grass: blades growing out of the green ground of fields and towns, swaying, trodden down where characters and
// monsters step, with flowers in patches. DirectX 9 and 12, through RenderLayer; DirectX 7 has none.
// Hooks game mode end and manager shutdown for cleanup. RenderLayer publishes on the game's thread (Grass.cpp); its
// opaque stage callback draws, after the map's ground and models and before the characters.
// Settings: Grass (on/off), GrassAmount (0-100), Flowers, Thin (World: half the blades; Screen: roots on
// every second row), Mode (World: blades kept on the GPU per chunk of ground, GrassMap.cpp and GrassWorld.cpp;
// Screen: the original four screen passes, GrassEffect.cpp, also drawn when World cannot run on the device) and
// Distance (World: ground cells around the camera that keep blades). The blades are always trodden down by steps.
// The shared wind comes from Foliage (its Wind setting), the same wind trees sway with.
// Units: the grass works in the game's own world units and projection. Its constants assume a world unit of the
// game (a ground cell is 10 units, the camera's usual distance about 350 of them) and a projection with a near plane
// at 10 and a far plane at 1500: g_projectionDepthOffset is 10 and CRenderer::Project's depth factor 1.0067114 is
// 1500 / (1500 - 10); CRenderer::SetSize gives viewport.scaleX = aspect * (width / 2) / tan(7.5 degrees) and
// scaleY = (height / 2) / tan(7.5 degrees), the f0, f1 the blade length (1.6 * f0 / 350 pixels) is written for. No
// rescaling is needed. Without upscaling here, target pixels per game pixel is 1 and there is no jitter.
// Not ported: an upscaler's mask (no upscaler here) and a renderer-specific thinning (Thin is the player's choice);
// the "weak card" 16-pixel cap (the longest blade is capped at 28 pixels on every card).
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include "RoPlugin.h"

#include "Grass.h"
#include "../../System/GameControl/GameControlApi.h"

#include <windows.h>
#include <algorithm>
#include <cstring>
#include <cwchar>
#include <iterator>

namespace grass {
  const RoHostApi* g_host;
  Settings g_settings;

  namespace {
    bool g_installed;
    Settings g_startup;

    template<bool Settings::*field, bool rebuild>
    constexpr gamecontrol::PanelControl Toggle(const wchar_t* label) {
      return {label, gamecontrol::ControlKind::Toggle, nullptr, 0, 1,
              [](CGameMode&) { return g_settings.*field ? 1 : 0; },
              [](CGameMode&, int v) {
                g_settings.*field = v != 0;
                if (rebuild) RebuildGrass();
              }};
    }
    void Restore(CGameMode&, int) {
      const bool rebuild = g_settings.amount != g_startup.amount || g_settings.flowers != g_startup.flowers;
      g_settings = g_startup;
      if (rebuild) RebuildGrass();
    }
    const gamecontrol::PanelControl controls[] = {
      Toggle<&Settings::shown, false>(L"Grass"),
      {L"Amount (%)", gamecontrol::ControlKind::Range, nullptr, 1, 100, [](CGameMode&) { return g_settings.amount; },
       [](CGameMode&, int v) {
         if (v == g_settings.amount) return;
         g_settings.amount = v;
         RebuildGrass();
       }},
      {L"Distance (cells)", gamecontrol::ControlKind::Range, nullptr, 16, 96, [](CGameMode&) { return g_settings.distance; },
       [](CGameMode&, int v) { g_settings.distance = v; }},
      Toggle<&Settings::flowers, true>(L"Flowers"),
      Toggle<&Settings::thin, false>(L"Faster grass"),
      {L"Restore startup values", gamecontrol::ControlKind::Action, nullptr, 0, 0, nullptr, Restore},
    };
    const gamecontrol::ExtensionPanel panel = {
      L"Grass", L"Grass amount, reach and details for this session.", controls, unsigned(std::size(controls)),
      [](CGameMode&, wchar_t* text, unsigned size) {
        const bool world = g_settings.mode == Mode::World && !g_worldFailed.load(std::memory_order_relaxed);
        swprintf_s(text, size, L"%s, amount %d%%, %s blades", g_settings.shown ? L"Shown" : L"Hidden", g_settings.amount,
                   world ? L"world" : L"screen");
      }};
  }
}

RO_PLUGIN_EXPORT const wchar_t* GameControl_PageV1() { return L"Vegetation"; }

RO_PLUGIN_EXPORT const gamecontrol::ExtensionPanel* GameControl_GetPanelV1() {
  return grass::g_installed ? &grass::panel : nullptr;
}

RO_PLUGIN_EXPORT bool RoPlugin_Init(const RoHostApi* host) {
  using namespace grass;
  if (host->version < 6) return false;
  g_host = host;
  if (!host->SettingBool(kName, "Grass")) {
    host->Log("%s: grass off, nothing to do", kName);
    return true;
  }
  g_settings.amount = static_cast<int>(std::clamp<long long>(host->SettingInt(kName, "GrassAmount"), 0, 100));
  if (g_settings.amount == 0) {
    host->Log("%s: amount 0, nothing to do", kName);
    return true;
  }
  wchar_t profile[2];
  g_settings.profile = GetEnvironmentVariableW(L"GRASS_PROFILE", profile, 2) == 1 && profile[0] == L'1';
  g_settings.flowers = host->SettingBool(kName, "Flowers");
  g_settings.thin = host->SettingBool(kName, "Thin");
  const char* mode = host->SettingString(kName, "Mode");
  g_settings.mode = mode && std::strcmp(mode, "Screen") == 0 ? Mode::Screen : Mode::World;
  g_settings.distance = static_cast<int>(std::clamp<long long>(host->SettingInt(kName, "Distance"), 16, 96));
  host->Log("%s: %s, amount %d%%%s%s", kName, g_settings.mode == Mode::World ? "world blades" : "screen passes", g_settings.amount,
            g_settings.flowers ? ", flowers" : "", g_settings.thin ? ", thinned" : "");
  g_startup = g_settings;
  g_installed = InstallGrass(host);
  return g_installed;
}
