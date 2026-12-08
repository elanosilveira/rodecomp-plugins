// Direct3D 9: the layer on the game's own device, with no translation. reshade::d3d9::device_impl wraps the
// IDirect3DDevice9 the game created; it is the layer's device and its command list at once (Direct3D 9 draws
// immediately). Nothing is created while no callback is registered.
// - World callbacks: CRendererDX9::DrawDepthQueue (hooked) for queue_01E0, the first no-depth queue, is where the world
//   is finished and the interface has not been drawn yet. They run between a state_block capture and apply.
// - Draw callbacks: CRendererDX9::DrawPrimitive (hooked) is what the renderer's queues draw every command with. A
//   callback runs with the game's state; after it the device is put back to what the game's state cache
//   (DeviceStateDX9) says, plus the render target, depth buffer and viewport read before: the game sets its states
//   through that cache between two draws, so the device must agree with it (a state block per command would also cost
//   far more).
// - DeviceOwnerDX9::Close (hooked) runs the release callbacks and drops the wrapper before the device goes.
// The world's depth is readable when the depth buffer in use is a texture's surface (EnhancedGraphics binds an INTZ
// one while it needs it): that texture is the depth.
#include <d3d9.h>

#include "Layer.h"

#include "RoPlugin.h"

#include "Render/DX9/DeviceOwnerDX9.h"
#include "Render/DX9/RendererDX9.h"
#include "Render/DX9/TextureDX9.h"
#include "Render/Primitives/RenderPrimitive.h"

#include <d3d9/d3d9_impl_device.hpp>
#include <d3d9/d3d9_impl_state_block.hpp>
#include <d3d9/d3d9_impl_type_convert.hpp>

#include <memory>

namespace renderlayer {
  namespace {
    const RoHostApi* g_host;
    void (CRendererDX9::*g_drawDepthQueue)(bool, std::vector<DepthPrimitive>&);
    void (CRendererDX9::*g_drawPrimitive)(RenderCommand*);
    HRESULT (DeviceOwnerDX9::*g_close)();

    // device_impl's on_init (its internal copy state) is protected and normally called by ReShade's own device proxy.
    struct Device : reshade::d3d9::device_impl {
      explicit Device(IDirect3DDevice9* device) : device_impl(device) {
        this->on_init();
      }
      ~Device() {
        this->on_reset();
      }
      IDirect3DDevice9* Native() const {
        return this->_orig;
      }
      D3DPRIMITIVETYPE Topology() const {
        return this->_current_prim_type;
      }
    };

    std::unique_ptr<Device> g_device;
    std::unique_ptr<reshade::d3d9::state_block> g_state;
    CRendererDX9* g_renderer;  // during a draw callback
    bool g_continued;          // the last DrawPrimitive was drawn by a callback

    // What a draw callback's end puts back besides the state cache.
    IDirect3DSurface9* g_savedDepth;
    D3DVIEWPORT9 g_savedViewport;

    void Release() {
      if (g_device) ReleaseDevice(g_device.get());
      g_state.reset();
      g_device.reset();
    }

    IDirect3DDevice9* Native() {
      return g_device->Native();
    }

    bool Ensure(IDirect3DDevice9* native) {
      if (!g_device) {
        g_device = std::make_unique<Device>(native);
        g_state = std::make_unique<reshade::d3d9::state_block>(native);
        g_host->Log("%s: Direct3D 9 layer on the game's device", kName);
      }
      return true;
    }

    bool BeginWorld(const RenderLayerFrame&) {
      g_state->capture();
      return true;
    }
    void EndWorld(const RenderLayerFrame&) {
      g_state->apply_and_release();
    }

    bool BeginDraw(const RenderLayerFrame&) {
      IDirect3DDevice9* native = Native();
      native->GetDepthStencilSurface(&g_savedDepth);
      native->GetViewport(&g_savedViewport);
      return true;
    }
    void EndDraw(const RenderLayerFrame& frame) {
      IDirect3DDevice9* native = Native();
      const DeviceStateDX9& cache = g_renderer->device->state;
      native->SetVertexShader(nullptr);
      native->SetPixelShader(nullptr);
      native->SetFVF(cache.fvf);
      native->SetRenderTarget(0, reinterpret_cast<IDirect3DSurface9*>(frame.target.handle));
      native->SetDepthStencilSurface(g_savedDepth);
      if (g_savedDepth) g_savedDepth->Release();
      g_savedDepth = nullptr;
      native->SetViewport(&g_savedViewport);
      // Every render state a pipeline sets (device_impl::create_pipeline) is in the cache's range.
      for (DWORD state = D3DRS_ZENABLE; state <= D3DRS_BLENDOPALPHA; ++state)
        native->SetRenderState(static_cast<D3DRENDERSTATETYPE>(state), cache.render[state]);
      for (DWORD stage = 0; stage < 2; ++stage) {
        native->SetTexture(stage, cache.textures[stage]);
        for (DWORD state = D3DSAMP_ADDRESSU; state <= D3DSAMP_DMAPOFFSET; ++state)
          native->SetSamplerState(stage, static_cast<D3DSAMPLERSTATETYPE>(state), cache.sampler[stage][state]);
      }
      for (DWORD stage = 2; stage < 8; ++stage) native->SetTexture(stage, nullptr);
    }

