// RenderLayer internals: the callbacks dependents registered (RenderLayerApi.cpp), run by each renderer's side.
#ifndef RAGEXE_PLUGIN_RENDERLAYER_LAYER_H
#define RAGEXE_PLUGIN_RENDERLAYER_LAYER_H

#include "RenderLayerApi.h"

struct RoHostApi;

namespace renderlayer {
  constexpr const char* kName = "RenderLayer";

  // False while no plugin asked for the world stage: the renderer's side then does nothing at all.
  bool HasWorldCallbacks();
  void RunWorldCallbacks(const RenderLayerFrame& frame);
  void RunReleaseCallbacks(reshade::api::device* device);

  // LayerDX9.cpp: hooks the game's Direct3D 9 renderer.
  bool InstallLayerDX9(const RoHostApi* host);
  // LayerDX12.cpp: registers with RendererDX12's world stage. False when RendererDX12 is not loaded.
  bool RegisterLayerDX12(const RoHostApi* host);
}

#endif
