#include "RendererDX12Api.h"

#include "../RendererCore/RendererCoreApi.h"

#include "Render/Primitives/RenderPrimitive.h"
#include "Render/RenderSystemBase.h"

#include <algorithm>
#include <cstddef>
#include <cstdarg>
#include <cstdio>
#include <utility>
#include <vector>

std::atomic<unsigned> diagFlagsDX12{0};

namespace {
  DeviceDX12* g_device;
  // RendererDX12_GetStats may run on a background reader (PerfMonitor): it holds this shared while it reads the device,
  // and SetActiveDeviceDX12 exclusive, so the device is not torn down under it (DeviceDX12::Close clears it first).
  SRWLOCK g_deviceLock = SRWLOCK_INIT;
  std::vector<std::pair<RendererDX12FrameCallback, void*>> g_frameCallbacks;
  std::vector<std::pair<RendererDX12WorldCallback, void*>> g_worldCallbacks;
  std::vector<std::pair<RendererDX12DrawCallback, void*>> g_drawCallbacks;
  // One per draw callback, in the same order; null: the callback wants every command.
  std::vector<RendererDX12DrawFilter> g_drawFilters;
  std::vector<std::pair<RendererDX12StageCallback, void*>> g_stageCallbacks;
  std::vector<std::pair<RendererDX12PublishCallback, void*>> g_publishCallbacks;
  bool g_renderThread;
  RendererDX12WorldCallback g_filteredWorld;
  RendererDX12StageCallback g_filteredStage;
  bool (*g_passWanted)(unsigned sequence, unsigned stage);
  RendererDX12DrawCallback g_demandDraw;
  bool (*g_drawWanted)(unsigned sequence);
  RendererDX12DiagnosticSink g_diagSink = {};
  void* g_diagUser = nullptr;
  SRWLOCK g_diagLock = SRWLOCK_INIT;
}

bool RendererDX12_SetDiagnosticSink(const RendererDX12DiagnosticSink* sink, void* user) {
  AcquireSRWLockExclusive(&g_diagLock);
  if (!sink) {
    g_diagSink = {};
    g_diagUser = nullptr;
  } else if (!((sink->version == 1 && sink->size >= offsetof(RendererDX12DiagnosticSink, initializing)) ||
               (sink->version == 2 && sink->size >= sizeof(*sink)))) {
    ReleaseSRWLockExclusive(&g_diagLock);
    return false;
  } else {
    g_diagSink = {};
    std::memcpy(&g_diagSink, sink, sink->version == 1 ? offsetof(RendererDX12DiagnosticSink, initializing) : sizeof(*sink));
    g_diagUser = user;
  }
  diagFlagsDX12.store(!sink ? 0u : DiagActive | (g_diagSink.trackResources ? DiagResources : 0u) |
                      (g_diagSink.markers ? DiagMarkers : 0u));
  ReleaseSRWLockExclusive(&g_diagLock);
  return true;
}

void DiagInitializingDX12(ID3D12Device* device, IDXGIFactory4* factory) {
  AcquireSRWLockShared(&g_diagLock);
  const auto fn = g_diagSink.initializing;
  void* user = g_diagUser;
  ReleaseSRWLockShared(&g_diagLock);
  if (fn) fn(device, factory, user);
}

void DiagStageDX12(const char* name, unsigned code, unsigned long long value) {
  if (!diagFlagsDX12.load(std::memory_order_relaxed)) return;
  AcquireSRWLockShared(&g_diagLock);
  const auto fn = g_diagSink.stage;
  void* user = g_diagUser;
  ReleaseSRWLockShared(&g_diagLock);
  if (fn) fn(name, code, value, user);
}

void DiagInitFailedDX12(const char* stage, long hr) {
  AcquireSRWLockShared(&g_diagLock);
  const auto fn = g_diagSink.initFailed;
  void* user = g_diagUser;
  ReleaseSRWLockShared(&g_diagLock);
  if (fn) fn(stage, hr, user);
}

