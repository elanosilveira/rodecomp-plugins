// WARP blanks the "indoorRswTable.txt" file name so the indoor map list loads empty. Its only reader is
// CSession::IsIndoorMapName (called once, from CGameMode's camera setup), so that function returns false instead:
// every map gets the outdoor camera (rotation allowed, outdoor pitch and distance limits).
#include "RoPlugin.h"
#include "../../System/GameControl/GameControlApi.h"
#include "Client/Mode/CGameMode.h"
#include <cwchar>
#include <iterator>

#include "Client/Session/Session.h"

namespace {
  constexpr const char* kName = "FreeIndoorCamera";

  bool (CSession::*g_isIndoorMapName)(const char*) const;

  bool freeCamera = true;
  bool Indoor(CGameMode& game) {
    return (g_session.*g_isIndoorMapName)(game.mapName);
  }
  const gamecontrol::PanelControl controls[] = {
    {L"Free indoor camera", gamecontrol::ControlKind::Toggle, nullptr, 0, 1,
     [](CGameMode&) { return int(freeCamera); }, [](CGameMode& game, int v) {
       if (freeCamera == (v != 0)) return;
       freeCamera = v != 0;
       if (Indoor(game)) game.InitializeCamera();
     }},
  };
  const gamecontrol::ExtensionPanel panel = {L"Indoor", L"Switching modes resets the camera on indoor maps only.",
    controls, unsigned(std::size(controls)), [](CGameMode& game, wchar_t* text, unsigned size) {
      swprintf_s(text, size, L"%ls", !Indoor(game) ? L"Outdoor map" : game.canRotateView ? L"Indoor: free" : L"Indoor: fixed");
    }};

  struct SessionHook : CSession {
    bool IsIndoorMapNameDetour(const char* name) const {
      return !freeCamera && (this->*g_isIndoorMapName)(name);
    }
  };
}

RO_PLUGIN_EXPORT const wchar_t* GameControl_PageV1() { return L"Camera"; }

RO_PLUGIN_EXPORT const gamecontrol::ExtensionPanel* GameControl_GetPanelV1() { return &panel; }

RO_PLUGIN_EXPORT bool RoPlugin_Init(const RoHostApi* host) {
  return ro::Hook(host, &CSession::IsIndoorMapName, &SessionHook::IsIndoorMapNameDetour, g_isIndoorMapName, kName);
}
