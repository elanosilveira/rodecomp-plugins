// What the plugin renderers report about themselves, when one is loaded: RendererCore's frame statistics (frames
// submitted, presents, CPU time of its stages) and RendererDX12's command counters. Both are looked up by name in
// their DLLs, never linked: without them (DirectX 9, an older renderer) the figures are simply absent.
#ifndef RAGEXE_PLUGIN_PERFMONITOR_RENDERER_H
#define RAGEXE_PLUGIN_PERFMONITOR_RENDERER_H

#include "../../Graphics/RendererCore/FrameStats.h"

namespace perf {
  // RendererDX12Stats as RendererDX12_GetStats fills it (RendererDX12Api.h, 2.1.1): plain floats, copied here so
  // PerfMonitor needn't include Direct3D 12's headers. Fields are only ever appended there.
  struct Dx12Stats {
    float frames, draws, pipelines, rootBinds, tables, tablesReused, descriptorCopies, constants, vertexBinds, barriers,
      copies, executes, signals, gpuMs, waitMs, sortedEntries, sortMs;
  };

  // RendererDX12Telemetry as RendererDX12_GetTelemetry fills it (always on): copied here, append-only.
  struct Dx12Telemetry {
    unsigned size, version, flags;  // flags: 1 offscreen, 2 uncapped, 4 tearing, 8 early submit, 16 render thread
    float seconds, submittedFps, completedFps, presentedFps, displayedFps, presentCpuMs, fenceWaitMs, signalsPerFrame,
      executesPerFrame, barrierCallsPerFrame, transitionsPerFrame;
    unsigned long long submittedFence, completedFence;
    unsigned framesInFlight;
  };

  struct RendererSecond {
    bool core;  // `frame` holds RendererCore's last one-second window
    bool dx12;  // `dx12Stats` holds RendererDX12's counters
    bool coreV2;  // `frameV2` holds RendererCore's granular window (RendererCore 2.1+); frameV2.v1 == frame
    RendererFrameStats frame;
    RendererFrameStatsV2 frameV2;
    Dx12Stats dx12Stats;
    bool dx12Telemetry;  // `telemetry` holds RendererDX12's always-on present/fence window
    Dx12Telemetry telemetry;
  };

  // Monitor thread, once a second.
  void PollRenderer();
  // The latest poll. Any thread.
  RendererSecond Renderer();
}

#endif
