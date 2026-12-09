// Direct3D 12: the layer on RendererDX12's device and frame command list, through its world stage, stage and draw
// callbacks (RendererDX12World.h: the world is finished and the interface not drawn yet, the moment LayerDX9 uses; the
// points inside the world's queues LayerDX9 hooks; and each command the game draws onto the scene, in its order). reshade::d3d12::device_impl wraps RendererDX12's ID3D12Device
// and command_list_impl the list it records the frame on, so a callback's draws go into that list in order: no second
// list, no extra submission. RendererDX12 binds its own state again after a callback that drew; `scene` arrives as a
// render target and stays one.
// RendererDX12's depth buffer always exists and is readable: RenderLayer_RequestDepth changes nothing here.
// Kept vertex buffers are default-heap buffers filled by a copy from a per-slot upload buffer recorded on the frame's
// list; a replaced one is destroyed once its slot comes round again.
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

#include <cstring>
#include <memory>
#include <vector>

namespace renderlayer {
  namespace {
    using namespace reshade::api;

    const RoHostApi* g_host;
    std::unique_ptr<reshade::d3d12::device_impl> g_device;
    ID3D12Device* g_deviceNative;
    // A null 2D texture view (reads 0): what an unset texture slot gets, as Direct3D 12 descriptor copies cannot take
    // a null handle the way Direct3D 9 takes a null texture.
    ID3D12DescriptorHeap* g_nullHeap;
    D3D12_CPU_DESCRIPTOR_HANDLE g_nullSrv;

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
      std::vector<resource> retired;  // released kept buffers and their uploads, destroyed when the slot comes round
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
      for (Slot& slot : g_slots) {
        for (Upload& upload : slot.buffers) Destroy(upload);
        for (const resource r : slot.retired) g_device->destroy_resource(r);
      }
      g_slots.clear();
      g_list.reset();
      g_listNative = nullptr;
      g_device.reset();
      g_deviceNative = nullptr;
      if (g_nullHeap) g_nullHeap->Release();
      g_nullHeap = nullptr;
      g_nullSrv = {};
    }

    // Moves on whenever RendererDX12 may have bound its own tables, or the list changed: a program's last push is no
    // longer bound.
    unsigned g_bindSerial = 1;

