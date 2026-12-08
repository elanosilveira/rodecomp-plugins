// Direct3D 12: the layer on RendererDX12's device and frame command list, through its world stage and draw callbacks
// (RendererDX12World.h: the world is finished and the interface not drawn yet, the moment LayerDX9 uses; and each
// command the game draws onto the scene, in its order). reshade::d3d12::device_impl wraps RendererDX12's ID3D12Device
// and command_list_impl the list it records the frame on, so a callback's draws go into that list in order: no second
// list, no extra submission. RendererDX12 binds its own state again after a callback that drew; `scene` arrives as a
// render target and stays one.
// Vertices are written to upload buffers per frame slot: RendererDX12 waits for a slot's previous frame before it
// records into it again, so a slot's buffers are reused (and grown ones released) only then.
// RendererDX12's callbacks are found by name in RendererDX12.dll (C exports), so this plugin does not depend on it.
// The wrapper lives as long as RendererDX12 hands out the same device; a different one runs the release callbacks.
// This file sees ReShade's own, newer Direct3D 12 headers (its DirectX-Headers submodule, which its D3D12 layer
// needs: the toolchain's Windows SDK is older); they come first on the include path.
#include <d3d12.h>

#include "Layer.h"

#include "RoPlugin.h"

#include "../RendererDX12/RendererDX12World.h"

#include "Render/Renderer.h"

#include <d3d12/d3d12_impl_command_list.hpp>
#include <d3d12/d3d12_impl_device.hpp>
#include <d3d12/d3d12_impl_type_convert.hpp>

#include <memory>
#include <vector>

namespace renderlayer {
  namespace {
    using namespace reshade::api;

    const RoHostApi* g_host;
    std::unique_ptr<reshade::d3d12::device_impl> g_device;
    ID3D12Device* g_deviceNative;

    // The wrapper remembers the root signatures and heaps it bound last; RendererDX12 binds its own in between.
    struct List : reshade::d3d12::command_list_impl {
      using command_list_impl::command_list_impl;
      void Forget() {
        _current_root_signature[0] = _current_root_signature[1] = nullptr;
        _current_descriptor_heaps[0] = _current_descriptor_heaps[1] = nullptr;
      }
    };
    std::unique_ptr<List> g_list;
    ID3D12GraphicsCommandList* g_listNative;

    struct Upload {
      resource buffer = {};
      uint8_t* cpu = nullptr;
      uint64_t size = 0;
    };
    struct Slot {
      std::vector<Upload> buffers;  // the last one is written; the others are retired when the slot comes round again
      uint64_t used = 0;
      unsigned frame = ~0u;
    };
    std::vector<Slot> g_slots;
    const RendererDX12WorldContext* g_context;

    void Destroy(Upload& upload) {
      g_device->unmap_buffer_region(upload.buffer);
      g_device->destroy_resource(upload.buffer);
    }

    void ReleaseAll() {
      if (!g_device) return;
      ReleaseDevice(g_device.get());
      for (Slot& slot : g_slots)
        for (Upload& upload : slot.buffers) Destroy(upload);
      g_slots.clear();
      g_list.reset();
      g_listNative = nullptr;
      g_device.reset();
      g_deviceNative = nullptr;
    }

    bool Attach(const RendererDX12WorldContext& context) {
      if (g_deviceNative != context.device) {
        ReleaseAll();
        g_device = std::make_unique<reshade::d3d12::device_impl>(context.device);
        g_deviceNative = context.device;
        g_host->Log("%s: Direct3D 12 layer on RendererDX12's device", kName);
      }
      if (g_listNative != context.list) {
        g_list = std::make_unique<List>(g_device.get(), context.list);
        g_listNative = context.list;
      }
      if (g_slots.size() != context.frameCount) {
        for (Slot& slot : g_slots)
          for (Upload& upload : slot.buffers) Destroy(upload);
        g_slots.assign(context.frameCount, Slot());
      }
      Slot& slot = g_slots[context.frameIndex];
      // A new frame in this slot: the GPU has finished its previous one.
      if (g_renderer && slot.frame != g_renderer->frame) {
        slot.frame = g_renderer->frame;
        slot.used = 0;
        while (slot.buffers.size() > 1) {
          Destroy(slot.buffers.front());
          slot.buffers.erase(slot.buffers.begin());
        }
      }
      g_context = &context;
      return true;
    }

    bool g_keepBindings;  // the draw callback about to run finds its own bindings still in place

    bool Begin(const RenderLayerFrame&) {
      if (!g_keepBindings) g_list->Forget();
      return true;
    }
    void End(const RenderLayerFrame&) {
    }

