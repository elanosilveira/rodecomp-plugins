#pragma once
#include "RendererCoreApi.h"
#include <cstddef>
#include <cstdint>

// Version 1, RendererCore_FrameStats: frozen layout, never changed.
struct RendererFrameStats {
  unsigned frames, presents;
  double seconds, opaqueUs, groundUs, alphaUs, queueUs, presentUs;
  unsigned groundMeshes, modelMeshes, spriteBatches, sprites;  // groundMeshes, modelMeshes: always 0 since 4.0.0
};

// Version 2, RendererCore_FrameStatsV2(out, sizeof *out). Totals over the published window (divide by v1.frames for
// per frame). Fields are only appended; `size` says how much the producer wrote, `version` its schema.
enum RendererStage : unsigned {
  RendererStageOpaque,     // opaque queues
  RendererStageGround,     // ground queues
  RendererStageAuxiliary,  // lightmapped auxiliary queue
  RendererStageSorted,     // topmost, depth-sorted alpha and additive queues
  RendererStageAlpha,      // alpha queues, sprites and the interface
  RendererStageOther,      // outside DrawQueues: render-to-texture, screenshots, frame callbacks
  RendererStageCount
};
// Drawing thread only, including when profiling is disabled.
extern "C" RENDERERCORE_API RendererStage RendererCore_CurrentStage();
struct RendererStageTotals {
  unsigned long long draws, vertices, triangles;
  double cpuUs;
};
enum RendererBuild : unsigned {
  RendererBuildGround,    // ground construction: always 0 since 4.0.0 (the game's own path is not timed)
  RendererBuildModel,     // model construction: always 0 since 4.0.0
  RendererBuildSprite,    // sprite / actor command construction
  RendererBuildUi,        // interface command construction
  RendererBuildCapture,   // PluginRenderer::CaptureState
  RendererBuildSnapshot,  // PluginRenderer::Snapshot (render-thread frame packet)
  RendererBuildCount
};
struct RendererBuildTotals {
  unsigned long long items;
  double cpuUs;
};
// Reported by a native driver once a frame (RendererCore_ReportDriver); all zero when no driver reports.
struct RendererDriverFrame {
  unsigned size;                        // sizeof(RendererDriverFrame) as the driver compiled it
  float gpuUs;                          // GPU time of the frame, 0 when not measured
  float fenceWaitUs;                    // CPU blocked on GPU fences this frame
  unsigned fenceWaits;
  unsigned uploads;                     // texture/buffer uploads this frame
  unsigned long long uploadBytes;
  unsigned long long memoryUsage;       // current video memory usage (gauge), 0 when unknown
  unsigned long long memoryBudget;      // current budget (gauge), 0 when unknown
  unsigned queueDepth;                  // frames/command lists in flight on the GPU (gauge)
};
inline constexpr unsigned RendererFrameStatsVersion = 2;
struct RendererFrameStatsV2 {
  unsigned version, size;               // written by the producer
  RendererFrameStats v1;
  unsigned buildFrames;                 // game-thread frames the build totals cover
  RendererStageTotals stage[RendererStageCount];
  RendererBuildTotals build[RendererBuildCount];
  unsigned long long sortedEntries;
  double sortUs;
  unsigned long long allocations, allocationBytes;  // per-frame container growth on the render paths
  unsigned long long queueDraws, queueCommands;     // queue batcher: draws issued / game commands they covered
  unsigned long long fenceWaits;                    // game thread waiting on the render thread (WaitDrawn)
  double fenceWaitUs;
  unsigned long long uploads, uploadBytes;          // RenderDevice::UploadTexture
  unsigned queueDepthMax;                           // frames in flight seen by the game thread
  unsigned texturesLive;                            // gauges at publish
  unsigned long long textureBytes;
  unsigned driverFrames;                            // RendererCore_ReportDriver calls in the window
  RendererDriverFrame driver;                       // sums; gauges hold the last report
};