    bool CopyTarget(const RenderLayerFrame& frame, reshade::api::resource destination) {
      IDirect3DDevice9* native = Native();
      IDirect3DSurface9* surface = nullptr;
      if (FAILED(reinterpret_cast<IDirect3DTexture9*>(destination.handle)->GetSurfaceLevel(0, &surface))) return false;
      // StretchRect is not allowed inside a scene.
      const bool ended = SUCCEEDED(native->EndScene());
      const HRESULT copied =
        ended ? native->StretchRect(reinterpret_cast<IDirect3DSurface9*>(frame.targetResource.handle), nullptr, surface, nullptr, D3DTEXF_NONE) : E_FAIL;
      surface->Release();
      return ended && SUCCEEDED(native->BeginScene()) && SUCCEEDED(copied);
    }

    reshade::api::resource_view ReadDepth(const RenderLayerFrame&) {
      IDirect3DSurface9* depth = nullptr;
      if (FAILED(Native()->GetDepthStencilSurface(&depth)) || !depth) return {0};
      IDirect3DTexture9* texture = nullptr;
      depth->GetContainer(IID_IDirect3DTexture9, reinterpret_cast<void**>(&texture));
      depth->Release();
      if (!texture) return {0};
      // Its owner keeps it alive while it is the depth buffer; a shader resource view of a Direct3D 9 texture is the
      // texture itself.
      texture->Release();
      return {reinterpret_cast<uintptr_t>(texture)};
    }

    bool Draw(const RenderLayerFrame&, const void* vertices, unsigned count, unsigned stride) {
      const D3DPRIMITIVETYPE type = g_device->Topology();
      return type != 0 && SUCCEEDED(Native()->DrawPrimitiveUP(type, reshade::d3d9::calc_prim_from_vertex_count(type, count), vertices, stride));
    }

    const RenderLayerBackend kWorld = {BeginWorld, EndWorld, CopyTarget, ReadDepth, Draw};
    const RenderLayerBackend kDraw = {BeginDraw, EndDraw, CopyTarget, ReadDepth, Draw};

    // The current render target as a frame; false when it cannot be read. `target` holds a reference.
    bool Frame(IDirect3DDevice9* native, const RenderLayerBackend& backend, RenderLayerFrame& frame, IDirect3DSurface9*& target) {
      D3DSURFACE_DESC description;
      if (FAILED(native->GetRenderTarget(0, &target))) return false;
      if (FAILED(target->GetDesc(&description))) {
        target->Release();
        return false;
      }
      // A render target view of a Direct3D 9 surface is the surface itself.
      const uintptr_t handle = reinterpret_cast<uintptr_t>(target);
      frame = {g_device.get(), g_device.get(), {handle}, {handle}, reshade::d3d9::convert_format(description.Format),
               description.Width, description.Height, &backend, nullptr};
      return true;
    }

    struct RendererHook : CRendererDX9 {
      void DrawDepthQueueDetour(bool sort, std::vector<DepthPrimitive>& queue) {
        if (&queue == &this->queue_01E0 && HasWorldCallbacks() && Ensure(this->nativeDevice)) {
          g_continued = false;
          RenderLayerFrame frame;
          IDirect3DSurface9* target;
          if (Frame(this->nativeDevice, kWorld, frame, target)) {
            RunWorldCallbacks(frame);
            target->Release();
          }
        }
        (this->*g_drawDepthQueue)(sort, queue);
      }

      void DrawPrimitiveDetour(RenderCommand* command) {
        if (command->vertexCount > 0 && HasDrawCallbacks() && WantsDraw(command) && Ensure(this->nativeDevice)) {
          RenderLayerFrame frame;
          IDirect3DSurface9* target;
          if (Frame(this->nativeDevice, kDraw, frame, target)) {
            RenderLayerDraw draw = {&frame, command, {0}, g_continued, false, 0.0f, 255.0f};
            if (command->texture) draw.texture = {reinterpret_cast<uintptr_t>(static_cast<CTextureDX9*>(command->texture)->NativeTexture())};
            const DWORD* render = this->device->state.render;
            AlphaRange(render[D3DRS_ALPHATESTENABLE], render[D3DRS_ALPHAFUNC], render[D3DRS_ALPHAREF], draw.alphaMin, draw.alphaMax);
            g_renderer = this;
            const bool drawn = RunDrawCallbacks(draw);
            target->Release();
            g_continued = drawn;
            if (drawn) return;
          }
        }
        g_continued = false;
        (this->*g_drawPrimitive)(command);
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
           ro::HookVirtual<&CRendererDX9::DrawPrimitive>(host, &RendererHook::DrawPrimitiveDetour, g_drawPrimitive, kName) &&
           ro::Hook(host, &DeviceOwnerDX9::Close, &DeviceOwnerHook::CloseDetour, g_close, kName);
  }
}