    resource_view ReadDepth(const RenderLayerFrame&) {
      const RendererDX12WorldContext& context = *g_context;
      constexpr D3D12_RESOURCE_STATES readable = D3D12_RESOURCE_STATE_DEPTH_READ | D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;
      if (*context.depthState != readable) {
        D3D12_RESOURCE_BARRIER barrier = {};
        barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        barrier.Transition.pResource = context.depth;
        barrier.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
        barrier.Transition.StateBefore = *context.depthState;
        barrier.Transition.StateAfter = readable;
        context.list->ResourceBarrier(1, &barrier);
        *context.depthState = readable;
      }
      // A shader resource view on Direct3D 12 is its CPU descriptor handle.
      return {static_cast<uint64_t>(context.depthSrv.ptr)};
    }

    bool Draw(const RenderLayerFrame& frame, const void* vertices, unsigned count, unsigned stride) {
      Slot& slot = g_slots[g_context->frameIndex];
      const uint64_t bytes = uint64_t(count) * stride;
      const uint64_t offset = (slot.used + 15) & ~uint64_t(15);
      if (slot.buffers.empty() || offset + bytes > slot.buffers.back().size) {
        Upload upload;
        upload.size = std::max<uint64_t>(slot.buffers.empty() ? 256 * 1024 : slot.buffers.back().size * 2, bytes);
        void* cpu = nullptr;
        if (!g_device->create_resource(resource_desc(upload.size, memory_heap::upload, resource_usage::vertex_buffer), nullptr,
                                       resource_usage::cpu_access, &upload.buffer))
          return false;
        if (!g_device->map_buffer_region(upload.buffer, 0, UINT64_MAX, map_access::write_only, &cpu)) {
          g_device->destroy_resource(upload.buffer);
          return false;
        }
        upload.cpu = static_cast<uint8_t*>(cpu);
        slot.buffers.push_back(upload);
        slot.used = 0;
        return Draw(frame, vertices, count, stride);
      }
      Upload& upload = slot.buffers.back();
      std::memcpy(upload.cpu + offset, vertices, static_cast<size_t>(bytes));
      slot.used = offset + bytes;
      frame.list->bind_vertex_buffers(0, 1, &upload.buffer, &offset, &stride);
      frame.list->draw(count, 1, 0, 0);
      return true;
    }

    const RenderLayerBackend kBackend = {Begin, End, CopyTargetCommon, ReadDepth, Draw};

    RenderLayerFrame Frame(const RendererDX12WorldContext& context) {
      // A render target view on Direct3D 12 is its CPU descriptor handle.
      return {g_device.get(), g_list.get(), {static_cast<uint64_t>(context.sceneRtv.ptr)},
              {reinterpret_cast<uintptr_t>(context.scene)}, reshade::d3d12::convert_format(context.format), context.width,
              context.height, &kBackend, &context};
    }

    void WorldStage(const RendererDX12WorldContext& context, void*) {
      if (!HasWorldCallbacks() || !Attach(context)) return;
      RunWorldCallbacks(Frame(context));
    }

    bool DrawStage(const RendererDX12WorldContext& context, const RendererDX12Draw& draw, void*) {
      if (!HasDrawCallbacks() || !WantsDraw(draw.command) || !Attach(context)) return false;
      const RenderLayerFrame frame = Frame(context);
      RenderLayerDraw args = {&frame, draw.command, {static_cast<uint64_t>(draw.textureSrv.ptr)}, draw.continued, draw.continued, 0.0f, 255.0f};
      AlphaRange(draw.alphaTest, draw.alphaFunction, draw.alphaReference, args.alphaMin, args.alphaMax);
      g_keepBindings = draw.continued;
      const bool drawn = RunDrawCallbacks(args);
      g_keepBindings = false;
      return drawn;
    }
  }

  bool RegisterLayerDX12(const RoHostApi* host) {
    g_host = host;
    const HMODULE module = GetModuleHandleA("RendererDX12.dll");
    if (!module) return false;
    using AddWorld = bool (*)(RendererDX12WorldCallback, void*);
    using AddDraw = bool (*)(RendererDX12DrawCallback, void*);
    const auto addWorld = reinterpret_cast<AddWorld>(GetProcAddress(module, "RendererDX12_AddWorldCallback"));
    const auto addDraw = reinterpret_cast<AddDraw>(GetProcAddress(module, "RendererDX12_AddDrawCallback"));
    return addWorld && addDraw && addWorld(&WorldStage, nullptr) && addDraw(&DrawStage, nullptr);
  }
}
