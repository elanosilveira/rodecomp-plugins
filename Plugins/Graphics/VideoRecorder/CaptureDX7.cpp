// DirectX 7: DeviceOwnerDX7::Present (hooked) locks the render target the frame was drawn to, as
// CRendererDX7::Present itself does right before, and copies it for the encoder thread. DirectDraw offers no
// asynchronous readback; this renderer already waits for its lock every frame.
#include "Capture.h"
#include "Encoder.h"

#include "Render/DX7/DeviceOwnerDX7.h"

#include <vector>

namespace recorder {
  namespace {
    HRESULT (DeviceOwnerDX7::*g_present)(bool);
    std::vector<std::uint32_t> g_converted;
    bool g_warned;

    int Shift(DWORD mask) {
      int shift = 0;
      while (mask && !(mask & 1)) mask >>= 1, ++shift;
      return shift;
    }

    // 16-bit surfaces (5-6-5 or 5-5-5) to BGRA.
    void Convert16(const DDSURFACEDESC2& desc) {
      const DDPIXELFORMAT& format = desc.ddpfPixelFormat;
      const int rs = Shift(format.dwRBitMask), gs = Shift(format.dwGBitMask), bs = Shift(format.dwBBitMask);
      const DWORD rm = format.dwRBitMask >> rs, gm = format.dwGBitMask >> gs, bm = format.dwBBitMask >> bs;
      g_converted.resize(static_cast<std::size_t>(desc.dwWidth) * desc.dwHeight);
      for (DWORD y = 0; y < desc.dwHeight; ++y) {
        const auto* row = reinterpret_cast<const std::uint16_t*>(static_cast<const std::uint8_t*>(desc.lpSurface) + y * desc.lPitch);
        std::uint32_t* out = &g_converted[static_cast<std::size_t>(y) * desc.dwWidth];
        for (DWORD x = 0; x < desc.dwWidth; ++x) {
          const DWORD p = row[x];
          const DWORD r = ((p >> rs) & rm) * 255 / rm, gr = ((p >> gs) & gm) * 255 / gm, b = ((p >> bs) & bm) * 255 / bm;
          out[x] = 0xFF000000u | (r << 16) | (gr << 8) | b;
        }
      }
    }

    void Capture(DeviceOwnerDX7& owner) {
      IDirectDrawSurface7* target = owner.renderTarget;
      if (!target || !Accepting()) return;
      LARGE_INTEGER now;
      QueryPerformanceCounter(&now);
      if (!Due(now.QuadPart)) return;
      DDSURFACEDESC2 desc = {sizeof(desc)};
      if (FAILED(target->Lock(nullptr, &desc, DDLOCK_WAIT | DDLOCK_READONLY, nullptr))) {
        Drop(1);
        return;
      }
      const DWORD bits = desc.ddpfPixelFormat.dwRGBBitCount;
      if (bits == 32) {
        Submit(desc.lpSurface, static_cast<unsigned>(desc.lPitch), desc.dwWidth, desc.dwHeight, now.QuadPart);
      } else if (bits == 16 && desc.ddpfPixelFormat.dwRBitMask && desc.ddpfPixelFormat.dwGBitMask && desc.ddpfPixelFormat.dwBBitMask) {
        Convert16(desc);
        Submit(g_converted.data(), desc.dwWidth * 4, desc.dwWidth, desc.dwHeight, now.QuadPart);
      } else {
        if (!g_warned) g_host->Log("%s: %u-bit DirectX 7 surface, nothing recorded", kName, static_cast<unsigned>(bits));
        g_warned = true;
        Drop(1);
      }
      target->Unlock(nullptr);
    }

    struct DeviceOwnerHook : DeviceOwnerDX7 {
      HRESULT PresentDetour(bool wait) {
        Capture(*this);
        g_nativePresented = true;
        return (this->*g_present)(wait);
      }
    };
  }

  bool InstallCaptureDX7(const RoHostApi* host) {
    return ro::Hook(host, &DeviceOwnerDX7::Present, &DeviceOwnerHook::PresentDetour, g_present, kName);
  }
}
