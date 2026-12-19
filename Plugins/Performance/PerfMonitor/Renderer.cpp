#include "Renderer.h"

#include <windows.h>

#include <cstddef>

namespace perf {
  namespace {
    using CoreFrameStats = bool(__cdecl*)(RendererFrameStats*);
    using CoreFrameStatsV2 = bool(__cdecl*)(RendererFrameStatsV2*, unsigned);
    using Dx12GetStats = bool(__cdecl*)(Dx12Stats*);
    using Dx12GetTelemetry = bool(__cdecl*)(Dx12Telemetry*);

    SRWLOCK g_lock = SRWLOCK_INIT;
    RendererSecond g_renderer;

    // Looked up again each second: the renderer plugins load with the host, but a lookup is cheap and this way a
    // missing DLL or export is never cached as an error.
    template <class Function>
    Function Find(const char* module, const char* name) {
      const HMODULE handle = GetModuleHandleA(module);
      return handle != nullptr ? reinterpret_cast<Function>(GetProcAddress(handle, name)) : nullptr;
    }
  }

  void PollRenderer() {
    RendererSecond second = {};
    if (const CoreFrameStats core = Find<CoreFrameStats>("RendererCore.dll", "RendererCore_FrameStats")) {
      second.core = core(&second.frame) && second.frame.seconds > 0;
    }
    if (second.core) {
      if (const CoreFrameStatsV2 v2 = Find<CoreFrameStatsV2>("RendererCore.dll", "RendererCore_FrameStatsV2")) {
        // Same window as `frame`; an older or newer producer reports its own size, only the common prefix is used.
        second.coreV2 = v2(&second.frameV2, sizeof(second.frameV2)) && second.frameV2.version >= 2 &&
                        second.frameV2.size >= sizeof(RendererFrameStatsV2) && second.frameV2.v1.seconds > 0;
      }
    }
    if (const Dx12GetStats dx12 = Find<Dx12GetStats>("RendererDX12.dll", "RendererDX12_GetStats")) {
      // Room for fields a newer RendererDX12 appends; only the known prefix is kept.
      union {
        Dx12Stats stats;
        float room[128];
      } buffer = {};
      second.dx12 = dx12(&buffer.stats);
      second.dx12Stats = buffer.stats;
    }
    if (const Dx12GetTelemetry telemetry = Find<Dx12GetTelemetry>("RendererDX12.dll", "RendererDX12_GetTelemetry")) {
      Dx12Telemetry t = {};
      t.size = sizeof(t);
      // The producer writes min(size, its own) bytes and reports how many; a shorter (older) one leaves the rest 0.
      second.dx12Telemetry = telemetry(&t) && t.version >= 1 && t.size >= offsetof(Dx12Telemetry, transitionsPerFrame) + sizeof(float);
      second.telemetry = t;
    }
    AcquireSRWLockExclusive(&g_lock);
    g_renderer = second;
    ReleaseSRWLockExclusive(&g_lock);
  }

  RendererSecond Renderer() {
    AcquireSRWLockShared(&g_lock);
    const RendererSecond second = g_renderer;
    ReleaseSRWLockShared(&g_lock);
    return second;
  }
}
