// DirectX 9: DeviceOwnerDX9::Present (hooked) copies the finished back buffer (world and interface) into one of a
// ring of video-memory render targets with StretchRect, which the GPU runs in its own time, and marks it with an
// event query. A later Present reads each copy whose query has completed into a system-memory surface
// (GetRenderTargetData, a plain transfer by then) and hands the pixels to the encoder thread: the game never waits for
// the GPU to finish the frame it is presenting. DeviceOwnerDX9::Close (hooked) releases the surfaces with the device.
#include <d3d9.h>

#include "Capture.h"
#include "Encoder.h"

#include "Render/DX9/DeviceOwnerDX9.h"

namespace recorder {
  bool g_nativePresented = false;

  namespace {
    HRESULT (DeviceOwnerDX9::*g_present)(unsigned char);
    HRESULT (DeviceOwnerDX9::*g_close)();

    // Three frames in flight cover the frames Direct3D 9 queues ahead by default.
    constexpr unsigned kRing = 3;

    struct Copy {
      IDirect3DSurface9* target = nullptr;  // D3DPOOL_DEFAULT render target
      IDirect3DQuery9* done = nullptr;
      long long presented = 0;
      bool pending = false;
    };

    struct Ring {
      IDirect3DDevice9* device = nullptr;
      UINT width = 0, height = 0;
      Copy copies[kRing];
      IDirect3DSurface9* readable = nullptr;  // D3DPOOL_SYSTEMMEM, the size of the back buffer
      unsigned next = 0;
      bool warned = false;

      void Release() {
        for (Copy& copy : copies) {
          if (copy.target) copy.target->Release();
          if (copy.done) copy.done->Release();
          copy = Copy{};
        }
        if (readable) readable->Release();
        readable = nullptr;
        device = nullptr;
        width = height = 0;
        next = 0;
      }

      bool Create(IDirect3DDevice9* owner, UINT w, UINT h) {
        Release();
        device = owner;
        width = w;
        height = h;
        for (Copy& copy : copies) {
          if (FAILED(owner->CreateRenderTarget(w, h, D3DFMT_X8R8G8B8, D3DMULTISAMPLE_NONE, 0, FALSE, &copy.target, nullptr)) ||
              FAILED(owner->CreateQuery(D3DQUERYTYPE_EVENT, &copy.done))) {
            Release();
            return false;
          }
        }
        if (FAILED(owner->CreateOffscreenPlainSurface(w, h, D3DFMT_X8R8G8B8, D3DPOOL_SYSTEMMEM, &readable, nullptr))) {
          Release();
          return false;
        }
        return true;
      }

      // Reads a finished copy; `wait` spins until the GPU has run it (only when a recording ends).
      bool Read(Copy& copy, bool wait) {
        if (!copy.pending) return true;
        for (;;) {
          const HRESULT state = copy.done->GetData(nullptr, 0, wait ? D3DGETDATA_FLUSH : 0);
          if (state == S_OK) break;
          if (state != S_FALSE) {
            copy.pending = false;
            Drop(1);
            return true;
          }
          if (!wait) return false;
          SwitchToThread();
        }
        copy.pending = false;
        D3DLOCKED_RECT locked;
        if (FAILED(device->GetRenderTargetData(copy.target, readable)) || FAILED(readable->LockRect(&locked, nullptr, D3DLOCK_READONLY))) {
          Drop(1);
          return true;
        }
        Submit(locked.pBits, static_cast<unsigned>(locked.Pitch), width, height, copy.presented);
        readable->UnlockRect();
        return true;
      }

      // The copies in the order they were made, oldest first; each is read only once the one before it was.
      void ReadFinished(bool wait) {
        for (unsigned i = 0; i < kRing; ++i) {
          if (!Read(copies[(next + i) % kRing], wait)) return;
        }
      }
    } g_ring;

    void Capture(DeviceOwnerDX9& owner) {
      IDirect3DDevice9* device = owner.device;
      if (!device || !owner.backBuffer) return;
      const bool recording = Accepting();
      if (g_ring.device && (g_ring.device != device || !recording)) {
        // Recording ended (or the device changed): the copies still on the way belong to this recording.
        if (g_ring.device == device) g_ring.ReadFinished(true);
        g_ring.Release();
      }
      if (!recording) return;
      g_ring.ReadFinished(false);

      LARGE_INTEGER now;
      QueryPerformanceCounter(&now);
      if (!Due(now.QuadPart)) return;
      const D3DSURFACE_DESC& desc = owner.backBufferDescription;
      if (desc.Format != D3DFMT_X8R8G8B8 && desc.Format != D3DFMT_A8R8G8B8) {
        if (!g_ring.warned) g_host->Log("%s: back buffer format %u is not 32-bit, nothing recorded", kName, static_cast<unsigned>(desc.Format));
        g_ring.warned = true;
        Drop(1);
        return;
      }
      if (g_ring.width != desc.Width || g_ring.height != desc.Height || !g_ring.device) {
        if (g_ring.device) g_ring.ReadFinished(true);
        if (!g_ring.Create(device, desc.Width, desc.Height)) {
          if (!g_ring.warned) g_host->Log("%s: no video memory for the capture surfaces, nothing recorded", kName);
          g_ring.warned = true;
          Drop(1);
          return;
        }
      }
      Copy& copy = g_ring.copies[g_ring.next];
      if (copy.pending && !g_ring.Read(copy, false)) {
        // The GPU is three frames behind: this frame is skipped rather than waited for.
        Drop(1);
        return;
      }
      if (FAILED(device->StretchRect(owner.backBuffer, nullptr, copy.target, nullptr, D3DTEXF_NONE))) {
        Drop(1);
        return;
      }
      copy.done->Issue(D3DISSUE_END);
      copy.presented = now.QuadPart;
      copy.pending = true;
      g_ring.next = (g_ring.next + 1) % kRing;
    }

    struct DeviceOwnerHook : DeviceOwnerDX9 {
      HRESULT PresentDetour(unsigned char option) {
        Capture(*this);
        g_nativePresented = true;
        return (this->*g_present)(option);
      }

      HRESULT CloseDetour() {
        if (g_ring.device == this->device) g_ring.Release();
        return (this->*g_close)();
      }
    };
  }

  void FlushDX9() {
    if (g_ring.device) {
      g_ring.ReadFinished(true);
      g_ring.Release();
    }
  }

  bool InstallCaptureDX9(const RoHostApi* host) {
    return ro::Hook(host, &DeviceOwnerDX9::Present, &DeviceOwnerHook::PresentDetour, g_present, kName) &&
           ro::Hook(host, &DeviceOwnerDX9::Close, &DeviceOwnerHook::CloseDetour, g_close, kName);
  }
}
