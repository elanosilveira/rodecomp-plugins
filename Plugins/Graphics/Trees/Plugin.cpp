// Trees: the map's trees and bushes. Their leaves (model textures mostly green with holes) sway in the wind, the top
// more than the trunk, and their crowns are redrawn with a round light, sunlight through their edges, each tree's own
// shade and the season's colours.
// Hooked: C3dActorV1::Draw, C3dActorV2::Draw (Trees.cpp) - the commands a map model queues, to sway its leaves'
// projected vertices (every renderer, Sway) and remember each leafy command's crown look. The look is drawn through
// RenderLayer's draw callback (DirectX 9 and 12; LeafEffect.cpp): Volume, LeafLight, Tints, TreeSeasons, Seasons,
// Blossom. The sway's clock is Foliage's, the one the grass sways by.
// Not ported (3D view only, this client's camera looks from above): the sway scaled by a tree's depth for a wide lens,
// denser crowns (copies turned about the crown) and stood-up leaf copies.
#include "RoPlugin.h"

#include "Crowns.h"
#include "Trees.h"
#include "../../System/GameControl/GameControlApi.h"

#include <algorithm>
#include <cwchar>
#include <iterator>

namespace trees {
  const RoHostApi* g_host;
  Settings g_settings;

  namespace {
    bool g_installed, g_looks;  // g_looks: the crown shader was prepared at startup
    Settings g_startup;

    template<bool Settings::*field>
    constexpr gamecontrol::PanelControl Toggle(const wchar_t* label) {
      return {label, gamecontrol::ControlKind::Toggle, nullptr, 0, 1, [](CGameMode&) { return g_settings.*field ? 1 : 0; },
              [](CGameMode&, int v) { g_settings.*field = v != 0; }};
    }
    void Restore(CGameMode&, int) { g_settings = g_startup; }
    void Status(CGameMode&, wchar_t* text, unsigned size) {
      swprintf_s(text, size, L"Sway %.0f%%%s", g_settings.swing * 100.0f / kSwing,
                 g_looks ? L"" : L"   |   crown looks off at startup");
    }
    // Leaves in the wind: 100% a light breeze (the setting's scale).
    const gamecontrol::PanelControl kSway = {
      L"Sway (%)", gamecontrol::ControlKind::Range, nullptr, 0, 200,
      [](CGameMode&) { return static_cast<int>(g_settings.swing * 100.0f / kSwing + 0.5f); },
      [](CGameMode&, int v) { g_settings.swing = kSwing * static_cast<float>(v) / 100.0f; }};
    const gamecontrol::PanelControl kRestore = {L"Restore startup values", gamecontrol::ControlKind::Action, nullptr, 0, 0, nullptr, Restore};
    // Season choices are made once per map; only the per-frame looks are offered.
    const gamecontrol::PanelControl full[] = {
      kSway, Toggle<&Settings::volume>(L"Rounded crowns"), Toggle<&Settings::through>(L"Light through leaves"),
      Toggle<&Settings::tints>(L"Tree shades"), kRestore,
    };
    const gamecontrol::PanelControl swayOnly[] = {kSway, kRestore};
    const gamecontrol::ExtensionPanel fullPanel = {L"Trees", L"Leaf sway and crown lighting for this session.", full,
                                                   unsigned(std::size(full)), Status};
    const gamecontrol::ExtensionPanel swayPanel = {L"Trees", L"Leaf sway for this session.", swayOnly,
                                                   unsigned(std::size(swayOnly)), Status};
  }
}

RO_PLUGIN_EXPORT const wchar_t* GameControl_PageV1() { return L"Vegetation"; }

RO_PLUGIN_EXPORT const gamecontrol::ExtensionPanel* GameControl_GetPanelV1() {
  using namespace trees;
  return !g_installed ? nullptr : g_looks ? &fullPanel : &swayPanel;
}

RO_PLUGIN_EXPORT bool RoPlugin_Init(const RoHostApi* host) {
  using namespace trees;
  if (host->version < 6) return false;
  g_host = host;
  const long long strength = std::clamp<long long>(host->SettingInt(kName, "SwayStrength"), 0, 200);
  g_settings.swing = host->SettingBool(kName, "Sway") ? kSwing * static_cast<float>(strength) / 100.0f : 0.0f;
  g_settings.volume = host->SettingBool(kName, "Volume");
  g_settings.through = host->SettingBool(kName, "LeafLight");
  g_settings.tints = host->SettingBool(kName, "Tints");
  g_settings.treeSeasons = g_settings.tints && host->SettingBool(kName, "TreeSeasons");
  g_settings.seasons = host->SettingBool(kName, "Seasons");
  g_settings.blossom = host->SettingBool(kName, "Blossom");
  if (g_settings.swing <= 0.0f && !g_settings.Looks()) {
    host->Log("%s: sway and crowns off, nothing to do", kName);
    return true;
  }
  host->Log("%s: sway %.1f px, volume %s, light through %s, tints %s, autumn/winter %s, seasons %s, blossom %s", kName,
            g_settings.swing, g_settings.volume ? "on" : "off", g_settings.through ? "on" : "off", g_settings.tints ? "on" : "off",
            g_settings.treeSeasons ? "on" : "off", g_settings.seasons ? "on" : "off", g_settings.blossom ? "on" : "off");
  g_startup = g_settings;
  g_looks = g_settings.Looks();
  g_installed = InstallTrees(host);
  return g_installed;
}
