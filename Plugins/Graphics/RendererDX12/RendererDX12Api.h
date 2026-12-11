// RendererDX12's public API for dependent plugins ("dependencies": {"RendererDX12": "^1.0.0"}). scripts/build.py
// compiles RendererDX12 with RENDERERDX12_EXPORTS and gives dependents its directory and import library, so they
// include this header and call these functions plus the DeviceDX12.h members marked RENDERERDX12_API
// (DeviceDX12::Draw, DeviceDX12::SetRenderTarget, DeviceStateDX12, ScopedDeviceStateDX12) directly.
#ifndef RAGEXE_PLUGIN_RENDERERDX12_RENDERERDX12API_H
#define RAGEXE_PLUGIN_RENDERERDX12_RENDERERDX12API_H

#ifdef RENDERERDX12_EXPORTS
#define RENDERERDX12_API __declspec(dllexport)
#else
#define RENDERERDX12_API __declspec(dllimport)
#endif

class DeviceDX12;
struct DeviceStateDX12;

// Runs once per frame after the scene and the HUD are drawn and before Present, with the scene bound as the render
// target. Draw through device.Draw with `state` (device.state); state and textures are restored after each callback.
using RendererDX12FrameCallback = void (*)(DeviceDX12& device, DeviceStateDX12& state, void* user);

// The device of the running Direct3D 12 render system, or nullptr while the game is not rendering on it.
RENDERERDX12_API DeviceDX12* RendererDX12_Device();
// Callbacks run in registration order; a null callback or a (callback, user) pair already added returns false.
RENDERERDX12_API bool RendererDX12_AddFrameCallback(RendererDX12FrameCallback callback, void* user);
RENDERERDX12_API void RendererDX12_RemoveFrameCallback(RendererDX12FrameCallback callback, void* user);
// Resizes the running Direct3D 12 render system (`renderSystem`, the game's RenderSystemHolder::system, backend 3) to
// the window's new client size width x height, in full screen or not. Call it after the window has its new size;
// the game's renderer must then be given the size with CRenderer::SetSize. E_INVALIDARG when it is not a DX12 system.
class CRenderSystemBase;
RENDERERDX12_API long RendererDX12_Resize(CRenderSystemBase* renderSystem, unsigned width, unsigned height, bool fullscreen);

// World-stage callbacks (RendererDX12World.h): run before the interface is drawn, in registration order. C exports,
// so a plugin that does not depend on RendererDX12 finds them with GetProcAddress.
#include "RendererDX12World.h"
extern "C" RENDERERDX12_API bool RendererDX12_AddWorldCallback(RendererDX12WorldCallback callback, void* user);
extern "C" RENDERERDX12_API void RendererDX12_RemoveWorldCallback(RendererDX12WorldCallback callback, void* user);
extern "C" RENDERERDX12_API bool RendererDX12_AddDrawCallback(RendererDX12DrawCallback callback, void* user);
extern "C" RENDERERDX12_API void RendererDX12_RemoveDrawCallback(RendererDX12DrawCallback callback, void* user);
extern "C" RENDERERDX12_API bool RendererDX12_AddStageCallback(RendererDX12StageCallback callback, void* user);
extern "C" RENDERERDX12_API void RendererDX12_RemoveStageCallback(RendererDX12StageCallback callback, void* user);
extern "C" RENDERERDX12_API bool RendererDX12_TextureSrv(const void* texture, D3D12_CPU_DESCRIPTOR_HANDLE* srv);

#ifdef RENDERERDX12_EXPORTS
// RendererDX12 internals: RenderSystemDX12 publishes its device, DeviceDX12::Present runs the frame callbacks,
// CRendererDX12::DrawQueues the world and stage callbacks (DeviceDX12::RunWorldCallbacks, RunStageCallbacks),
// CRendererDX12::DrawPrimitive the draw callbacks (DeviceDX12::RunDrawCallbacks).
void SetActiveDeviceDX12(DeviceDX12* device);
// Present without waiting for the display (sync interval 0, with tearing where DXGI allows it): set before a device
// is created, when the VSync plugin is loaded with vertical sync off.
void SetUncappedDX12(bool uncapped);
bool UncappedDX12();
// Logs through the plugin host (RoPluginHost.log), once SetLogDX12 has its Log (RoPlugin_Init).
void SetLogDX12(void (*log)(const char*, ...));
void LogDX12(const char* format, ...);
void RunFrameCallbacksDX12(DeviceDX12& device);
bool HasWorldCallbacksDX12();
void RunWorldCallbacksDX12(const RendererDX12WorldContext& context);
bool HasStageCallbacksDX12();
void RunStageCallbacksDX12(const RendererDX12WorldContext& context, unsigned stage);
bool HasDrawCallbacksDX12();
bool RunDrawCallbacksDX12(const RendererDX12WorldContext& context, const RendererDX12Draw& draw);
#endif

// DeviceDX12.h includes this header first for the macro; included here, it completes the API.
#include "DeviceDX12.h"

#endif
