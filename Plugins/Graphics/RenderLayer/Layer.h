// RenderLayer internals: what each renderer's side gives the API (RenderLayerApi.cpp, Program.cpp), and the
// callbacks it runs.
#ifndef RAGEXE_PLUGIN_RENDERLAYER_LAYER_H
#define RAGEXE_PLUGIN_RENDERLAYER_LAYER_H

#include "RenderLayerApi.h"

#include <effect_codegen.hpp>

#include <memory>

struct RoHostApi;

// An effect's render target (RenderLayer_CreateTarget).
struct RenderLayerTarget {
  reshade::api::resource texture = {};
  reshade::api::resource_view rtv = {}, srv = {};
  reshade::api::resource depth = {};
  reshade::api::resource_view dsv = {};
  reshade::api::format format = reshade::api::format::unknown, depthFormat = reshade::api::format::unknown;
  unsigned width = 0, height = 0;
  bool readable = true;  // in the shader_resource state, else render_target
};

// A kept vertex buffer (RenderLayer_CreateBuffer).
struct RenderLayerBuffer {
  reshade::api::resource buffer = {};
  uint64_t size = 0;
};

// One renderer's side of the API functions that need more than reshade::api.
struct RenderLayerBackend {
  // Around each callback: false skips it (nothing to draw on). end puts the renderer's own state back.
  bool (*beginCallback)(const RenderLayerFrame& frame);
  void (*endCallback)(const RenderLayerFrame& frame);
  bool (*copyTarget)(const RenderLayerFrame& frame, reshade::api::resource destination);
  reshade::api::resource_view (*readDepth)(const RenderLayerFrame& frame);
  // Uploads the vertices (alive until the GPU has drawn them) and draws them with the bound pass.
  bool (*draw)(const RenderLayerFrame& frame, const void* vertices, unsigned count, unsigned stride);
  // The world's depth buffer ready to be bound as one (depth test, stencil), with its format; 0 when there is none.
  reshade::api::resource_view (*worldDepth)(const RenderLayerFrame& frame, reshade::api::format& format);
  // Clears an effect's target (in the render_target state) and its depth buffer.
  void (*clear)(const RenderLayerFrame& frame, RenderLayerTarget& target, const float color[4], float depth);
  // A game CTexture* as a shader resource, ready to be read.
  reshade::api::resource_view (*gameTexture)(const RenderLayerFrame& frame, const void* texture);
  // Replaces a kept buffer's contents; what draws recorded before use stays alive until the GPU is done with it.
  bool (*upload)(const RenderLayerFrame& frame, RenderLayerBuffer& buffer, const void* data, size_t bytes);
  // RenderLayer_UpdateTexture.
  bool (*updateTexture)(const RenderLayerFrame& frame, reshade::api::resource texture, const void* data, unsigned rowPitch, unsigned slicePitch);
  // What an unset texture slot is bound to: a view that reads 0. Direct3D 9 binds a null texture as such, so 0 works
  // there; Direct3D 12 copies descriptors, and copying from a null handle crashes the driver.
  reshade::api::resource_view nullTexture;
  void (*bindViews)(reshade::api::pipeline_layout, const reshade::api::resource_view*, unsigned);
  const bool* viewsFailed = nullptr;
  // Vulkan (null elsewhere): draws go into render passes RenderLayer opens itself. flush ends the open one before
  // anything that is not a draw (barriers, copies, clears); bindTargets replaces bind_render_targets_and_depth_stencil.
  void (*flush)(const RenderLayerFrame& frame) = nullptr;
  void (*bindTargets)(const RenderLayerFrame& frame, reshade::api::resource_view target, reshade::api::resource_view depth) = nullptr;
  // Vulkan: the uniforms are a uniform buffer (SPIR-V has no root constants), written per bind.
  void (*pushUniforms)(const RenderLayerFrame& frame, reshade::api::pipeline_layout layout, const void* data, unsigned bytes) = nullptr;
  // Vulkan: a kept buffer drawn with its stride (the stride is dynamic state there, not part of the binding): `count`
  // vertices from `first`, `instances` times.
  void (*drawBuffer)(const RenderLayerFrame& frame, reshade::api::resource buffer, unsigned stride, unsigned first, unsigned count,
                     unsigned instances) = nullptr;
  // OpenGL (null elsewhere): after each bind_pipeline, the state ReShade's bind sets that effects need otherwise
  // (Direct3D's 0..1 clip depth).
  void (*boundPipeline)(const RenderLayerFrame& frame) = nullptr;
};

