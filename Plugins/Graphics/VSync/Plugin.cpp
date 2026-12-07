// VSync: on (the game's behaviour) or off, for every renderer. Off, each frame is shown as soon as it is drawn: the
// frame rate can go above the monitor's refresh rate and input lag is lower, but the picture can tear.
// - DirectX 9: the game creates its device (DeviceOwnerDX9::CreateDevice) with PresentationInterval left at 0,
//   D3DPRESENT_INTERVAL_DEFAULT, so every IDirect3DDevice9Ex::Present waits for the display's refresh (fullscreen) or
//   the compositor's pacing (window). After CreateDevice succeeds the detour sets D3DPRESENT_INTERVAL_IMMEDIATE in the
//   device's D3DPRESENT_PARAMETERS and applies it with ResetEx (a 9Ex device keeps its resources across ResetEx), then
//   takes the new back buffer as CreateDevice does (AcquireBackBuffer). CheckState's later ResetEx calls reuse the
//   same parameters, so it survives a mode change.
// - DirectX 7: DeviceOwnerDX7::Present(wait) calls IDirectDraw7::WaitForVerticalBlank before its Blt when `wait` is
//   true, which every game frame passes (g_renderer->Present(1)). The detour passes false: the same Blt, no wait.
// - DirectX 12 (RendererDX12): it has no exe function to hook; when it creates its device it calls this plugin's
//   export VSync_Off (GetProcAddress, so neither plugin depends on the other) and presents with sync interval 0 and
//   tearing allowed.
// d3d.h (DirectX 7) and d3d9.h cannot share a file: DirectX 7 is in VSyncDX7.cpp.
#include "RoPlugin.h"
#include "VSyncDX7.h"
#include "Render/DX9/DeviceOwnerDX9.h"

#include <d3d9.h>

namespace {
  constexpr const char* kName = "VSync";

  bool g_off;
  HRESULT (DeviceOwnerDX9::*g_createDevice)(UINT);

  struct DeviceDX9Hook : DeviceOwnerDX9 {
    HRESULT CreateDeviceDetour(UINT adapter) {
      const HRESULT result = (this->*g_createDevice)(adapter);
      if (FAILED(result) || !this->device) {
        return result;
      }
      this->presentation.PresentationInterval = D3DPRESENT_INTERVAL_IMMEDIATE;
      const HRESULT reset =
        this->device->ResetEx(&this->presentation, this->presentation.Windowed ? nullptr : &this->displayMode);
      if (FAILED(reset)) {
        return reset;
      }
      return this->AcquireBackBuffer();
    }
  };
}

// For RendererDX12: true when VSync is turned off.
extern "C" __declspec(dllexport) bool VSync_Off() {
  return g_off;
}

RO_PLUGIN_EXPORT bool RoPlugin_Init(const RoHostApi* host) {
  if (host->version < 6) {
    host->Log("%s: needs RoPluginHost API 6 for settings, found %u", kName, host->version);
    return false;
  }
  if (host->SettingBool(kName, "Enabled")) {
    host->Log("%s: on, as the game does: nothing to do", kName);
    return true;
  }
  g_off = true;
  host->Log("%s: off for DirectX 7, DirectX 9 and DirectX 12", kName);
  return ro::Hook(host, &DeviceOwnerDX9::CreateDevice, &DeviceDX9Hook::CreateDeviceDetour, g_createDevice, kName) &&
         InstallVSyncOffDX7(host, kName);
}
