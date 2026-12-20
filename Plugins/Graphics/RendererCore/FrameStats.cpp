#include "RenderDevice.h"
#include "FrameStats.h"

#include <algorithm>
#include <cstring>

StageTotals g_stages{0, 0, 0, 0, 0, 0, 0, RendererStageOther};
BuildTotals g_build{};
RendererStage RendererCore_CurrentStage() { return g_stages.current; }
namespace {
  SRWLOCK lock = SRWLOCK_INIT;
  RendererFrameStatsV2 published{};
  ULONGLONG publishedAt = 0;
  long long windowStart, queues, presents;
  unsigned frames, successes, attempts;

  // Game-thread and driver totals handed across threads: folded under `pending` and taken at publish.
  SRWLOCK pending = SRWLOCK_INIT;
  BuildTotals buildWindow{};
  unsigned buildFrames;
  RendererDriverFrame driverWindow{};
  unsigned driverFrames;

  volatile LONG texturesLive;
  alignas(8) volatile LONG64 textureBytes;

  const long long hz = [] { LARGE_INTEGER f; QueryPerformanceFrequency(&f); return f.QuadPart; }();
}

QueueTimer::QueueTimer() : start(StatsNow()), last(start) {
  if (!windowStart) windowStart = start;
}
void QueueTimer::Restart() { last = StatsNow(); }
void QueueTimer::Sample(long long& total) {
  const auto end = StatsNow();
  total += end - last;
  last = end;
}
QueueTimer::~QueueTimer() {
  queues += StatsNow() - start;
  ++frames;
}

void TextureCreated(unsigned w, unsigned h) {
  _InterlockedIncrement(&texturesLive);
  InterlockedExchangeAdd64(&textureBytes, 4ll * w * h);
}
void TextureRetired(unsigned w, unsigned h) {
  _InterlockedDecrement(&texturesLive);
  InterlockedExchangeAdd64(&textureBytes, -4ll * w * h);
}

void BuildFrameEnd() {
  AcquireSRWLockExclusive(&pending);
  for (unsigned i = 0; i < RendererBuildCount; ++i) {
    buildWindow.items[i] += g_build.items[i];
    buildWindow.ticks[i] += g_build.ticks[i];
  }
  buildWindow.fenceWaits += g_build.fenceWaits;
  buildWindow.fenceTicks += g_build.fenceTicks;
  buildWindow.allocations += g_build.allocations;
  buildWindow.allocationBytes += g_build.allocationBytes;
  buildWindow.queueDepthMax = std::max(buildWindow.queueDepthMax, g_build.queueDepthMax);
  ++buildFrames;
  ReleaseSRWLockExclusive(&pending);
  g_build = {};
}

extern "C" __declspec(dllexport) void RendererCore_ReportDriver(const RendererDriverFrame* frame) {
  if (!frame || frame->size < sizeof(unsigned)) return;
  RendererDriverFrame in{};
  std::memcpy(&in, frame, std::min<std::size_t>(frame->size, sizeof(in)));
  AcquireSRWLockExclusive(&pending);
  RendererDriverFrame& d = driverWindow;
  d.gpuUs += in.gpuUs;
  d.fenceWaitUs += in.fenceWaitUs;
  d.fenceWaits += in.fenceWaits;
  d.uploads += in.uploads;
  d.uploadBytes += in.uploadBytes;
  d.memoryUsage = in.memoryUsage;
  d.memoryBudget = in.memoryBudget;
  d.queueDepth = in.queueDepth;
  buildWindow.queueDepthMax = std::max(buildWindow.queueDepthMax, in.queueDepth);
  ++driverFrames;
  ReleaseSRWLockExclusive(&pending);
}

