// DirectX 9: the game creates its device (DeviceOwnerDX9::CreateDevice) with PresentationInterval left at 0,
// D3DPRESENT_INTERVAL_DEFAULT, so every IDirect3DDevice9Ex::Present waits for the display's refresh (fullscreen) or
// the compositor's pacing (window). After CreateDevice succeeds the detour sets D3DPRESENT_INTERVAL_IMMEDIATE in the
// device's D3DPRESENT_PARAMETERS and applies it with ResetEx (a 9Ex device keeps its resources across ResetEx), then
// takes the new back buffer as CreateDevice does (AcquireBackBuffer). CheckState's later ResetEx calls reuse the same
// parameters, so the setting survives a mode change. DirectX 7 and the DirectX 12 plugin are left as they are.
#include "RoPlugin.h"
#include "Render/DX9/DeviceOwnerDX9.h"

#include <d3d9.h>

namespace {
  constexpr const char* kName = "UncappedFrameRate";

  HRESULT (DeviceOwnerDX9::*g_createDevice)(UINT);

  struct DeviceHook : DeviceOwnerDX9 {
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

RO_PLUGIN_EXPORT bool RoPlugin_Init(const RoHostApi* host) {
  return ro::Hook(host, &DeviceOwnerDX9::CreateDevice, &DeviceHook::CreateDeviceDetour, g_createDevice, kName);
}
