// Direct3D 9: the layer on the game's own device, with no translation. reshade::d3d9::device_impl wraps the
// IDirect3DDevice9 the game created; it is the layer's device and its command list at once (Direct3D 9 draws
// immediately). Nothing is created while no callback is registered.
// - World callbacks: CRendererDX9::DrawDepthQueue (hooked) for noDepthAdditiveQueue, the first no-depth queue, is where the world
//   is finished and the interface has not been drawn yet. They run between a state_block capture and apply.
// - Draw callbacks: CRendererDX9::DrawPrimitive (hooked) is what the renderer's queues draw every command with. A
//   callback runs with the game's state. The device is put back to what the game's state cache (DeviceStateDX9) says,
//   plus the render target, depth buffer and viewport read before the first callback draw, only once the game draws
//   something itself (Flush): DrawPrimitive for a command no callback drew, DrawLightmappedPrimitive,
//   DrawAuxiliaryPrimitive, DrawDepthQueue, the end of DrawAlphaQueues (other plugins draw right after it), a world
//   callback or the device's close. The game sets its states through that cache, which keeps what it wants: restoring
//   from it then is exact. A run of callback draws (the quads of a stretch of water) pays for one restore instead of
//   one per quad, and a callback finds its pass still bound (`bound`) when the cache shows the game changed nothing in
//   between: the game only reaches the device through the cache, which calls the device only for a changed value.
// - Stage callbacks: CRendererDX9::DrawAuxiliaryQueue (hooked; DrawQueues calls it once the opaque models and the ground
//   are drawn, before anything translucent) runs the opaque stage after it; DrawAlphaQueues (hooked) the alpha stage.
//   Both between a state_block capture and apply, as the world callbacks.
// - Readable depth: CRendererDX9::DrawQueues (hooked), on a frame some plugin asked for it (RenderLayer_RequestDepth),
//   binds a depth texture (INTZ, the size of the render target) as the depth buffer, cleared, and gives the device's own
//   back after the queues. The world, its effects and the post-processing run inside it all read it; its stencil is 0
//   at the start and only effects use it. A card without INTZ keeps the game's buffer: nothing is readable.
// - DeviceOwnerDX9::Close (hooked) runs the release callbacks and drops the wrapper before the device goes.
// The world's depth is readable when the depth buffer in use is a texture's surface: that texture is the depth.
// Effects' targets, vertex buffers and clears are reshade::api's, except a clear (Direct3D 9's ColorFill does not fill
// float targets everywhere: the device's Clear does, with the depth buffer at once).
#include <d3d9.h>

#include "Layer.h"

#include "RoPlugin.h"

#include "Render/DX9/DeviceOwnerDX9.h"
#include "Render/DX9/RendererDX9.h"
#include "Render/DX9/TextureDX9.h"
#include "Render/Primitives/LightmappedPrimitive.h"
#include "Render/Primitives/RenderPrimitive.h"

#include <d3d9/d3d9_impl_device.hpp>
#include <d3d9/d3d9_impl_state_block.hpp>
#include <d3d9/d3d9_impl_type_convert.hpp>

#include <cstring>
#include <memory>

namespace renderlayer {
  namespace {
    const RoHostApi* g_host;
    void (CRendererDX9::*g_drawDepthQueue)(bool, std::vector<DepthPrimitive>&);
    void (CRendererDX9::*g_drawPrimitive)(RenderCommand*);
    void (CRendererDX9::*g_drawLightmapped)(LightmappedPrimitive*);
    void (CRendererDX9::*g_drawAuxiliary)(LightmappedCommand*);
    void (CRendererDX9::*g_drawAlphaQueues)();
    void (CRendererDX9::*g_drawQueues)();
    void (CRendererDX9::*g_drawAuxiliaryQueue)();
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

    // A callback's state is on the device, not the game's (Flush puts the game's back).
    bool g_dirty;
    IDirect3DSurface9* g_savedTarget;
    IDirect3DSurface9* g_savedDepth;
    D3DVIEWPORT9 g_savedViewport;
    // The game's state cache as the last callback draw left it: equal now means the game changed nothing since.
    DeviceStateDX9 g_snapshot;