    bool Attach(const RendererDX12WorldContext& context) {
      if (g_deviceNative != context.device) {
        ReleaseAll();
        g_device = std::make_unique<reshade::d3d12::device_impl>(context.device);
        g_deviceNative = context.device;
        D3D12_DESCRIPTOR_HEAP_DESC heap = {D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 1, D3D12_DESCRIPTOR_HEAP_FLAG_NONE, 0};
        if (SUCCEEDED(context.device->CreateDescriptorHeap(&heap, IID_PPV_ARGS(&g_nullHeap)))) {
          g_nullSrv = g_nullHeap->GetCPUDescriptorHandleForHeapStart();
          D3D12_SHADER_RESOURCE_VIEW_DESC desc = {};
          desc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
          desc.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
          desc.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
          desc.Texture2D.MipLevels = 1;
          context.device->CreateShaderResourceView(nullptr, &desc, g_nullSrv);
        }
        g_host->Log("%s: Direct3D 12 layer on RendererDX12's device", kName);
      }
      if (g_listNative != context.list) {
        g_list = std::make_unique<List>(g_device.get(), context.list);
        g_listNative = context.list;
        ++g_bindSerial;
      }
      if (g_slots.size() != context.frameCount) {
        for (Slot& slot : g_slots) {
          for (Upload& upload : slot.buffers) Destroy(upload);
          for (const resource r : slot.retired) g_device->destroy_resource(r);
        }
        g_slots.assign(context.frameCount, Slot());
      }
      Slot& slot = g_slots[context.frameIndex];
      // A new frame in this slot: the GPU has finished its previous one.
      if (g_renderer && slot.frame != g_renderer->frame) {
        slot.frame = g_renderer->frame;
        slot.used = 0;
        for (const resource r : slot.retired) g_device->destroy_resource(r);
        slot.retired.clear();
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
      if (!g_keepBindings) {
        g_list->Forget();
        ++g_bindSerial;
      }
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

    resource_view WorldDepth(const RenderLayerFrame&, format& depthFormat) {
      const RendererDX12WorldContext& context = *g_context;
      if (*context.depthState != D3D12_RESOURCE_STATE_DEPTH_WRITE) {
        D3D12_RESOURCE_BARRIER barrier = {};
        barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        barrier.Transition.pResource = context.depth;
        barrier.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
        barrier.Transition.StateBefore = *context.depthState;
        barrier.Transition.StateAfter = D3D12_RESOURCE_STATE_DEPTH_WRITE;
        context.list->ResourceBarrier(1, &barrier);
        *context.depthState = D3D12_RESOURCE_STATE_DEPTH_WRITE;
      }
      depthFormat = format::d32_float_s8_uint;
      // A depth stencil view on Direct3D 12 is its CPU descriptor handle.
      return {static_cast<uint64_t>(context.depthDsv.ptr)};
    }

    using TextureSrvFn = bool (*)(const void*, D3D12_CPU_DESCRIPTOR_HANDLE*);
    TextureSrvFn g_textureSrv;

    resource_view GameTexture(const RenderLayerFrame&, const void* texture) {
      D3D12_CPU_DESCRIPTOR_HANDLE srv = {};
      return {g_textureSrv && g_textureSrv(texture, &srv) ? static_cast<uint64_t>(srv.ptr) : 0};
    }

    // A new default-heap buffer filled from an upload buffer on the frame's list; the old one and the upload buffer
    // are destroyed when this slot comes round again.
    bool Upload(const RenderLayerFrame& frame, RenderLayerBuffer& buffer, const void* data, size_t bytes) {
      Slot& slot = g_slots[g_context->frameIndex];
      if (buffer.buffer != 0) slot.retired.push_back(buffer.buffer);
      buffer = {};
      if (bytes == 0) return true;
      resource staging = {};
      void* cpu = nullptr;
      if (!g_device->create_resource(resource_desc(bytes, memory_heap::upload, resource_usage::copy_source), nullptr, resource_usage::cpu_access,
                                     &staging))
        return false;
      if (!g_device->map_buffer_region(staging, 0, UINT64_MAX, map_access::write_only, &cpu)) {
        g_device->destroy_resource(staging);
        return false;
      }
      std::memcpy(cpu, data, bytes);
      g_device->unmap_buffer_region(staging);
      slot.retired.push_back(staging);
      if (!g_device->create_resource(resource_desc(bytes, memory_heap::default_, resource_usage::vertex_buffer | resource_usage::copy_dest), nullptr,
                                     resource_usage::copy_dest, &buffer.buffer))
        return false;
      frame.list->copy_buffer_region(staging, 0, buffer.buffer, 0, bytes);
      const resource_usage from = resource_usage::copy_dest, to = resource_usage::vertex_buffer;
      frame.list->barrier(1, &buffer.buffer, &from, &to);
      buffer.size = bytes;
      return true;
    }

    // Through an upload buffer laid out as the device wants (rows on 256 bytes), copied on the frame's list; the upload
    // buffer is destroyed when this slot comes round again.
    bool UpdateTexture(const RenderLayerFrame& frame, resource texture, const void* data, unsigned rowPitch, unsigned slicePitch) {
      auto* destination = reinterpret_cast<ID3D12Resource*>(texture.handle);
      const D3D12_RESOURCE_DESC desc = destination->GetDesc();
      D3D12_PLACED_SUBRESOURCE_FOOTPRINT footprint = {};
      UINT rows = 0;
      UINT64 rowBytes = 0, total = 0;
      g_deviceNative->GetCopyableFootprints(&desc, 0, 1, 0, &footprint, &rows, &rowBytes, &total);
      resource staging = {};
      void* cpu = nullptr;
      if (!g_device->create_resource(resource_desc(total, memory_heap::upload, resource_usage::copy_source), nullptr, resource_usage::cpu_access,
                                     &staging))
        return false;
      if (!g_device->map_buffer_region(staging, 0, UINT64_MAX, map_access::write_only, &cpu)) {
        g_device->destroy_resource(staging);
        return false;
      }
      const UINT depth = desc.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE3D ? desc.DepthOrArraySize : 1u;
      const size_t copied = static_cast<size_t>(std::min<UINT64>(rowBytes, rowPitch));
      for (UINT z = 0; z < depth; ++z)
        for (UINT y = 0; y < rows; ++y)
          std::memcpy(static_cast<uint8_t*>(cpu) + footprint.Offset + (SIZE_T(z) * rows + y) * footprint.Footprint.RowPitch,
                      static_cast<const uint8_t*>(data) + SIZE_T(z) * slicePitch + SIZE_T(y) * rowPitch, copied);
      g_device->unmap_buffer_region(staging);
      g_slots[g_context->frameIndex].retired.push_back(staging);
      const resource_usage from = resource_usage::shader_resource, to = resource_usage::copy_dest;
      frame.list->barrier(1, &texture, &from, &to);
      D3D12_TEXTURE_COPY_LOCATION source = {};
      source.pResource = reinterpret_cast<ID3D12Resource*>(staging.handle);
      source.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
      source.PlacedFootprint = footprint;
      D3D12_TEXTURE_COPY_LOCATION target = {};
      target.pResource = destination;
      target.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
      g_context->list->CopyTextureRegion(&target, 0, 0, 0, &source, nullptr);
      frame.list->barrier(1, &texture, &to, &from);
      return true;
    }

    RenderLayerBackend kBackend = {Begin, End, CopyTargetCommon, ReadDepth, Draw, WorldDepth, ClearCommon, GameTexture, Upload, UpdateTexture, {0}, &g_bindSerial};

    RenderLayerFrame Frame(const RendererDX12WorldContext& context) {
      // The null view belongs to the attached device (Attach makes it).
      kBackend.nullTexture = {static_cast<uint64_t>(g_nullSrv.ptr)};
      // A render target view on Direct3D 12 is its CPU descriptor handle.
      return {g_device.get(), g_list.get(), {static_cast<uint64_t>(context.sceneRtv.ptr)},
              {reinterpret_cast<uintptr_t>(context.scene)}, reshade::d3d12::convert_format(context.format), context.width,
              context.height, &kBackend, &context};
    }

    void WorldStage(const RendererDX12WorldContext& context, void*) {
      if (!HasWorldCallbacks() || !Attach(context)) return;
      RunWorldCallbacks(Frame(context));
    }

    void Stage(const RendererDX12WorldContext& context, unsigned stage, void*) {
      if (!HasStageCallbacks() || !Attach(context)) return;
      RunStageCallbacks(Frame(context), static_cast<RenderLayerStage>(stage));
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
    using AddStage = bool (*)(RendererDX12StageCallback, void*);
    const auto addWorld = reinterpret_cast<AddWorld>(GetProcAddress(module, "RendererDX12_AddWorldCallback"));
    const auto addDraw = reinterpret_cast<AddDraw>(GetProcAddress(module, "RendererDX12_AddDrawCallback"));
    const auto addStage = reinterpret_cast<AddStage>(GetProcAddress(module, "RendererDX12_AddStageCallback"));
    g_textureSrv = reinterpret_cast<TextureSrvFn>(GetProcAddress(module, "RendererDX12_TextureSrv"));
    return addWorld && addDraw && addStage && g_textureSrv && addWorld(&WorldStage, nullptr) && addDraw(&DrawStage, nullptr) &&
           addStage(&Stage, nullptr);
  }
}