void DiagDeviceReadyDX12(ID3D12Device* device, IDXGIFactory4* factory, IDXGISwapChain3* swapChain,
                         const RendererDX12DeviceInfo& info) {
  AcquireSRWLockShared(&g_diagLock);
  const auto fn = g_diagSink.deviceReady;
  void* user = g_diagUser;
  ReleaseSRWLockShared(&g_diagLock);
  if (fn) fn(device, factory, swapChain, &info, user);
}

void DiagDeviceLostDX12(ID3D12Device* device, const char* where, long hr) {
  AcquireSRWLockShared(&g_diagLock);
  const auto fn = g_diagSink.deviceLost;
  void* user = g_diagUser;
  ReleaseSRWLockShared(&g_diagLock);
  if (fn) fn(device, where, hr, user);
}

void DiagDeviceClosingDX12(ID3D12Device* device) {
  AcquireSRWLockShared(&g_diagLock);
  const auto fn = g_diagSink.deviceClosing;
  void* user = g_diagUser;
  ReleaseSRWLockShared(&g_diagLock);
  if (fn) fn(device, user);
}

bool RendererDX12_AddPublishCallback(RendererDX12PublishCallback callback, void* user) {
  const std::pair<RendererDX12PublishCallback, void*> entry(callback, user);
  if (!callback || std::find(g_publishCallbacks.begin(), g_publishCallbacks.end(), entry) != g_publishCallbacks.end()) {
    return false;
  }
  g_publishCallbacks.push_back(entry);
  return true;
}

void RendererDX12_RemovePublishCallback(RendererDX12PublishCallback callback, void* user) {
  const auto found = std::find(g_publishCallbacks.begin(), g_publishCallbacks.end(), std::make_pair(callback, user));
  if (found != g_publishCallbacks.end()) {
    g_publishCallbacks.erase(found);
  }
}

bool RendererDX12_HasPublishCallbacks() { return !g_publishCallbacks.empty(); }

unsigned RendererDX12_DrawingSequence() {
  return g_device ? g_device->drawing.sequence : 0;
}

const void* RendererDX12_OriginalCommand(const void* command) {
  if (!g_device) return command;
  const DeviceDX12::Drawing& drawing = g_device->drawing;
  const auto* copy = static_cast<const RenderCommand*>(command);
  if (!drawing.begin || copy < drawing.begin || copy >= drawing.end) return command;
  return drawing.originals[copy - drawing.begin];
}

bool RendererDX12_GetStats(RendererDX12Stats* out) {
  if (!out) return false;
  AcquireSRWLockShared(&g_deviceLock);
  const bool result = g_device && g_device->Stats(*out);
  ReleaseSRWLockShared(&g_deviceLock);
  return result;
}

bool RendererDX12_GetTelemetry(RendererDX12Telemetry* out) {
  if (!out || out->size < offsetof(RendererDX12Telemetry, flags)) return false;
  AcquireSRWLockShared(&g_deviceLock);
  const bool result = g_device && g_device->Telemetry(*out);
  ReleaseSRWLockShared(&g_deviceLock);
  return result;
}

bool RendererDX12_RenderThread() {
  return g_device && g_device->Threaded();
}

void PublishFrameDX12(unsigned sequence) {
  for (std::size_t i = 0; i < g_publishCallbacks.size(); ++i) {
    g_publishCallbacks[i].first(sequence, g_publishCallbacks[i].second);
  }
}

void SetRenderThreadDX12(bool enabled) {
  g_renderThread = enabled;
}

bool RenderThreadDX12() {
  return g_renderThread;
}

DeviceDX12* RendererDX12_Device() {
  return g_device;
}

extern "C" __declspec(dllexport) bool RendererDX12_RequestReadback() {
  if (!g_device) return false;
  g_device->RequestReadback();
  return true;
}

bool RendererDX12_AddFrameCallback(RendererDX12FrameCallback callback, void* user) {
  const std::pair<RendererDX12FrameCallback, void*> entry(callback, user);
  if (!callback || std::find(g_frameCallbacks.begin(), g_frameCallbacks.end(), entry) != g_frameCallbacks.end()) {
    return false;
  }
  g_frameCallbacks.push_back(entry);
  return true;
}

