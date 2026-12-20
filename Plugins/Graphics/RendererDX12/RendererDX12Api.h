// RendererDX12's public API for dependent plugins ("dependencies": {"RendererDX12": "^3.0.0"}). scripts/build.py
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

// Applied together at the next scene boundary, not between sprite depth and colour passes.
extern "C" RENDERERDX12_API void RendererDX12_SetMagnification(bool sprites, bool world);
enum class SpriteScaler : unsigned { Sharp, Xbrz, ScaleFX };
extern "C" RENDERERDX12_API void RendererDX12_SetSpriteScaler(SpriteScaler scaler);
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
// Resizes this plugin's DirectX 12 system to the new client area, in full screen or not.
// Call after resizing the window, then update the viewport with CRenderer::SetSize. Other systems return E_INVALIDARG.
class CRenderSystemBase;
RENDERERDX12_API long RendererDX12_Resize(CRenderSystemBase* renderSystem, unsigned width, unsigned height, bool fullscreen);

// World-stage callbacks (RendererDX12World.h): run before the interface is drawn, in registration order. C exports,
// so a plugin that does not depend on RendererDX12 finds them with GetProcAddress.
#include "RendererDX12World.h"
extern "C" RENDERERDX12_API bool RendererDX12_AddWorldCallback(RendererDX12WorldCallback callback, void* user);
extern "C" RENDERERDX12_API void RendererDX12_RemoveWorldCallback(RendererDX12WorldCallback callback, void* user);
extern "C" RENDERERDX12_API bool RendererDX12_AddDrawCallback(RendererDX12DrawCallback callback, void* user);
// (1.7.0) A draw callback with a filter: it runs only for commands the filter accepts, and a command no callback's
// filter accepts costs nothing.
extern "C" RENDERERDX12_API bool RendererDX12_AddFilteredDrawCallback(RendererDX12DrawCallback callback, RendererDX12DrawFilter filter, void* user);
extern "C" RENDERERDX12_API void RendererDX12_RemoveDrawCallback(RendererDX12DrawCallback callback, void* user);
// (4.3.0) Whether any plugin subscribed to frame publishing. Subscribers keep two copies of published state picked by
// the sequence's parity, so a renderer may hand over a third frame only while there are none.
extern "C" RENDERERDX12_API bool RendererDX12_HasPublishCallbacks();
extern "C" RENDERERDX12_API bool RendererDX12_AddStageCallback(RendererDX12StageCallback callback, void* user);
extern "C" RENDERERDX12_API void RendererDX12_RemoveStageCallback(RendererDX12StageCallback callback, void* user);
extern "C" RENDERERDX12_API bool RendererDX12_TextureSrv(const void* texture, D3D12_CPU_DESCRIPTOR_HANDLE* srv);
// (1.12.0) Frame publishing, for the RenderThread setting: world, stage, draw and frame callbacks then run on the render
// thread while the game builds the next frame, and may only read state handed over here. A publish callback runs on the
// game's thread at each PluginRenderer::Draw, after the game queued the frame and before any callback of that frame;
// `sequence` counts frames from 0 and never resets. RendererDX12_DrawingSequence, inside a world, stage or draw
// callback (or a draw filter), is the sequence of the frame being drawn. The previous frame's callbacks may still run
// while a publish callback does.
using RendererDX12PublishCallback = void (*)(unsigned sequence, void* user);
extern "C" RENDERERDX12_API bool RendererDX12_AddPublishCallback(RendererDX12PublishCallback callback, void* user);
extern "C" RENDERERDX12_API void RendererDX12_RemovePublishCallback(RendererDX12PublishCallback callback, void* user);
extern "C" RENDERERDX12_API unsigned RendererDX12_DrawingSequence();
// (1.12.0) A draw callback's or filter's RenderCommand with the RenderThread setting is a copy taken at publish: the
// game's command it was copied from; `command` itself otherwise.
extern "C" RENDERERDX12_API const void* RendererDX12_OriginalCommand(const void* command);
// (1.12.0) True while the RenderThread setting is in effect (callbacks run on the render thread).
extern "C" RENDERERDX12_API bool RendererDX12_RenderThread();
// (2.1.0) Per-frame averages over the last full second, with RENDERERDX12_STATS=1 (or RENDERERDX12_GPUTIME=1) in the
// environment; false without (nothing is counted then). Also logged every 5 seconds.
struct RendererDX12Stats {
  float frames;           // frames in the window (per second)
  float draws;            // DrawInstanced + DrawIndexedInstanced + ExecuteIndirect submissions
  float pipelines;        // SetPipelineState
  float rootBinds;        // SetDescriptorHeaps + SetGraphicsRootSignature
  float tables;           // SetGraphicsRootDescriptorTable
  float tablesReused;     // of those, a table written earlier in the frame (no descriptor copy)
  float descriptorCopies; // CopyDescriptorsSimple calls
  float constants;        // SetGraphicsRoot32BitConstants
  float vertexBinds;      // IASetVertexBuffers + IASetIndexBuffer
  float barriers;         // ResourceBarrier
  float copies;           // CopyTextureRegion + CopyResource (texture uploads, the present copy)
  float executes;         // ExecuteCommandLists calls
  float signals;          // fence signals
  float gpuMs;            // GPU time of the frame (RENDERERDX12_GPUTIME=1 only; 0 otherwise)
  float waitMs;           // the game's thread blocked on the render thread
  float sortedEntries;    // (2.1.1) depth-sorted queue entries
  float sortMs;           // (2.1.1) time sorting them
};
extern "C" RENDERERDX12_API bool RendererDX12_GetStats(RendererDX12Stats* out);
// (4.2.0) Frame pacing as the queue saw it over the last full second, always counted (no environment needed).
// Versioned: set `size` to sizeof the struct you compiled; RendererDX12 writes at most that many bytes, then sets
// `size` to the bytes it wrote and `version` to its layout (fields are only ever appended). False before the first
// full second or without a device.
enum : unsigned {
  RendererDX12TelemetryOffscreen = 1,     // RENDERERDX12_OFFSCREEN=1: frames are rendered and fenced, never presented
  RendererDX12TelemetryUncapped = 2,      // Present with sync interval 0
  RendererDX12TelemetryTearing = 4,       // ... and DXGI_PRESENT_ALLOW_TEARING
  RendererDX12TelemetryEarlySubmit = 8,   // each closed list executed at once
  RendererDX12TelemetryRenderThread = 16, // callbacks run on the render thread
};
struct RendererDX12Telemetry {
  unsigned size;            // in: the caller's sizeof; out: bytes written
  unsigned version;         // 1
  unsigned flags;           // RendererDX12Telemetry*
  float seconds;            // the window's length
  float submittedFps;       // frames handed to the queue (Present)
  float completedFps;       // of those, frames whose signalled fence the GPU reached in the window
  float presentedFps;       // successful swap chain Presents (0 offscreen)
  float displayedFps;       // reserved: scanout is not observable from accepted Presents, zero when unavailable
  float presentCpuMs;       // CPU time inside each swap chain Present
  float fenceWaitMs;        // per frame: the recording thread blocked on the GPU fence
  float signalsPerFrame;    // fence signals (queue submissions)
  float executesPerFrame;   // ExecuteCommandLists calls
  float barrierCallsPerFrame;  // ResourceBarrier calls replaying the game's lists (consecutive transitions batched)
  float transitionsPerFrame;   // transitions in those calls
  unsigned long long submittedFence;  // the last fence value signalled on the queue
  unsigned long long completedFence;  // the GPU's completed value (never past submittedFence)
  unsigned framesInFlight;  // frames submitted the GPU has not finished
};
extern "C" RENDERERDX12_API bool RendererDX12_GetTelemetry(RendererDX12Telemetry* out);
// (1.7.0) A GPU timestamp named `point` in the frame being recorded (RENDERERDX12_GPUTIME=1); nothing otherwise.
extern "C" RENDERERDX12_API void RendererDX12_MarkGpu(const char* point);
// (5.2.0) Optional diagnostic sink (DX12Diagnostics). Zero cost when unset; never disables direct swap chain rendering
// or triple buffering.
enum : unsigned {
  RendererDX12InfoFastCapable = 1,
  RendererDX12InfoFastReady = 2,
  RendererDX12InfoDirectEnabled = 4,
  RendererDX12InfoTableReuse = 8,
  RendererDX12InfoRenderThread = 16,
  RendererDX12InfoUncapped = 32,
  RendererDX12InfoEarlySubmit = 64,
  RendererDX12InfoPsoCache = 128,
  RendererDX12InfoOffscreen = 256,
};
struct RendererDX12DeviceInfo {
  unsigned size;
  unsigned version;  // 1
  unsigned flags;    // RendererDX12Info*
  unsigned width;
  unsigned height;
  unsigned swapChainFlags;
  unsigned groupLimit;
  unsigned presentationRate;
  const char* displayDevice;
};
struct ID3D12Device;
struct IDXGIFactory4;
struct IDXGISwapChain3;
struct RendererDX12DiagnosticSink {
  unsigned size;
  unsigned version;  // 1 or 2
  void (*stage)(const char* name, unsigned code, unsigned long long value, void* user);
  void (*initFailed)(const char* stage, long hr, void* user);
  void (*deviceReady)(ID3D12Device* device, IDXGIFactory4* factory, IDXGISwapChain3* swapChain,
                      const RendererDX12DeviceInfo* info, void* user);
  void (*deviceLost)(ID3D12Device* device, const char* where, long hr, void* user);
  void (*deviceClosing)(ID3D12Device* device, void* user);
  // v2 (5.3): borrowed until deviceClosing, including failed initialization.
  void (*initializing)(ID3D12Device* device, IDXGIFactory4* factory, void* user);
  bool trackResources;
  bool markers;
};
extern "C" RENDERERDX12_API bool RendererDX12_SetDiagnosticSink(const RendererDX12DiagnosticSink* sink, void* user);

