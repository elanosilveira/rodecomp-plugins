// Sprites and World select DX12's stage-zero magnification filters. GameControl discovers the panel
// and exposes its toggles as MCP properties; no hooks or dependency on the control server are needed.
#include "RoPlugin.h"
#include "RendererDX12Api.h"
#include "../../System/GameControl/ExtensionApi.h"
#include <cstdio>
#include <cwchar>
#include <iterator>

namespace {
  constexpr const char* kName = "Upscaler";
  constexpr const char* names[] = {"Sharp", "xBRZ", "ScaleFX"};
  constexpr const wchar_t* choices[] = {L"Sharp bilinear", L"xBRZ", L"ScaleFX"};
  struct Options { bool sprites, world; int algorithm; } current{}, saved{};

  void Apply(Options options) {
    current = options;
    RendererDX12_SetSpriteScaler(static_cast<SpriteScaler>(options.algorithm));
    RendererDX12_SetMagnification(options.sprites, options.world);
  }

  using namespace gamecontrol;
  const PanelControl controls[] = {
    {L"Sprites", ControlKind::Toggle, nullptr, 0, 1,
     [](CGameMode&) -> int { return current.sprites; },
     [](CGameMode&, int value) { Apply({value != 0, current.world, current.algorithm}); }},
    {L"Algorithm", ControlKind::Choice, choices, 0, 2,
     [](CGameMode&) { return current.algorithm; },
     [](CGameMode&, int value) { Apply({current.sprites, current.world, value}); }},
    {L"World", ControlKind::Toggle, nullptr, 0, 1,
     [](CGameMode&) -> int { return current.world; },
     [](CGameMode&, int value) { Apply({current.sprites, value != 0, current.algorithm}); }},
    {L"Restore saved settings", ControlKind::Action, nullptr, 0, 0, nullptr,
     [](CGameMode&, int) { Apply(saved); }},
  };
  const ExtensionPanel panel = {
    L"Upscaler", L"Zoom in to see sharper sprite edges and smoother scenery.", controls, unsigned(std::size(controls)),
    [](CGameMode&, wchar_t* text, unsigned size) {
      swprintf_s(text, size, L"%ls", RendererDX12_Device() ? L"DirectX 12 | Changes apply next frame" : L"Select DirectX 12 in Graphics settings");
    }};
  const ExtensionV2 extension = {nullptr, 0, nullptr, 0, [](CGameMode&) {
    return RendererDX12_Device() ? "{\"dx12\":true}" : "{\"dx12\":false}";
  }};
}

RO_PLUGIN_EXPORT const gamecontrol::ExtensionPanel* GameControl_GetPanelV1() { return &panel; }
RO_PLUGIN_EXPORT const gamecontrol::ExtensionV2* GameControl_GetExtensionV2() { return &extension; }
RO_PLUGIN_EXPORT const char* GameControl_PanelSettingsV1(bool written) {
  if (written) saved = current;
  static char text[96];
  sprintf_s(text, "{\"Sprites\":%s,\"World\":%s,\"Algorithm\":\"%s\"}", current.sprites ? "true" : "false",
            current.world ? "true" : "false", names[current.algorithm]);
  return text;
}

RO_PLUGIN_EXPORT bool RoPlugin_Init(const RoHostApi* host) {
  if (host->version < 6) return false;
  const char* algorithm = host->SettingString(kName, "Algorithm");
  saved = {host->SettingBool(kName, "Sprites"), host->SettingBool(kName, "World"),
           !std::strcmp(algorithm, names[1]) ? 1 : !std::strcmp(algorithm, names[2]) ? 2 : 0};
  Apply(saved);
  host->Log("%s: DirectX 12 magnification: sprites %s, world %s", kName, saved.sprites ? names[saved.algorithm] : "off", saved.world ? "on" : "off");
  return true;
}