void RendererDX12_RemoveFrameCallback(RendererDX12FrameCallback callback, void* user) {
  const auto found = std::find(g_frameCallbacks.begin(), g_frameCallbacks.end(), std::make_pair(callback, user));
  if (found != g_frameCallbacks.end()) {
    g_frameCallbacks.erase(found);
  }
}

bool RendererDX12_AddWorldCallback(RendererDX12WorldCallback callback, void* user) {
  const std::pair<RendererDX12WorldCallback, void*> entry(callback, user);
  if (!callback || std::find(g_worldCallbacks.begin(), g_worldCallbacks.end(), entry) != g_worldCallbacks.end()) {
    return false;
  }
  g_worldCallbacks.push_back(entry);
  return true;
}

void RendererDX12_RemoveWorldCallback(RendererDX12WorldCallback callback, void* user) {
  const auto found = std::find(g_worldCallbacks.begin(), g_worldCallbacks.end(), std::make_pair(callback, user));
  if (found != g_worldCallbacks.end()) {
    g_worldCallbacks.erase(found);
  }
}

bool RendererDX12_AddDrawCallback(RendererDX12DrawCallback callback, void* user) {
  const std::pair<RendererDX12DrawCallback, void*> entry(callback, user);
  if (!callback || std::find(g_drawCallbacks.begin(), g_drawCallbacks.end(), entry) != g_drawCallbacks.end()) {
    return false;
  }
  g_drawCallbacks.push_back(entry);
  g_drawFilters.push_back(nullptr);
  return true;
}

bool RendererDX12_AddFilteredDrawCallback(RendererDX12DrawCallback callback, RendererDX12DrawFilter filter, void* user) {
  if (!RendererDX12_AddDrawCallback(callback, user)) return false;
  g_drawFilters.back() = filter;
  return true;
}

void RendererDX12_RemoveDrawCallback(RendererDX12DrawCallback callback, void* user) {
  const auto found = std::find(g_drawCallbacks.begin(), g_drawCallbacks.end(), std::make_pair(callback, user));
  if (found != g_drawCallbacks.end()) {
    g_drawFilters.erase(g_drawFilters.begin() + (found - g_drawCallbacks.begin()));
    g_drawCallbacks.erase(found);
  }
}

bool DrawWantedDX12(const void* command) {
  for (std::size_t i = 0; i < g_drawCallbacks.size(); ++i) {
    if (!g_drawFilters[i] || g_drawFilters[i](command, g_drawCallbacks[i].second)) return true;
  }
  return false;
}

bool RendererDX12_AddStageCallback(RendererDX12StageCallback callback, void* user) {
  const std::pair<RendererDX12StageCallback, void*> entry(callback, user);
  if (!callback || std::find(g_stageCallbacks.begin(), g_stageCallbacks.end(), entry) != g_stageCallbacks.end()) {
    return false;
  }
  g_stageCallbacks.push_back(entry);
  return true;
}

void RendererDX12_RemoveStageCallback(RendererDX12StageCallback callback, void* user) {
  const auto found = std::find(g_stageCallbacks.begin(), g_stageCallbacks.end(), std::make_pair(callback, user));
  if (found != g_stageCallbacks.end()) {
    g_stageCallbacks.erase(found);
  }
}

bool RendererDX12_TextureSrv(const void* texture, D3D12_CPU_DESCRIPTOR_HANDLE* srv) {
  if (!g_device) {
    return false;
  }
  *srv = g_device->TextureSrv(g_device->ResolveTexture(texture));
  return true;
}

void RendererDX12_MarkGpu(const char* point) {
  if (g_device) g_device->Mark(point);
}

long RendererDX12_Resize(CRenderSystemBase* renderSystem, unsigned width, unsigned height, bool fullscreen) {
  if (!renderSystem || renderSystem->Backend() != BackendDX12) return E_INVALIDARG;
  return RendererCore_Resize(renderSystem, width, height, fullscreen);
}

