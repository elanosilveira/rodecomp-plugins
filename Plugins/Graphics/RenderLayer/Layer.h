// RenderLayer internals: what each renderer's side gives the API (RenderLayerApi.cpp, Program.cpp), and the
// callbacks it runs.
#ifndef RAGEXE_PLUGIN_RENDERLAYER_LAYER_H
#define RAGEXE_PLUGIN_RENDERLAYER_LAYER_H

#include "RenderLayerApi.h"

struct RoHostApi;

// One renderer's side of the API functions that need more than reshade::api.
struct RenderLayerBackend {
  // Around each callback: false skips it (nothing to draw on). end puts the renderer's own state back.
  bool (*beginCallback)(const RenderLayerFrame& frame);
  void (*endCallback)(const RenderLayerFrame& frame);
  bool (*copyTarget)(const RenderLayerFrame& frame, reshade::api::resource destination);
  reshade::api::resource_view (*readDepth)(const RenderLayerFrame& frame);
  // Uploads the vertices (alive until the GPU has drawn them) and draws them with the bound pass.
  bool (*draw)(const RenderLayerFrame& frame, const void* vertices, unsigned count, unsigned stride);
};

namespace renderlayer {
  constexpr const char* kName = "RenderLayer";

  // False while no plugin asked for that stage: the renderer's side then does nothing at all.
  bool HasWorldCallbacks();
  bool HasDrawCallbacks();
  // Some draw callback's filter accepts `command`.
  bool WantsDraw(const void* command);
  void RunWorldCallbacks(const RenderLayerFrame& frame);
  // `draw.continued` as the renderer sees it; RenderLayer narrows it to the same callback drawing again.
  bool RunDrawCallbacks(const RenderLayerDraw& draw);
  // Runs the release callbacks for `device`.
  void ReleaseDevice(reshade::api::device* device);

  // A Direct3D 9 alpha test (D3DRS_ALPHATESTENABLE, ALPHAFUNC, ALPHAREF) as RenderLayerDraw's alphaMin/alphaMax.
  void AlphaRange(unsigned test, unsigned function, unsigned reference, float& low, float& high);
  // The copy every backend shares: barriers and a copy through reshade::api.
  bool CopyTargetCommon(const RenderLayerFrame& frame, reshade::api::resource destination);

  // LayerDX9.cpp: hooks the game's Direct3D 9 renderer.
  bool InstallLayerDX9(const RoHostApi* host);
  // LayerDX12.cpp: registers with RendererDX12's world stage and draws. False when RendererDX12 is not loaded.
  bool RegisterLayerDX12(const RoHostApi* host);
}

#endif
