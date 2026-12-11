// Makes every mouse-wheel notch zoom (or tilt with Shift) the game camera. The game loses wheel input in two places:
//
// CMouse::Message stores each WM_MOUSEWHEEL delta into pendingWheel with `=`, so when several wheel messages arrive
// between two frames (a fast spin, a low frame rate) only the last one survives until CMouse::Update consumes it.
// Hooked: after the original, a wheel message adds its delta to what was already pending.
//
// CGameMode::ProcessMouseWheel, called once per frame, returns early when less than 16 ms passed since its last call
// (timeGetTime() - wheelTick <= 15) and stamps wheelTick on every call that gets past that test, with or without
// wheel input. With timeGetTime's coarse resolution or a frame rate above ~60 FPS, about every other frame is skipped,
// and the wheel delta of a skipped frame is thrown away by the next CMouse::Update. It also does one step per frame,
// whatever the delta. Hooked: the throttle is cleared and the original runs once per notch (120 units, at least once
// for a high-resolution wheel's smaller delta) with g_mouse.wheel set to that single notch, then restored.
#include "RoPlugin.h"

#include "Client/Input/Mouse.h"
#include "Client/Mode/CGameMode.h"

namespace {
  constexpr const char* kName = "FixWheelZoom";
  constexpr int kNotch = WHEEL_DELTA;
  constexpr int kMaxSteps = 10;  // one frame's worth of spinning; bounds a burst after a long hitch

  void (CMouse::*g_originalMessage)(HWND, UINT, WPARAM, LPARAM);
  void (CGameMode::*g_originalProcessMouseWheel)(int);

  struct MouseHook : CMouse {
    void Message(HWND source, UINT message, WPARAM keys, LPARAM unused) {
      const int pending = this->pendingWheel;
      (this->*g_originalMessage)(source, message, keys, unused);
      if (message == WM_MOUSEWHEEL) {
        this->pendingWheel += pending;
      }
    }
  };

  struct GameModeHook : CGameMode {
    void ProcessMouseWheel(int requireControl) {
      const int wheel = g_mouse.wheel;
      if (wheel == 0) {
        return;
      }
      int steps = (wheel < 0 ? -wheel : wheel) / kNotch;
      if (steps < 1) {
        steps = 1;
      } else if (steps > kMaxSteps) {
        steps = kMaxSteps;
      }
      g_mouse.wheel = wheel < 0 ? -kNotch : kNotch;
      for (int step = 0; step < steps; ++step) {
        this->wheelTick = 0;
        (this->*g_originalProcessMouseWheel)(requireControl);
      }
      g_mouse.wheel = wheel;
    }
  };
}

RO_PLUGIN_EXPORT bool RoPlugin_Init(const RoHostApi* host) {
  return ro::Hook(host, &CMouse::Message, &MouseHook::Message, g_originalMessage, kName) &&
         ro::Hook(host, &CGameMode::ProcessMouseWheel, &GameModeHook::ProcessMouseWheel, g_originalProcessMouseWheel, kName);
}