#ifdef RENDERERDX12_EXPORTS
// RendererDX12 internals: RenderSystemDX12 publishes its device, DeviceDX12::Present runs the frame callbacks,
// PluginRenderer::DrawQueues the world and stage callbacks (DeviceDX12::RunWorldCallbacks, RunStageCallbacks),
// PluginRenderer::DrawPrimitive the draw callbacks (DeviceDX12::RunDrawCallbacks).
void SetActiveDeviceDX12(DeviceDX12* device);
// Logs through the plugin host (RoPluginHost.log), once SetLogDX12 has its Log (RoPlugin_Init).
void SetLogDX12(void (*log)(const char*, ...));
void LogDX12(const char* format, ...);
void DiagStageDX12(const char* name, unsigned code = 0, unsigned long long value = 0);
void DiagInitFailedDX12(const char* stage, long hr);
void DiagInitializingDX12(ID3D12Device*, IDXGIFactory4*);
extern std::atomic<unsigned> diagFlagsDX12;
enum : unsigned { DiagActive = 1, DiagResources = 2, DiagMarkers = 4 };
void DiagDeviceReadyDX12(ID3D12Device* device, IDXGIFactory4* factory, IDXGISwapChain3* swapChain,
                         const RendererDX12DeviceInfo& info);
void DiagDeviceLostDX12(ID3D12Device* device, const char* where, long hr);
void DiagDeviceClosingDX12(ID3D12Device* device);
void RunFrameCallbacksDX12(DeviceDX12& device);
void PublishFrameDX12(unsigned sequence);
// The RenderThread setting, read in RoPlugin_Init; applies to devices created after.
void SetRenderThreadDX12(bool enabled);
bool RenderThreadDX12();
bool HasFrameCallbacksDX12();
bool HasWorldCallbacksDX12();
void RunWorldCallbacksDX12(const RendererDX12WorldContext& context);
bool HasStageCallbacksDX12();
void RunStageCallbacksDX12(const RendererDX12WorldContext& context, unsigned stage);
bool HasDrawCallbacksDX12();
// Whether a draw callback has work in the frame with this publish sequence (RendererDX12_SetDrawDemand).
bool DrawsInDX12(unsigned sequence);
bool PassNeededDX12(unsigned sequence, unsigned stage);
// False when every draw callback has a filter and none wants this command: the callbacks are then not run.
bool DrawWantedDX12(const void* command);
bool RunDrawCallbacksDX12(const RendererDX12WorldContext& context, const RendererDX12Draw& draw);
#endif

// DeviceDX12.h includes this header first for the macro; included here, it completes the API.
#include "DeviceDX12.h"

#endif