namespace renderlayer {
  // Direct3D 12: the next transient draw binds its vertex buffer again (a kept buffer was bound in between).
  void ForgetVertexBinding();
  bool CreateFarTargetDX12(reshade::api::device* device, const reshade::api::resource_desc& desc,
                           reshade::api::resource_usage state, reshade::api::resource* output);
  constexpr const char* kName = "RenderLayer";

  // False while no plugin asked for that stage: the renderer's side then does nothing at all.
  bool HasWorldCallbacks();
  bool NeedsPass(unsigned published, unsigned stage);
  bool HasDrawCallbacks();
  // Whether a draw callback has work in the frame of that publication slot (RenderLayer_SetDrawDemand).
  bool DrawsIn(unsigned published);
  bool HasStageCallbacks();
  // Runs the publish callbacks on the game's thread; returns the index published.
  unsigned Publish();
  // The published index of the frame whose callbacks run now (RenderLayer_DrawingIndex).
  void SetDrawing(unsigned index);
  // RendererDX12's map from a drawn copy to the game's command (RenderLayer_OriginalCommand).
  void SetOriginalCommand(const void* (*original)(const void*));
  // Some draw callback's filter accepts `command`.
  bool WantsDraw(const void* command);
  void RunWorldCallbacks(const RenderLayerFrame& frame);
  void RunStageCallbacks(const RenderLayerFrame& frame, RenderLayerStage stage);
  // `draw.continued` as the renderer sees it; RenderLayer narrows it to the same callback drawing again.
  bool RunDrawCallbacks(const RenderLayerDraw& draw);
  // Runs the release callbacks for `device`.
  void ReleaseDevice(reshade::api::device* device);
  // GPU work was recorded since the last timestamp (RenderLayer_MarkGpu): by RenderLayer, or by the renderer before a
  // run of callbacks. TakeGpuWork answers and starts over.
  void NoteGpuWork();
  bool TakeGpuWork();

  // A Direct3D 9 alpha test (D3DRS_ALPHATESTENABLE, ALPHAFUNC, ALPHAREF) as RenderLayerDraw's alphaMin/alphaMax.
  void AlphaRange(unsigned test, unsigned function, unsigned reference, float& low, float& high);
  // The copy every backend shares: barriers and a copy through reshade::api.
  bool CopyTargetCommon(const RenderLayerFrame& frame, reshade::api::resource destination);
  // The clear every backend but Direct3D 9 shares.
  void ClearCommon(const RenderLayerFrame& frame, RenderLayerTarget& target, const float color[4], float depth);

  // Plugin.cpp: the renderer in use is one RenderLayer draws on.
  bool Active();
  // RenderLayer_RequestDepth was called since the last frame's world (LayerDX9 reads and resets it).
  bool TakeDepthRequest();

  // Program.cpp: `source` preprocessed (with RenderLayer's macros for `api`) and parsed by the code generator for
  // `api`; null with the messages in `errors`. The technique RenderLayer_CreateProgram builds from it.
  std::unique_ptr<reshadefx::codegen> Generate(reshade::api::device_api api, const char* source, std::string& errors);
  const reshadefx::technique* ChooseTechnique(const reshadefx::effect_module& module, const char* technique);

  // ShaderCache.cpp: hooks D3DCompile for RenderLayer's own calls (bytecode cache) and warms prepared programs.
  bool InstallShaderCache(const RoHostApi* host);
  // The renderer in use is now known: prepared programs are compiled for it on the worker.
  void WarmFor(reshade::api::device_api api);

  // LayerDX9.cpp: hooks the game's Direct3D 9 renderer.
  bool InstallLayerDX9(const RoHostApi* host);
  // Puts the game's Direct3D 9 state back now if draw callbacks left theirs on the device (LayerDX9 defers it to the
  // end of a run of callback draws). Anything that draws on the device outside a draw callback calls it first.
  void FlushDrawsDX9();
  // The INTZ depth texture while the world is drawn into it; 0 otherwise.
  reshade::api::resource_view WorldDepthDX9();
  // LayerDX12.cpp: registers with RendererDX12's world stage and draws. False when RendererDX12 is not loaded.
  bool RegisterLayerDX12(const RoHostApi* host);
  // LayerVulkan.cpp: subscribes to RendererCore's native world callbacks. False when RendererCore is not loaded.
  bool RegisterLayerVulkan(const RoHostApi* host);
  // The native renderer in use is RendererVulkan with a device effects can draw on.
  bool ActiveVulkan();
  // LayerOpenGL.cpp: subscribes to RendererCore's native world callbacks. False when RendererCore is not loaded.
  bool RegisterLayerOpenGL(const RoHostApi* host);
  // The native renderer in use is RendererOpenGL.
  bool ActiveOpenGL();
}

#endif
