// Register the window passes with RenderLayer and GraphicsCore. WindowLights reads the
// selection, timing and intensity controls once before any map geometry is discovered.
#include "RoPlugin.h"

#include "WindowLights.h"
#include "../../System/GameControl/GameControlApi.h"

#include <cmath>
#include <cwchar>
#include <iterator>

namespace litwindows {
  const RoHostApi* g_host;

  namespace {
    bool g_installed;
    LiveSettings g_startup;

    // A float setting shown as a percentage.
    template<float LiveSettings::*field>
    constexpr gamecontrol::PanelControl Percent(const wchar_t* label, int minimum, int maximum) {
      return {label, gamecontrol::ControlKind::Range, nullptr, minimum, maximum,
              [](CGameMode&) { return static_cast<int>(std::lround(Live().*field * 100.f)); },
              [](CGameMode&, int v) {
                LiveSettings live = Live();
                live.*field = static_cast<float>(v) / 100.f;
                SetLive(live);
              }};
    }
    const gamecontrol::PanelControl kAll = {
      L"All windows lit", gamecontrol::ControlKind::Toggle, nullptr, 0, 1, [](CGameMode&) { return Live().all ? 1 : 0; },
      [](CGameMode&, int v) {
        LiveSettings live = Live();
        live.all = v != 0;
        SetLive(live);
      }};
    const gamecontrol::PanelControl kFlies = {
      L"Fireflies per window", gamecontrol::ControlKind::Range, nullptr, 1, 12, [](CGameMode&) { return Live().flies; },
      [](CGameMode&, int v) {
        LiveSettings live = Live();
        live.flies = v;
        SetLive(live);
      }};
    const gamecontrol::PanelControl kRestore = {L"Restore startup values", gamecontrol::ControlKind::Action, nullptr, 0, 0,
                                                nullptr, [](CGameMode&, int) { SetLive(g_startup); }};
    const gamecontrol::PanelControl kChance = Percent<&LiveSettings::chance>(L"Lit chance (%)", 0, 100);
    const gamecontrol::PanelControl kBrightness = Percent<&LiveSettings::brightness>(L"Brightness (%)", 10, 200);
    const gamecontrol::PanelControl kDusk = Percent<&LiveSettings::duskDelay>(L"Dusk delay (%)", 0, 140);
    const gamecontrol::PanelControl kFlicker = Percent<&LiveSettings::flicker>(L"Flicker (%)", 0, 300);
    const gamecontrol::PanelControl kFlySpeed = Percent<&LiveSettings::flySpeed>(L"Firefly speed (%)", 25, 300);
    const gamecontrol::PanelControl kFlySize = Percent<&LiveSettings::flySize>(L"Firefly size (%)", 50, 250);
    const gamecontrol::PanelControl withFlies[] = {kAll, kChance, kBrightness, kDusk, kFlicker, kFlies, kFlySpeed, kFlySize, kRestore};
    const gamecontrol::PanelControl withoutFlies[] = {kAll, kChance, kBrightness, kDusk, kFlicker, kRestore};
    void Status(CGameMode&, wchar_t* text, unsigned size) {
      const LiveSettings live = Live();
      swprintf_s(text, size, L"%s   |   fireflies %s", live.all ? L"All supported panes lit at night" : L"Lit by dusk and chance",
                 live.fireflies ? L"on" : L"off at startup");
    }
    const gamecontrol::ExtensionPanel fliesPanel = {L"Windows", L"Night window lights for this session; needs night time.",
                                                    withFlies, unsigned(std::size(withFlies)), Status};
    const gamecontrol::ExtensionPanel plainPanel = {L"Windows", L"Night window lights for this session; needs night time.",
                                                    withoutFlies, unsigned(std::size(withoutFlies)), Status};
  }
}

RO_PLUGIN_EXPORT const wchar_t* GameControl_PageV1() { return L"Lighting"; }

RO_PLUGIN_EXPORT const gamecontrol::ExtensionPanel* GameControl_GetPanelV1() {
  using namespace litwindows;
  return !g_installed ? nullptr : g_startup.fireflies ? &fliesPanel : &plainPanel;
}

RO_PLUGIN_EXPORT bool RoPlugin_Init(const RoHostApi* host) {
  using namespace litwindows;
  if (host->version < 6) {
    host->Log("%s: needs RoPluginHost API 6 for settings, found %u", kName, host->version);
    return false;
  }
  g_host = host;
  if (!Install()) return false;
  g_startup = Live();
  g_installed = g_startup.enabled;
  return true;
}
