#include "RoPlugin.h"

#include "GraphicsCoreApi.h"
#include "Water.h"
#include "../../System/GameControl/GameControlApi.h"

#include <algorithm>
#include <cstdio>

namespace enhanced {
  const RoHostApi* g_host;
  float g_water;
  WaterPreview g_preview, g_saved;

  namespace {
    constexpr SettingInfo kWater{"Water", "Water", Kind::Amount, 1.0f, 0.05f, nullptr, 0};

    void SetWater(int, float value) {
      g_water = value;
    }

    template<int WaterPreview::*field>
    constexpr gamecontrol::PanelControl Amount(const wchar_t* label) {
      return {label,gamecontrol::ControlKind::Range,nullptr,0,200,
              [](CGameMode&){return g_preview.*field;},[](CGameMode&,int v){g_preview.*field=v;}};
    }
    void Reset(CGameMode&, int) { g_preview = g_saved; }
    constexpr const char* kKeys[] = {"Foam", "Ripples", "Refraction", "Reflections", "Caustics", "Glints", "Wakes", "Floating",
                                     "SeaPlants"};
    constexpr int WaterPreview::*kFields[] = {&WaterPreview::foam, &WaterPreview::ripples, &WaterPreview::refraction,
                                              &WaterPreview::reflections, &WaterPreview::caustics, &WaterPreview::glints,
                                              &WaterPreview::wakes, &WaterPreview::floating, &WaterPreview::swaying};
    constexpr int kKeyCount = static_cast<int>(std::size(kKeys));
    const gamecontrol::PanelControl controls[] = {
      Amount<&WaterPreview::foam>(L"Shore foam (%)"), Amount<&WaterPreview::ripples>(L"Ripple strength (%)"),
      Amount<&WaterPreview::refraction>(L"Refraction (%)"), Amount<&WaterPreview::reflections>(L"Sky reflection (%)"),
      Amount<&WaterPreview::caustics>(L"Seabed sunlight (%)"), Amount<&WaterPreview::glints>(L"Sun glints (%)"),
      Amount<&WaterPreview::wakes>(L"Wakes (%)"), Amount<&WaterPreview::floating>(L"Floating boats (%)"),
      Amount<&WaterPreview::swaying>(L"Swaying sea plants (%)"),
      {L"Restore saved water",gamecontrol::ControlKind::Action,nullptr,0,0,nullptr,Reset},
    };
    const gamecontrol::ExtensionPanel panel={L"Water",L"100% is the designed look. Changes fade in; Save keeps them.",controls,unsigned(std::size(controls)),
      [](CGameMode&,wchar_t* text,unsigned size){
        swprintf_s(text,size,L"Water strength: %.0f%%   |   DX9 / DX12",g_water*100);
      }};
  }
}

RO_PLUGIN_EXPORT const wchar_t* GameControl_PageV1() { return L"Water"; }

RO_PLUGIN_EXPORT const gamecontrol::ExtensionPanel* GameControl_GetPanelV1() { return &enhanced::panel; }

RO_PLUGIN_EXPORT const char* GameControl_PanelSettingsV1(bool written) {
  using namespace enhanced;
  static char text[256];
  if (written) {
    g_saved = g_preview;
    return text;
  }
  int used = std::snprintf(text, sizeof(text), "{");
  for (int i = 0; i < kKeyCount; ++i)
    used += std::snprintf(text + used, sizeof(text) - used, "%s\"%s\":%d", i ? "," : "", kKeys[i], g_preview.*kFields[i]);
  std::snprintf(text + used, sizeof(text) - used, "}");
  return text;
}

RO_PLUGIN_EXPORT bool RoPlugin_Init(const RoHostApi* host) {
  using namespace enhanced;
  g_host = host;
  for (int i = 0; i < kKeyCount; ++i) g_saved.*kFields[i] = static_cast<int>(std::clamp(host->SettingInt(kName, kKeys[i]), 0ll, 200ll));
  g_preview = g_saved;
  return InstallWater(host) && GraphicsCore_RegisterWater(OnWaterSubmit) &&
         GraphicsCore_RegisterSettings(kName, &kWater, 1, SetWater);
}
