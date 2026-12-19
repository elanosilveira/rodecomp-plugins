// JPEG screenshots go through ijl15.dll's ijlWrite (CRendererDX7::SaveJpeg and RendererDX12's screenshot), which uses
// the quality ijlInit set. The ijl15!ijlWrite detour sets IJL15Properties::quality for whole-image file writes
// (operation 8, the only one the game uses), where WARP patched the screenshot code's properties. The hook stays
// installed at -1 (client's quality, the detour only forwards) so the GameControl panel can set a quality.
#include "RoPlugin.h"

#include "Resource/Bitmap/IJL15Runtime.h"

#include "../../System/GameControl/GameControlApi.h"

#include <windows.h>

#include <cstdio>
#include <cwchar>
#include <iterator>

namespace {
  constexpr const char* kName = "ScreenshotQuality";
  constexpr int kWriteWholeImageToFile = 8;

  int g_quality;
  int g_initialQuality;
  int(__stdcall* g_ijlWrite)(IJL15Properties*, int);

  int __stdcall IjlWriteDetour(IJL15Properties* properties, int operation) {
    if (g_quality >= 0 && operation == kWriteWholeImageToFile && properties != nullptr) {
      properties->quality = g_quality;
    }
    return g_ijlWrite(properties, operation);
  }

  using gamecontrol::ControlKind;
  const gamecontrol::PanelControl controls[] = {
    {L"JPEG quality (-1 = client's)", ControlKind::Range, nullptr, -1, 100, [](CGameMode&) { return g_quality; },
     [](CGameMode&, int v) { g_quality = v; }},
    {L"Restore saved value", ControlKind::Action, nullptr, 0, 0, nullptr,
     [](CGameMode&, int) { g_quality = g_initialQuality; }},
  };
  const gamecontrol::ExtensionPanel panel = {
    L"Screenshot quality", L"JPEG quality of the next screenshot; Save keeps it.", controls, unsigned(std::size(controls)),
    [](CGameMode&, wchar_t* text, unsigned size) {
      if (g_quality < 0) {
        swprintf_s(text, size, L"Quality: client's");
      } else {
        swprintf_s(text, size, L"Quality: %d", g_quality);
      }
    }};
}

RO_PLUGIN_EXPORT const gamecontrol::ExtensionPanel* GameControl_GetPanelV1() { return g_ijlWrite ? &panel : nullptr; }

RO_PLUGIN_EXPORT const char* GameControl_PanelSettingsV1(bool written) {
  static char text[32];
  if (written) {
    g_initialQuality = g_quality;
    return text;
  }
  std::snprintf(text, sizeof(text), "{\"Quality\":%d}", g_quality);
  return text;
}

RO_PLUGIN_EXPORT bool RoPlugin_Init(const RoHostApi* host) {
  if (host->version < 6) {
    host->Log("%s: needs RoPluginHost API 6 for settings, found %u", kName, host->version);
    return false;
  }
  g_quality = static_cast<int>(host->SettingInt(kName, "Quality"));
  g_initialQuality = g_quality;
  return ro::HookSystem(host, "ijl15.dll", "ijlWrite", &IjlWriteDetour, g_ijlWrite, kName);
}
