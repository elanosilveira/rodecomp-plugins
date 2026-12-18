// Two camera-angle settings:
// - Pitch: CGameMode::InitializeCamera, the only place the map's starting camera pitch is chosen: after the original,
//   a map without view parameters (indoor or outdoor) starts at the Pitch setting. Only pitch fields are written.
// - Range (WARP LowCamAngle / MediumCamAngle / HighCamAngle): those patches replace the 20.0 pitch range of
//   CGameMode::ProcessRightButtonDrag's Shift+right-drag tilt on rotatable maps. The detour saves the camera's desired
//   pitch and distance, runs the original, then redoes that tilt with Range in place of 20 (same inputs, same
//   clamps: lower bound -45 - range, upper bound range - 45 with Ctrl inside the zoom-out cap, else range - 70).
//   Hooked only when Range is not the game's 20.
#include "RoPlugin.h"
#include "../../System/GameControl/GameControlApi.h"
#include <cmath>
#include <cwchar>
#include <iterator>

#include "Client/Input/Mouse.h"
#include "Client/Mode/CGameMode.h"
#include "Contents/Camera/Camera.h"
#include "Contents/Configuration/ServiceOptions.h"

#include <windows.h>

namespace {
  constexpr const char* kName = "CamAngle";
  constexpr float kGameRange = 20.0f;

  float g_pitch;
  float g_range;
  float initialPitch, initialRange;

  void SetPitch(CGameMode& game, float pitch) {
    if (game.hasViewParameters) return;
    g_cameraPitch = pitch;
    game.camera->camera.pitch = game.camera->camera.desiredPitch = pitch;
  }

  using gamecontrol::ControlKind;
  const gamecontrol::PanelControl controls[] = {
    {L"Starting pitch (degrees)", ControlKind::Range, nullptr, -65, -35,
     [](CGameMode&) { return int(std::round(g_pitch)); },
     [](CGameMode& game, int v) { SetPitch(game, g_pitch = float(v)); }},
    {L"Restore startup values", ControlKind::Action, nullptr, 0, 0, nullptr, [](CGameMode& game, int) {
       g_range = initialRange;
       SetPitch(game, g_pitch = initialPitch);
     }},
    {L"Tilt range (half degrees)", ControlKind::Range, nullptr, 20, 130,
     [](CGameMode&) { return int(std::round(g_range * 2)); }, [](CGameMode& game, int v) {
       g_range = v * 0.5f;
       if (game.canRotateView) SetPitch(game, -45.0f - g_range);
     }},
  };
  gamecontrol::ExtensionPanel panel = {L"CamAngle", L"Maps with custom views keep their own pitch.", controls,
    unsigned(std::size(controls)), [](CGameMode& game, wchar_t* text, unsigned size) {
      swprintf_s(text, size, L"Pitch %.1f  |  Tilt range %.1f degrees  |  %ls", game.camera->camera.desiredPitch,
                 g_range, game.hasViewParameters ? L"Map view" : game.canRotateView ? L"Outdoor" : L"Indoor");
    }};

  void (CGameMode::*g_originalInitializeCamera)();
  void (CGameMode::*g_originalProcessRightButtonDrag)();

  struct GameModeHook : CGameMode {
    void InitializeCamera() {
      (this->*g_originalInitializeCamera)();
      SetPitch(*this, g_pitch);
    }

    void ProcessRightButtonDrag() {
      const float desiredPitch = this->camera->camera.desiredPitch;
      const float desiredDistance = this->camera->camera.desiredDistance;
      (this->*g_originalProcessRightButtonDrag)();
      if (g_mouse.buttons[1] != 2 || !this->canRotateView || this->hasViewParameters ||
          HIBYTE(GetAsyncKeyState(VK_MENU)) || !HIBYTE(GetAsyncKeyState(VK_SHIFT))) {
        return;
      }
      float pitch = desiredPitch - static_cast<float>((g_mouse.y - this->oldMouseY) / 2);
      if (pitch < -45.0f - g_range) {
        pitch = -45.0f - g_range;
      }
      const float limit = HIBYTE(GetAsyncKeyState(VK_CONTROL)) && desiredDistance <= g_serviceOptionJitterScale
                            ? g_range - 45.0f
                            : g_range - 70.0f;
      if (pitch > limit) {
        pitch = limit;
      }
      g_cameraPitch = pitch;
      this->camera->camera.desiredPitch = pitch;
    }
  };
}

RO_PLUGIN_EXPORT const wchar_t* GameControl_PageV1() { return L"Camera"; }

RO_PLUGIN_EXPORT const gamecontrol::ExtensionPanel* GameControl_GetPanelV1() { return &panel; }

RO_PLUGIN_EXPORT bool RoPlugin_Init(const RoHostApi* host) {
  if (host->version < 6) {
    host->Log("%s: needs RoPluginHost API 6 for settings, found %u", kName, host->version);
    return false;
  }
  g_pitch = static_cast<float>(host->SettingFloat(kName, "Pitch"));
  g_range = static_cast<float>(host->SettingFloat(kName, "Range"));
  initialPitch = g_pitch;
  initialRange = g_range;
  if (g_range == kGameRange) --panel.count; // No drag hook.
  else panel.description = L"Tilt range previews the lower outdoor limit. Map views keep their own pitch.";
  host->Log("%s: pitch %.0f, tilt range %.1f", kName, g_pitch, g_range);
  return ro::Hook(host, &CGameMode::InitializeCamera, &GameModeHook::InitializeCamera, g_originalInitializeCamera, kName) &&
         (g_range == kGameRange || ro::Hook(host, &CGameMode::ProcessRightButtonDrag, &GameModeHook::ProcessRightButtonDrag,
                                            g_originalProcessRightButtonDrag, kName));
}
