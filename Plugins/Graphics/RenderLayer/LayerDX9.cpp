// Direct3D 9: the layer on the game's own device, with no translation. reshade::d3d9::device_impl wraps the
// IDirect3DDevice9 the game created; it is the layer's device and its command list at once (Direct3D 9 draws
// immediately). CRendererDX9::DrawDepthQueue (hooked) is where the world is finished and the interface has not been
// drawn yet (queue_01E0 is the first no-depth queue): the world callbacks run there, between a state_block capture
// and apply so the game finds its device state as it left it. DeviceOwnerDX9::Close (hooked) runs the release
// callbacks and drops the wrapper before the device goes. Nothing is created while no callback is registered.
#include <d3d9.h>

#include "Layer.h"

#include "RoPlugin.h"

#include "Render/DX9/DeviceOwnerDX9.h"
#include "Render/DX9/RendererDX9.h"

#include <d3d9/d3d9_impl_device.hpp>
#include <d3d9/d3d9_impl_state_block.hpp>
#include <d3d9/d3d9_impl_type_convert.hpp>

#include <memory>

namespace renderlayer {
  namespace {
    const RoHostApi* g_host;
    void (CRendererDX9::*g_drawDepthQueue)(bool, std::vector<DepthPrimitive>&);
    HRESULT (DeviceOwnerDX9::*g_close)();

    // device_impl's on_init (its internal copy state) is protected and normally called by ReShade's own device proxy.
    struct Device : reshade::d3d9::device_impl {
      explicit Device(IDirect3DDevice9* device) : device_impl(device) {
        this->on_init();
      }
      ~Device() {
        this->on_reset();
      }
    };

    std::unique_ptr<Device> g_device;
    std::unique_ptr<reshade::d3d9::state_block> g_state;

    void Release() {
      if (g_device) {
        RunReleaseCallbacks(g_device.get());
      }
      g_state.reset();
      g_device.reset();
    }

    void WorldStage(IDirect3DDevice9* native) {
      if (!HasWorldCallbacks()) {
        return;
      }
      if (!g_device) {
        g_device = std::make_unique<Device>(native);
        g_state = std::make_unique<reshade::d3d9::state_block>(native);
        g_host->Log("%s: Direct3D 9 layer on the game's device", kName);
      }
      IDirect3DSurface9* target = nullptr;
      D3DSURFACE_DESC description;
      if (FAILED(native->GetRenderTarget(0, &target)) || FAILED(target->GetDesc(&description))) {
        if (target) target->Release();
        return;
      }
      g_state->capture();
      // A render target view of a Direct3D 9 surface is the surface itself.
      const RenderLayerFrame frame = {g_device.get(), g_device.get(), {reinterpret_cast<uintptr_t>(target)},
                                      reshade::d3d9::convert_format(description.Format), description.Width,
                                      description.Height};
      RunWorldCallbacks(frame);
      g_state->apply_and_release();
      target->Release();
    }

    struct RendererHook : CRendererDX9 {
      void DrawDepthQueueDetour(bool sort, std::vector<DepthPrimitive>& queue) {
        if (&queue == &this->queue_01E0) {
          WorldStage(this->nativeDevice);
        }
        (this->*g_drawDepthQueue)(sort, queue);
      }
    };

    struct DeviceOwnerHook : DeviceOwnerDX9 {
      HRESULT CloseDetour() {
        Release();
        return (this->*g_close)();
      }
    };
  }

  bool InstallLayerDX9(const RoHostApi* host) {
    g_host = host;
    return ro::Hook(host, &CRendererDX9::DrawDepthQueue, &RendererHook::DrawDepthQueueDetour, g_drawDepthQueue, kName) &&
           ro::Hook(host, &DeviceOwnerDX9::Close, &DeviceOwnerHook::CloseDetour, g_close, kName);
  }
}