void PresentMeasured(RenderDevice& device) {
  const auto start = StatsNow();
  const HRESULT result = device.Present();
  const auto end = StatsNow();
  presents += end - start;
  ++attempts;
  if (result == S_OK) ++successes;
  if (!frames || end - windowStart < hz) return;
  // A map loader can upload resources while presentation is publishing this window.
  auto guard = device.HoldLock();
  const double us = 1e6 / double(hz);
  const double perFrame = us / frames;

  RendererFrameStatsV2 next{};
  next.version = RendererFrameStatsVersion;
  next.size = sizeof(next);
  next.v1 = {frames, successes, double(end - windowStart) / hz, g_stages.opaque * perFrame,
             g_stages.ground * perFrame, g_stages.alpha * perFrame, queues * perFrame, presents * us / attempts,
             0, 0, g_stages.spriteBatches, g_stages.sprites};
  for (unsigned i = 0; i < RendererStageCount; ++i) {
    const auto& s = g_stages.stage[i];
    next.stage[i] = {s.draws, s.vertices, s.triangles, s.ticks * us};
  }
  next.sortedEntries = g_stages.sortedEntries;
  next.sortUs = g_stages.sortTicks * us;
  next.allocations = g_stages.allocations;
  next.allocationBytes = g_stages.allocationBytes;
  next.queueDraws = g_stages.queueDraws;
  next.queueCommands = g_stages.queueCommands;
  next.uploads = g_stages.uploads;
  next.uploadBytes = g_stages.uploadBytes;

  AcquireSRWLockExclusive(&pending);
  next.buildFrames = buildFrames;
  for (unsigned i = 0; i < RendererBuildCount; ++i) next.build[i] = {buildWindow.items[i], buildWindow.ticks[i] * us};
  next.allocations += buildWindow.allocations;
  next.allocationBytes += buildWindow.allocationBytes;
  next.fenceWaits = buildWindow.fenceWaits;
  next.fenceWaitUs = buildWindow.fenceTicks * us;
  next.queueDepthMax = buildWindow.queueDepthMax;
  next.driverFrames = driverFrames;
  next.driver = driverWindow;
  next.driver.size = sizeof(RendererDriverFrame);
  buildWindow = {};
  buildFrames = 0;
  // Gauges persist across windows; sums restart.
  const RendererDriverFrame last = driverWindow;
  driverWindow = {};
  driverWindow.memoryUsage = last.memoryUsage;
  driverWindow.memoryBudget = last.memoryBudget;
  driverWindow.queueDepth = last.queueDepth;
  driverFrames = 0;
  ReleaseSRWLockExclusive(&pending);
  next.texturesLive = unsigned(texturesLive);
  next.textureBytes = static_cast<unsigned long long>(std::max<LONG64>(0, _InterlockedCompareExchange64(&textureBytes, 0, 0)));

  AcquireSRWLockExclusive(&lock);
  published = next;
  publishedAt = GetTickCount64();
  ReleaseSRWLockExclusive(&lock);
  const RendererStage current = g_stages.current;
  g_stages = {};
  g_stages.current = current;
  windowStart = end;
  queues = presents = 0;
  frames = successes = attempts = 0;
}

extern "C" __declspec(dllexport) bool RendererCore_FrameStats(RendererFrameStats* out) {
  if (!out) return false;
  AcquireSRWLockShared(&lock);
  *out = published.v1;
  const bool fresh = out->frames && GetTickCount64() - publishedAt < 2500;
  ReleaseSRWLockShared(&lock);
  return fresh;
}

// Copies min(size, sizeof(RendererFrameStatsV2)) bytes; a caller built against a longer struct sees `size` shorter.
extern "C" __declspec(dllexport) bool RendererCore_FrameStatsV2(RendererFrameStatsV2* out, unsigned size) {
  if (!out || size < 2 * sizeof(unsigned)) return false;
  AcquireSRWLockShared(&lock);
  std::memcpy(out, &published, std::min<std::size_t>(size, sizeof(published)));
  const bool fresh = published.v1.frames && GetTickCount64() - publishedAt < 2500;
  ReleaseSRWLockShared(&lock);
  return fresh;
}
