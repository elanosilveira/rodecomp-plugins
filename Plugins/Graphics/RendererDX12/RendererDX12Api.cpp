#include "RendererDX12Api.h"

#include "RenderSystemDX12.h"

#include <algorithm>
#include <cstdarg>
#include <cstdio>
#include <utility>
#include <vector>

namespace {
  DeviceDX12* g_device;
  bool g_uncapped;
  std::vector<std::pair<RendererDX12FrameCallback, void*>> g_frameCallbacks;
  std::vector<std::pair<RendererDX12WorldCallback, void*>> g_worldCallbacks;
  std::vector<std::pair<RendererDX12DrawCallback, void*>> g_drawCallbacks;
  std::vector<std::pair<RendererDX12StageCallback, void*>> g_stageCallbacks;
}

DeviceDX12* RendererDX12_Device() {
  return g_device;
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
  return true;
}

void RendererDX12_RemoveDrawCallback(RendererDX12DrawCallback callback, void* user) {
  const auto found = std::find(g_drawCallbacks.begin(), g_drawCallbacks.end(), std::make_pair(callback, user));
  if (found != g_drawCallbacks.end()) {
    g_drawCallbacks.erase(found);
  }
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
  *srv = g_device->TextureSrv(static_cast<CTextureDX12*>(const_cast<CTexture*>(static_cast<const CTexture*>(texture))));
  return true;
}

long RendererDX12_Resize(CRenderSystemBase* renderSystem, unsigned width, unsigned height, bool fullscreen) {
  if (!renderSystem || renderSystem->Backend() != 3) {
    return E_INVALIDARG;
  }
  return static_cast<RenderSystemDX12*>(renderSystem)->Resize(width, height, fullscreen);
}

void SetActiveDeviceDX12(DeviceDX12* device) {
  g_device = device;
}

void SetUncappedDX12(bool uncapped) {
  g_uncapped = uncapped;
}

bool UncappedDX12() {
  return g_uncapped;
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
  CTextureDX12* const textures[2] = {device.state.textures[0], device.state.textures[1]};
  for (std::size_t i = 0; i < g_frameCallbacks.size(); ++i) {
    ScopedDeviceStateDX12 restore(device.state);
    g_frameCallbacks[i].first(device, device.state, g_frameCallbacks[i].second);
    device.state.textures[0] = textures[0];
    device.state.textures[1] = textures[1];
  }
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
