// Direct3D 12: the layer on RendererDX12's device and frame command list, through its world stage (the callback
// RendererDX12World.h describes: the world is finished, the interface is not drawn yet, the same moment LayerDX9
// uses). reshade::d3d12::device_impl wraps RendererDX12's ID3D12Device and command_list_impl wraps the list it is
// recording the frame on, so a callback's draws go into that list in order: no second list, no extra submission.
// RendererDX12 binds its own state again after its callback; `scene` arrives as a render target and stays one.
// RendererDX12's callback is found by name in RendererDX12.dll (C exports), so this plugin does not depend on it.
// The wrapper lives as long as RendererDX12 hands out the same device; a different one runs the release callbacks.
// This file sees ReShade's own, newer Direct3D 12 headers (its DirectX-Headers submodule, which its D3D12 layer
// needs: the toolchain's Windows SDK is older); they come first on the include path.
#include <d3d12.h>

#include "Layer.h"

#include "RoPlugin.h"

#include "../RendererDX12/RendererDX12World.h"

#include <d3d12/d3d12_impl_command_list.hpp>
#include <d3d12/d3d12_impl_device.hpp>
#include <d3d12/d3d12_impl_type_convert.hpp>

#include <memory>

namespace renderlayer {
  namespace {
    const RoHostApi* g_host;
    std::unique_ptr<reshade::d3d12::device_impl> g_device;
    ID3D12Device* g_deviceNative;
    // One wrapper for the list RendererDX12 records every frame on; made again if it ever hands out another.
    std::unique_ptr<reshade::d3d12::command_list_impl> g_list;
    ID3D12GraphicsCommandList* g_listNative;

    void WorldStage(const RendererDX12WorldContext& context, void*) {
      if (!HasWorldCallbacks()) {
        return;
      }
      if (g_deviceNative != context.device) {
        if (g_device) {
          RunReleaseCallbacks(g_device.get());
        }
        g_list.reset();
        g_listNative = nullptr;
        g_device = std::make_unique<reshade::d3d12::device_impl>(context.device);
        g_deviceNative = context.device;
        g_host->Log("%s: Direct3D 12 layer on RendererDX12's device", kName);
      }
      if (g_listNative != context.list) {
        g_list = std::make_unique<reshade::d3d12::command_list_impl>(g_device.get(), context.list);
        g_listNative = context.list;
      }
      // The wrapper remembers the root signatures it bound last; RendererDX12 has bound its own since.
      g_list->_current_root_signature[0] = nullptr;
      g_list->_current_root_signature[1] = nullptr;
      // A render target view on Direct3D 12 is its CPU descriptor handle.
      const RenderLayerFrame frame = {g_device.get(), g_list.get(), {static_cast<uint64_t>(context.sceneRtv.ptr)},
                                      reshade::d3d12::convert_format(context.format), context.width, context.height};
      RunWorldCallbacks(frame);
    }
  }

  bool RegisterLayerDX12(const RoHostApi* host) {
    g_host = host;
    const HMODULE module = GetModuleHandleA("RendererDX12.dll");
    using Add = bool (*)(RendererDX12WorldCallback, void*);
    const auto add = module ? reinterpret_cast<Add>(GetProcAddress(module, "RendererDX12_AddWorldCallback")) : nullptr;
    return add && add(&WorldStage, nullptr);
  }
}