void SetActiveDeviceDX12(DeviceDX12* device) {
  AcquireSRWLockExclusive(&g_deviceLock);
  g_device = device;
  ReleaseSRWLockExclusive(&g_deviceLock);
}

namespace {
  void (*g_log)(const char*, ...);
}

void SetLogDX12(void (*log)(const char*, ...)) {
  g_log = log;
}

void LogDX12(const char* format, ...) {
  if (!g_log) {
    return;
  }
  char text[1024];
  va_list arguments;
  va_start(arguments, format);
  std::vsnprintf(text, sizeof(text), format, arguments);
  va_end(arguments);
  g_log("%s", text);
}

void RunFrameCallbacksDX12(DeviceDX12& device) {
  if (g_frameCallbacks.empty()) {
    return;
  }
  device.SetRenderTarget(nullptr);
  GpuResource* const textures[2] = {device.state.textures[0], device.state.textures[1]};
  for (std::size_t i = 0; i < g_frameCallbacks.size(); ++i) {
    ScopedDeviceStateDX12 restore(device.state);
    g_frameCallbacks[i].first(device, device.state, g_frameCallbacks[i].second);
    device.state.textures[0] = textures[0];
    device.state.textures[1] = textures[1];
  }
}

bool HasFrameCallbacksDX12() {
  return !g_frameCallbacks.empty();
}

// A layer may aggregate many optional effects. Query its published slot before
// opening a callback list. Other subscribers are always given their own draw.
extern "C" __declspec(dllexport) void RendererDX12_SetLayerDemand(RendererDX12WorldCallback world,
    RendererDX12StageCallback stage, bool (*wanted)(unsigned, unsigned)) {
  g_filteredWorld = world;
  g_filteredStage = stage;
  g_passWanted = wanted;
}

// A layer's draw callback may say per frame whether it has anything to draw: a frame where it has nothing keeps the
// renderer's fast paths. Other draw callbacks always count.
extern "C" __declspec(dllexport) void RendererDX12_SetDrawDemand(RendererDX12DrawCallback callback, bool (*wanted)(unsigned)) {
  g_demandDraw = callback;
  g_drawWanted = wanted;
}

bool DrawsInDX12(unsigned sequence) {
  for (const auto& entry : g_drawCallbacks)
    if (entry.first != g_demandDraw || !g_drawWanted || g_drawWanted(sequence)) return true;
  return false;
}

bool PassNeededDX12(unsigned sequence, unsigned stage) {
  if (!g_passWanted) return true;
  if (stage == 2) {
    if (g_worldCallbacks.size() != 1 || g_worldCallbacks.front().first != g_filteredWorld) return true;
  } else if (g_stageCallbacks.size() != 1 || g_stageCallbacks.front().first != g_filteredStage) return true;
  return g_passWanted(sequence, stage);
}

bool HasWorldCallbacksDX12() {
  return !g_worldCallbacks.empty();
}

void RunWorldCallbacksDX12(const RendererDX12WorldContext& context) {
  for (std::size_t i = 0; i < g_worldCallbacks.size(); ++i) {
    g_worldCallbacks[i].first(context, g_worldCallbacks[i].second);
  }
}

bool HasStageCallbacksDX12() {
  return !g_stageCallbacks.empty();
}

void RunStageCallbacksDX12(const RendererDX12WorldContext& context, unsigned stage) {
  for (std::size_t i = 0; i < g_stageCallbacks.size(); ++i) {
    g_stageCallbacks[i].first(context, stage, g_stageCallbacks[i].second);
  }
}

bool HasDrawCallbacksDX12() {
  return !g_drawCallbacks.empty();
}

bool RunDrawCallbacksDX12(const RendererDX12WorldContext& context, const RendererDX12Draw& draw) {
  for (std::size_t i = 0; i < g_drawCallbacks.size(); ++i) {
    if (g_drawCallbacks[i].first(context, draw, g_drawCallbacks[i].second)) {
      return true;
    }
  }
  return false;
}
