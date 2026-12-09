// RenderLayer internals: what each renderer's side gives the API (RenderLayerApi.cpp, Program.cpp), and the
// callbacks it runs.
#ifndef RAGEXE_PLUGIN_RENDERLAYER_LAYER_H
#define RAGEXE_PLUGIN_RENDERLAYER_LAYER_H

#include "RenderLayerApi.h"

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
  // Changes whenever the renderer may have bound its own descriptor tables since RenderLayer last pushed some (each
  // callback on Direct3D 12, as RendererDX12 draws in between): a program pushes again only after it changes.
  const unsigned* bindSerial;
};

namespace renderlayer {
  constexpr const char* kName = "RenderLayer";

  // False while no plugin asked for that stage: the renderer's side then does nothing at all.
  bool HasWorldCallbacks();
  bool HasDrawCallbacks();
  bool HasStageCallbacks();
  // Some draw callback's filter accepts `command`.
  bool WantsDraw(const void* command);
  void RunWorldCallbacks(const RenderLayerFrame& frame);
  void RunStageCallbacks(const RenderLayerFrame& frame, RenderLayerStage stage);
  // `draw.continued` as the renderer sees it; RenderLayer narrows it to the same callback drawing again.
  bool RunDrawCallbacks(const RenderLayerDraw& draw);
  // Runs the release callbacks for `device`.
  void ReleaseDevice(reshade::api::device* device);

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

  // LayerDX9.cpp: hooks the game's Direct3D 9 renderer.
  bool InstallLayerDX9(const RoHostApi* host);
  // Puts the game's Direct3D 9 state back now if draw callbacks left theirs on the device (LayerDX9 defers it to the
  // end of a run of callback draws). Anything that draws on the device outside a draw callback calls it first.
  void FlushDrawsDX9();
  // The INTZ depth texture while the world is drawn into it; 0 otherwise.
  reshade::api::resource_view WorldDepthDX9();
  // LayerDX12.cpp: registers with RendererDX12's world stage and draws. False when RendererDX12 is not loaded.
  bool RegisterLayerDX12(const RoHostApi* host);
}

#endif