#ifdef RENDERERCORE_EXPORTS
class RenderDevice;
// Called from the device's serialized draw/present path, never per primitive.
struct QueueTimer {
  long long start, last;
  QueueTimer();
  void Sample(long long& total);
  void Restart();
  ~QueueTimer();
};
// Draw-path totals: touched only under the device lock (DrawQueues, RenderDevice) or by PresentMeasured.
struct StageTotals {
  long long opaque, ground, alpha;
  unsigned spriteBatches, sprites;
  unsigned queueDraws, queueCommands;
  RendererStage current;  // stage CountDraw attributes to; RendererStageOther outside DrawQueues
  struct { unsigned long long draws, vertices, triangles; long long ticks; } stage[RendererStageCount];
  unsigned long long sortedEntries, allocations, allocationBytes, uploads, uploadBytes;
  long long sortTicks;
};
extern StageTotals g_stages;
// Game-thread totals, folded once a frame by BuildFrameEnd.
struct BuildTotals {
  unsigned long long items[RendererBuildCount];
  long long ticks[RendererBuildCount];
  unsigned long long fenceWaits, allocations, allocationBytes;
  long long fenceTicks;
  unsigned queueDepthMax;
};
extern BuildTotals g_build;
void PresentMeasured(RenderDevice& device);

inline long long StatsNow() {
  LARGE_INTEGER t;
  QueryPerformanceCounter(&t);
  return t.QuadPart;
}

// ---- Draw path (device lock held) ----
// One device draw. `triangles` 0 for points and lines.
inline void CountDraw(unsigned vertices, unsigned triangles) {
  auto& s = g_stages.stage[g_stages.current];
  ++s.draws;
  s.vertices += vertices;
  s.triangles += triangles;
}
// Sets the stage for CountDraw and its CPU time until the next switch; restores the previous one on exit.
struct StageScope {
  RendererStage previous;
  long long start;
  explicit StageScope(RendererStage stage) : previous(g_stages.current), start(StatsNow()) { g_stages.current = stage; }
  ~StageScope() {
    g_stages.stage[g_stages.current].ticks += StatsNow() - start;
    g_stages.current = previous;
  }
  StageScope(const StageScope&) = delete;
  StageScope& operator=(const StageScope&) = delete;
};
struct SortTimer {
  long long start = StatsNow();
  explicit SortTimer(std::size_t entries) { g_stages.sortedEntries += entries; }
  ~SortTimer() { g_stages.sortTicks += StatsNow() - start; }
};
inline void CountQueueBatch(unsigned draws, unsigned commands) {
  g_stages.queueDraws += draws;
  g_stages.queueCommands += commands;
}
inline void CountDrawAllocation(std::size_t bytes) {
  ++g_stages.allocations;
  g_stages.allocationBytes += bytes;
}
// reserve() that counts only real growth.
template <class Vector>
inline void ReserveCounted(Vector& v, std::size_t n) {
  if (n > v.capacity()) {
    CountDrawAllocation((n - v.capacity()) * sizeof(typename Vector::value_type));
    v.reserve(n);
  }
}
inline void CountUpload(unsigned w, unsigned h) {
  ++g_stages.uploads;
  g_stages.uploadBytes += 4ull * w * h;
}
// Texture gauges: any thread.
void TextureCreated(unsigned w, unsigned h);
void TextureRetired(unsigned w, unsigned h);

// ---- Game thread ----
struct BuildTimer {
  RendererBuild what;
  long long start = StatsNow();
  explicit BuildTimer(RendererBuild build, unsigned items = 1) : what(build) { g_build.items[build] += items; }
  ~BuildTimer() { g_build.ticks[what] += StatsNow() - start; }
  BuildTimer(const BuildTimer&) = delete;
  BuildTimer& operator=(const BuildTimer&) = delete;
};
// Around ext->WaitDrawn and other waits for the render thread/GPU.
struct FenceWaitTimer {
  long long start = StatsNow();
  ~FenceWaitTimer() {
    ++g_build.fenceWaits;
    g_build.fenceTicks += StatsNow() - start;
  }
};
inline void CountBuildAllocation(std::size_t bytes) {
  ++g_build.allocations;
  g_build.allocationBytes += bytes;
}
inline void NoteQueueDepth(unsigned depth) {
  if (depth > g_build.queueDepthMax) g_build.queueDepthMax = depth;
}
// Once per game frame (PluginRenderer::Present, before handing the frame over).
void BuildFrameEnd();
#endif

// Native drivers: once a frame, any thread. Safe to call when no PerfMonitor runs.
extern "C"
#ifdef RENDERERCORE_EXPORTS
__declspec(dllexport)
#else
__declspec(dllimport)
#endif
void RendererCore_ReportDriver(const RendererDriverFrame* frame);