    bool CacheUnchanged(const DeviceStateDX9& cache) {
      return cache.fvf == g_snapshot.fvf && std::memcmp(cache.render, g_snapshot.render, sizeof(cache.render)) == 0 &&
             std::memcmp(cache.textureStage, g_snapshot.textureStage, sizeof(cache.textureStage)) == 0 &&
             std::memcmp(cache.sampler, g_snapshot.sampler, sizeof(cache.sampler)) == 0 &&
             std::memcmp(cache.textures, g_snapshot.textures, sizeof(cache.textures)) == 0;
    }

    void Flush() {
      if (!g_dirty) return;
      g_dirty = false;
      IDirect3DDevice9* native = g_device->Native();
      const DeviceStateDX9& cache = g_renderer->device->state;
      native->SetVertexShader(nullptr);
      native->SetPixelShader(nullptr);
      native->SetFVF(cache.fvf);
      native->SetRenderTarget(0, g_savedTarget);
      native->SetDepthStencilSurface(g_savedDepth);
      native->SetViewport(&g_savedViewport);
      if (g_savedTarget) g_savedTarget->Release();
      if (g_savedDepth) g_savedDepth->Release();
      g_savedTarget = g_savedDepth = nullptr;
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

    // The readable depth buffer (RenderLayer_RequestDepth).
    constexpr D3DFORMAT kIntz = static_cast<D3DFORMAT>(MAKEFOURCC('I', 'N', 'T', 'Z'));
    struct SceneDepth {
      IDirect3DTexture9* texture = nullptr;
      IDirect3DSurface9* surface = nullptr;
      IDirect3DSurface9* own = nullptr;  // the device's depth buffer while `surface` replaces it
      UINT width = 0, height = 0;
      bool refused = false;              // the device has no INTZ: logged once
    } g_depth;

    void DropSceneDepth() {
      if (g_depth.surface) g_depth.surface->Release();
      if (g_depth.texture) g_depth.texture->Release();
      g_depth.surface = nullptr;
      g_depth.texture = nullptr;
      g_depth.width = g_depth.height = 0;
    }

    // Binds the depth texture as the device's depth buffer, cleared; false when it cannot (the game's stays).
    bool BeginSceneDepth(IDirect3DDevice9* native) {
      if (g_depth.refused || g_depth.own) return false;
      IDirect3DSurface9* target = nullptr;
      D3DSURFACE_DESC desc;
      if (FAILED(native->GetRenderTarget(0, &target))) return false;
      const bool sized = SUCCEEDED(target->GetDesc(&desc));
      target->Release();
      if (!sized) return false;
      if (g_depth.width != desc.Width || g_depth.height != desc.Height) {
        DropSceneDepth();
        if (FAILED(native->CreateTexture(desc.Width, desc.Height, 1, D3DUSAGE_DEPTHSTENCIL, kIntz, D3DPOOL_DEFAULT, &g_depth.texture, nullptr)) ||
            FAILED(g_depth.texture->GetSurfaceLevel(0, &g_depth.surface))) {
          DropSceneDepth();
          g_depth.refused = true;
          g_host->Log("%s: the graphics card has no readable depth buffer (INTZ): effects that read depth are unavailable", kName);
          return false;
        }
        g_depth.width = desc.Width;
        g_depth.height = desc.Height;
      }
      if (FAILED(native->GetDepthStencilSurface(&g_depth.own))) return false;
      if (FAILED(native->SetDepthStencilSurface(g_depth.surface))) {
        g_depth.own->Release();
        g_depth.own = nullptr;
        return false;
      }
      native->Clear(0, nullptr, D3DCLEAR_ZBUFFER | D3DCLEAR_STENCIL, 0, 1.0f, 0);
      return true;
    }

    void EndSceneDepth(IDirect3DDevice9* native) {
      if (!g_depth.own) return;
      native->SetDepthStencilSurface(g_depth.own);
      g_depth.own->Release();
      g_depth.own = nullptr;
    }

    void Release() {
      if (g_dirty) Flush();
      if (g_device) ReleaseDevice(g_device.get());
      g_state.reset();
      g_device.reset();
      if (g_depth.own) g_depth.own->Release();
      g_depth.own = nullptr;
      DropSceneDepth();
      g_depth.refused = false;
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
      Flush();
      g_state->capture();
      return true;
    }
    void EndWorld(const RenderLayerFrame&) {
      g_state->apply_and_release();
    }

    bool BeginDraw(const RenderLayerFrame& frame) {
      if (g_dirty) return true;  // still the game's target, depth and viewport from the run's first draw
      IDirect3DDevice9* native = Native();
      g_savedTarget = reinterpret_cast<IDirect3DSurface9*>(frame.target.handle);
      g_savedTarget->AddRef();
      native->GetDepthStencilSurface(&g_savedDepth);
      native->GetViewport(&g_savedViewport);
      return true;
    }
    void EndDraw(const RenderLayerFrame&) {
      g_dirty = true;
      g_snapshot = g_renderer->device->state;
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
      // The requested depth texture, whatever a callback has bound since (its own target's depth buffer, or none).
      if (g_depth.own) return {reinterpret_cast<uintptr_t>(g_depth.texture)};
      // During a run of callback draws the device's depth buffer may be a callback's (or none, as RenderLayer_BindPass
      // draws without one): the game's is the one saved at the run's start.
      IDirect3DSurface9* depth = g_savedDepth;
      if (depth) {
        depth->AddRef();
      } else if (FAILED(Native()->GetDepthStencilSurface(&depth)) || !depth) {
        return {0};
      }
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

    reshade::api::resource_view WorldDepth(const RenderLayerFrame&, reshade::api::format& format) {
      if (!g_depth.own) return {0};
      format = reshade::api::format::intz;
      // A depth stencil view of a Direct3D 9 surface is the surface itself.
      return {reinterpret_cast<uintptr_t>(g_depth.surface)};
    }

    void Clear(const RenderLayerFrame&, RenderLayerTarget& target, const float color[4], float depth) {
      IDirect3DDevice9* native = Native();
      native->SetRenderTarget(0, reinterpret_cast<IDirect3DSurface9*>(target.rtv.handle & ~1ull));
      native->SetDepthStencilSurface(reinterpret_cast<IDirect3DSurface9*>(target.dsv.handle));
      native->Clear(0, nullptr, D3DCLEAR_TARGET | (target.dsv != 0 ? D3DCLEAR_ZBUFFER : 0u),
                    D3DCOLOR_COLORVALUE(color[0], color[1], color[2], color[3]), depth, 0);
    }

    reshade::api::resource_view GameTexture(const RenderLayerFrame&, const void* texture) {
      CTexture* game = const_cast<CTexture*>(static_cast<const CTexture*>(texture));
      return {reinterpret_cast<uintptr_t>(static_cast<CTextureDX9*>(game)->NativeTexture())};
    }

    // Direct3D 9 draws immediately: the old buffer can go at once.
    bool Upload(const RenderLayerFrame& frame, RenderLayerBuffer& buffer, const void* data, size_t bytes) {
      if (buffer.buffer != 0) frame.device->destroy_resource(buffer.buffer);
      buffer = {};
      if (bytes == 0) return true;
      const reshade::api::subresource_data initial = {const_cast<void*>(data), 0, 0};
      if (!frame.device->create_resource(reshade::api::resource_desc(bytes, reshade::api::memory_heap::default_, reshade::api::resource_usage::vertex_buffer),
                                         &initial, reshade::api::resource_usage::vertex_buffer, &buffer.buffer))
        return false;
      buffer.size = bytes;
      return true;
    }

    // Direct3D 9 draws immediately: reshade::api's update fills a system-memory copy (RGBA bytes turned to the device's
    // BGRA) and copies it over at once.
    bool UpdateTexture(const RenderLayerFrame& frame, reshade::api::resource texture, const void* data, unsigned rowPitch, unsigned slicePitch) {
      frame.device->update_texture_region({const_cast<void*>(data), rowPitch, slicePitch}, texture, 0);
      return true;
    }

    // Direct3D 9 binds textures by setting them on the device, which costs nothing like a Direct3D 12 descriptor push;
    // Program.cpp's skip is only for Direct3D 12.
    const unsigned kNoSerial = 0;
    const RenderLayerBackend kWorld = {BeginWorld, EndWorld, CopyTarget, ReadDepth, Draw, WorldDepth, Clear, GameTexture, Upload, UpdateTexture, {0}, &kNoSerial};
    const RenderLayerBackend kDraw = {BeginDraw, EndDraw, CopyTarget, ReadDepth, Draw, WorldDepth, Clear, GameTexture, Upload, UpdateTexture, {0}, &kNoSerial};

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

    void RunStage(CRendererDX9& renderer, RenderLayerStage stage) {
      if (!HasStageCallbacks() || !Ensure(renderer.nativeDevice)) return;
      g_continued = false;
      RenderLayerFrame frame;
      IDirect3DSurface9* target;
      if (Frame(renderer.nativeDevice, kWorld, frame, target)) {
        RunStageCallbacks(frame, stage);
        target->Release();
      }
    }

    struct RendererHook : CRendererDX9 {
      void DrawQueuesDetour() {
        const bool bound = TakeDepthRequest() && BeginSceneDepth(this->nativeDevice);
        (this->*g_drawQueues)();
        Flush();
        if (bound) EndSceneDepth(this->nativeDevice);
      }

      void DrawAuxiliaryQueueDetour() {
        (this->*g_drawAuxiliaryQueue)();
        Flush();
        RunStage(*this, RenderLayerStage_Opaque);
      }

      void DrawDepthQueueDetour(bool sort, std::vector<DepthPrimitive>& queue) {
        Flush();
        if (&queue == &this->noDepthAdditiveQueue && HasWorldCallbacks() && Ensure(this->nativeDevice)) {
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
            // Still bound: the last callback draw left its state on the device and the game changed none of its own.
            const bool bound = g_dirty && g_renderer == this && CacheUnchanged(this->device->state);
            RenderLayerDraw draw = {&frame, command, {0}, g_continued, bound, 0.0f, 255.0f};
            if (command->texture) draw.texture = {reinterpret_cast<uintptr_t>(static_cast<CTextureDX9*>(command->texture)->NativeTexture())};
            const DWORD* render = this->device->state.render;
            AlphaRange(render[D3DRS_ALPHATESTENABLE], render[D3DRS_ALPHAFUNC], render[D3DRS_ALPHAREF], draw.alphaMin, draw.alphaMax);
            if (g_renderer != this) Flush();
            g_renderer = this;
            const bool drawn = RunDrawCallbacks(draw);
            target->Release();
            g_continued = drawn;
            if (drawn) return;
          }
        }
        g_continued = false;
        Flush();
        (this->*g_drawPrimitive)(command);
      }

      void DrawLightmappedDetour(LightmappedPrimitive* primitive) {
        g_continued = false;
        Flush();
        (this->*g_drawLightmapped)(primitive);
      }

      void DrawAuxiliaryDetour(LightmappedCommand* primitive) {
        g_continued = false;
        Flush();
        (this->*g_drawAuxiliary)(primitive);
      }

      // Water is in the alpha queues; what other plugins draw right after them finds the game's state.
      void DrawAlphaQueuesDetour() {
        (this->*g_drawAlphaQueues)();
        g_continued = false;
        Flush();
        RunStage(*this, RenderLayerStage_Alpha);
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
           ro::HookVirtual<&CRendererDX9::DrawLightmappedPrimitive>(host, &RendererHook::DrawLightmappedDetour, g_drawLightmapped, kName) &&
           ro::HookVirtual<&CRendererDX9::DrawAuxiliaryPrimitive>(host, &RendererHook::DrawAuxiliaryDetour, g_drawAuxiliary, kName) &&
           ro::Hook(host, &CRendererDX9::DrawAlphaQueues, &RendererHook::DrawAlphaQueuesDetour, g_drawAlphaQueues, kName) &&
           ro::Hook(host, &CRendererDX9::DrawQueues, &RendererHook::DrawQueuesDetour, g_drawQueues, kName) &&
           ro::Hook(host, &CRendererDX9::DrawAuxiliaryQueue, &RendererHook::DrawAuxiliaryQueueDetour, g_drawAuxiliaryQueue, kName) &&
           ro::Hook(host, &DeviceOwnerDX9::Close, &DeviceOwnerHook::CloseDetour, g_close, kName);
  }

  void FlushDrawsDX9() {
    Flush();
  }

  reshade::api::resource_view WorldDepthDX9() {
    return {g_depth.own ? reinterpret_cast<uintptr_t>(g_depth.texture) : 0};
  }
}
