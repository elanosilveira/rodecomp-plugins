#include "VSyncDX7.h"

#include "RoPlugin.h"
#include "Render/DX7/DeviceOwnerDX7.h"

namespace {
  HRESULT (DeviceOwnerDX7::*g_present)(bool);

  struct DeviceDX7Hook : DeviceOwnerDX7 {
    // `wait` only adds IDirectDraw7::WaitForVerticalBlank before the same Blt; false skips it.
    HRESULT PresentDetour(bool) {
      return (this->*g_present)(false);
    }
  };
}

bool InstallVSyncOffDX7(const RoHostApi* host, const char* plugin) {
  return ro::Hook(host, &DeviceOwnerDX7::Present, &DeviceDX7Hook::PresentDetour, g_present, plugin);
}
