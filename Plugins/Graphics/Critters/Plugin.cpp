// Critters: small life about the player on DirectX 9 and 12, through RenderLayer - butterflies with their shadows
// (flapping, gliding, resting) over the ground cells Grass grows on only, gone at night by GraphicsCore's sky when it
// runs (always day without it), and dragonflies over the water by day (fields and green towns, not in snow),
// embers rising from the map's torches, drops where a step goes into the water, drips in the caves, bubbles and
// light from above under the sea, fireflies over the grass at night, and pollen drifting in the air under the open
// sky where the map has no weather of its own.
// Hooks nothing: RenderLayer's publish callback moves the creatures on and turns them to the screen on the game's
// thread (Critters.cpp, Life.cpp); its alpha stage callback draws them (CrittersEffect.cpp), after the sprites, the
// water and the torches, before the additive effects and the interface. The clock and the wind come from Foliage.
// Settings: Butterflies, Dragonflies, Embers, Splashes, CaveDrips, Underwater, NightFireflies, Pollen,
// PollenAmount. GameControl previews Pollen and PollenAmount live.
#include "RoPlugin.h"

#include "Critters.h"
#include "../../System/GameControl/GameControlApi.h"

#include <algorithm>
#include <cwchar>
#include <iterator>

namespace critters {
  const RoHostApi* g_host;
  Settings g_settings;

  namespace {
    bool g_installed;
    Settings startup;
    using gamecontrol::ControlKind;

    // Pollen is read every published frame; the creature switches also shape per-map state, so they stay startup-only.
    const gamecontrol::PanelControl controls[] = {
      {L"Pollen", ControlKind::Toggle, nullptr, 0, 1,
       [](CGameMode&) { return int(g_settings.pollen); }, [](CGameMode&, int v) { g_settings.pollen = v != 0; }},
      {L"Pollen amount (%)", ControlKind::Range, nullptr, 0, 200,
       [](CGameMode&) { return g_settings.pollenAmount; }, [](CGameMode&, int v) { g_settings.pollenAmount = v; }},
      {L"Restore startup values", ControlKind::Action, nullptr, 0, 0, nullptr,
       [](CGameMode&, int) { g_settings = startup; }},
    };
    const gamecontrol::ExtensionPanel panel{L"Critters", L"Session preview of the pollen in the air. Creatures follow the saved settings.",
      controls, unsigned(std::size(controls)), [](CGameMode&, wchar_t* text, unsigned size) {
        swprintf_s(text, size, L"Pollen %s, %d%%", g_settings.pollen ? L"on" : L"off", g_settings.pollenAmount);
      }};
  }
}

RO_PLUGIN_EXPORT const wchar_t* GameControl_PageV1() { return L"Vegetation"; }

RO_PLUGIN_EXPORT const gamecontrol::ExtensionPanel* GameControl_GetPanelV1() {
  return critters::g_installed ? &critters::panel : nullptr;
}

RO_PLUGIN_EXPORT bool RoPlugin_Init(const RoHostApi* host) {
  using namespace critters;
  if (host->version < 6) return false;
  g_host = host;
  Switches& on = g_settings.on;
  on.butterflies = host->SettingBool(kName, "Butterflies");
  on.dragonflies = on.butterflies && host->SettingBool(kName, "Dragonflies");
  on.embers = host->SettingBool(kName, "Embers");
  on.splashes = host->SettingBool(kName, "Splashes");
  on.drips = host->SettingBool(kName, "CaveDrips");
  on.underwater = host->SettingBool(kName, "Underwater");
  on.nightFireflies = host->SettingBool(kName, "NightFireflies");
  g_settings.pollen = host->SettingBool(kName, "Pollen");
  g_settings.pollenAmount = static_cast<int>(std::clamp<long long>(host->SettingInt(kName, "PollenAmount"), 0, 200));
  const bool pollen = g_settings.pollen && g_settings.pollenAmount > 0;
  if (!on.Any() && !pollen) {
    host->Log("%s: everything off, nothing to do", kName);
    return true;
  }
  host->Log("%s:%s%s%s%s%s%s%s pollen %d%%", kName, on.butterflies ? " butterflies," : "", on.dragonflies ? " dragonflies," : "",
            on.embers ? " embers," : "", on.splashes ? " splashes," : "",
            on.drips ? " cave drips," : "", on.underwater ? " under the sea," : "", on.nightFireflies ? " night fireflies," : "",
            pollen ? g_settings.pollenAmount : 0);
  startup = g_settings;
  g_installed = InstallCritters(host);
  return g_installed;
}
