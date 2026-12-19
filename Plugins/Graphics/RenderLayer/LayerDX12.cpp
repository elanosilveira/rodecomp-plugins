// Direct3D 12: the layer on RendererDX12's device and frame command list, through its world stage, stage and draw
// callbacks (RendererDX12World.h: the world is finished and the interface not drawn yet, the moment LayerDX9 uses; the
// points inside the world's queues LayerDX9 hooks; and each command the game draws onto the scene, in its order). reshade::d3d12::device_impl wraps RendererDX12's ID3D12Device
// and command_list_impl the list it records the frame on, so a callback's draws go into that list in order: no second
// list, no extra submission. RendererDX12 binds its own state again after a callback that drew; `scene` arrives as a
// render target and stays one.
// RendererDX12's depth buffer always exists and is readable: RenderLayer_RequestDepth changes nothing here.
// Kept vertex buffers are default-heap buffers filled by a copy recorded on the frame's list; a replaced one is
// destroyed once its slot comes round again.
// Vertices, kept buffers' contents and texture updates are written to upload buffers per frame slot (a ring: one
// buffer, grown by doubling): RendererDX12 waits for a slot's previous frame before it records into it again, so a
// slot's buffers are reused (and grown ones released) only then. Nothing is created per call: a texture updated every
// frame (Grass's trample, the water's wakes) costs a copy into the ring, not a buffer created and destroyed. Uploads
// above 1 MB (patterns uploaded once) get a staging buffer of their own, so they do not grow the ring for good.
// RendererDX12's callbacks are found by name in RendererDX12.dll (C exports), so this plugin does not depend on it.
// The wrapper lives as long as RendererDX12 hands out the same device; a different one runs the release callbacks.
// This file sees ReShade's own, newer Direct3D 12 headers (its DirectX-Headers submodule, which its D3D12 layer
// needs: the toolchain's Windows SDK is older); they come first on the include path.
#include <d3d12.h>
#include <wrl/client.h>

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
  // ReShade supplies zero optimized clears. The shadow target stores far depth in both colour and depth.
  bool CreateFarTargetDX12(reshade::api::device* device, const reshade::api::resource_desc& desc,
                           reshade::api::resource_usage state, reshade::api::resource* output) {
    D3D12_RESOURCE_DESC texture = {};
    D3D12_HEAP_PROPERTIES heap = {};
    D3D12_HEAP_FLAGS flags = D3D12_HEAP_FLAG_NONE;
    reshade::d3d12::convert_resource_desc(desc, texture, heap, flags);
    D3D12_CLEAR_VALUE clear = {};
    clear.Format = reshade::d3d12::convert_format(desc.texture.format);
    if (state == reshade::api::resource_usage::depth_stencil_write)
      clear.DepthStencil.Depth = 1.0f;
    else
      for (float& channel : clear.Color) channel = 1.0f;
    auto* native = reinterpret_cast<ID3D12Device*>(device->get_native());
    ID3D12Resource* resource = nullptr;
    if (FAILED(native->CreateCommittedResource(&heap, flags, &texture, reshade::d3d12::convert_usage_to_resource_states(state),
                                               &clear, IID_PPV_ARGS(&resource)))) return false;
    output->handle = reinterpret_cast<uintptr_t>(resource);
    return true;
  }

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
      resource_view views[16] = {};
      ID3D12RootSignature* viewsRoot = nullptr;
      unsigned count = 0;
      void BindViews(ID3D12GraphicsCommandList* list, pipeline_layout layout, const resource_view* source, unsigned size);
      void Forget() {
        count = 0;
        _current_root_signature[0] = _current_root_signature[1] = nullptr;
        _current_descriptor_heaps[0] = _current_descriptor_heaps[1] = nullptr;
      }
    };
    // RendererDX12 hands out a few lists per frame slot, the same ones every time: one wrapper each, kept.
    std::vector<std::pair<ID3D12GraphicsCommandList*, std::unique_ptr<List>>> g_lists;
    List* g_list;
    ID3D12GraphicsCommandList* g_listNative;

    struct Upload {
      resource buffer = {};
      uint8_t* cpu = nullptr;
      uint64_t size = 0;
    };
    struct Slot {
      std::vector<Microsoft::WRL::ComPtr<ID3D12DescriptorHeap>> heaps;
      unsigned page = 0, next = 0;
      std::vector<Upload> buffers;  // the last one is written; the others are retired when the slot comes round again
      std::vector<resource> retired;  // released kept buffers and their uploads, destroyed when the slot comes round
      uint64_t used = 0;
      unsigned frame = ~0u;
    };
    std::vector<Slot> g_slots;
    const RendererDX12WorldContext* g_context;
    using SequenceFn = unsigned (*)();
    SequenceFn g_sequence;  // RendererDX12_DrawingSequence: the frame being drawn
    unsigned g_lastSlot = ~0u;
    // The vertex buffer Draw last bound: forgotten when RendererDX12 records in between (Begin) or a kept buffer is
    // bound (ForgetVertexBinding, RenderLayer_DrawBuffer).
    struct BoundVertices {
      uint64_t buffer = 0;
      unsigned stride = 0;
      command_list* list = nullptr;
    } g_boundVertices;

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
      g_lists.clear();
      g_list = nullptr;
      g_listNative = nullptr;
      g_device.reset();
      g_deviceNative = nullptr;
      if (g_nullHeap) g_nullHeap->Release();
      g_nullHeap = nullptr;
      g_nullSrv = {};
    }

    bool g_viewsFailed = false;

    // Only the current list's binding survives. Never wrap into a page referenced by earlier draws.
    void List::BindViews(ID3D12GraphicsCommandList* list, pipeline_layout layout, const resource_view* source, unsigned size) {
      auto* root = reinterpret_cast<ID3D12RootSignature*>(layout.handle);
      if (_current_root_signature[0] != root) {
        list->SetGraphicsRootSignature(root);
        _current_root_signature[0] = root;
        count = 0;
      }
      if (!size) {
        count = 0;
        return;
      }
      // push_constants can already have changed the root signature before this call.
      if (viewsRoot == root && count == size && std::memcmp(views, source, size * sizeof(*source)) == 0) return;
      constexpr unsigned capacity = 2048;
      Slot& slot = g_slots[g_context->frameIndex];
      if (slot.next + size > capacity) {
        ++slot.page;
        slot.next = 0;
      }
      if (slot.page == slot.heaps.size()) {
        D3D12_DESCRIPTOR_HEAP_DESC desc = {D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, capacity, D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE, 0};
        Microsoft::WRL::ComPtr<ID3D12DescriptorHeap> heap;
        if (FAILED(g_deviceNative->CreateDescriptorHeap(&desc, IID_PPV_ARGS(&heap)))) {
          g_viewsFailed = true;
          g_host->Log("%s: unable to allocate DX12 texture descriptors; skipping effect draws", kName);
          return;
        }
        slot.heaps.push_back(std::move(heap));
      }
      auto* heap = slot.heaps[slot.page].Get();
      if (_current_descriptor_heaps[0] != heap) {
        list->SetDescriptorHeaps(1, &heap);
        _current_descriptor_heaps[0] = heap;
      }
      const UINT step = g_deviceNative->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
      auto cpu = heap->GetCPUDescriptorHandleForHeapStart();
      auto gpu = heap->GetGPUDescriptorHandleForHeapStart();
      cpu.ptr += slot.next * step;
      gpu.ptr += slot.next * step;
      D3D12_CPU_DESCRIPTOR_HANDLE handles[16];
      for (unsigned i = 0; i < size; ++i) handles[i].ptr = static_cast<SIZE_T>(source[i].handle);
      g_deviceNative->CopyDescriptors(1, &cpu, &size, size, handles, nullptr, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
      list->SetGraphicsRootDescriptorTable(2, gpu);
      slot.next += size;
      count = size;
      viewsRoot = root;
      std::memcpy(views, source, size * sizeof(*source));
    }

    void BindViews(pipeline_layout layout, const resource_view* source, unsigned size) {
      if (!g_viewsFailed) g_list->BindViews(g_listNative, layout, source, size);
    }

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
        auto found = std::find_if(g_lists.begin(), g_lists.end(), [&](const auto& entry) { return entry.first == context.list; });
        if (found == g_lists.end()) {
          g_lists.emplace_back(context.list, std::make_unique<List>(g_device.get(), context.list));
          found = g_lists.end() - 1;
        }
        // Another list since: whatever this one had bound is from an earlier frame.
        g_list = found->second.get();
        g_list->Forget();
        g_listNative = context.list;
      }
      if (g_slots.size() != context.frameCount) {
        for (Slot& slot : g_slots) {
          for (Upload& upload : slot.buffers) Destroy(upload);
          for (const resource r : slot.retired) g_device->destroy_resource(r);
        }
        g_slots.assign(context.frameCount, Slot());
      }
      Slot& slot = g_slots[context.frameIndex];
      // A new frame in this slot: the GPU has finished its previous one. RendererDX12 moves to the next slot at each
      // Present only, so a change of slot is a new frame (several draws of the queues may share one).
      if (g_lastSlot != context.frameIndex || slot.frame == ~0u) {
        g_lastSlot = context.frameIndex;
        slot.frame = 0;
        slot.used = 0;
        slot.page = slot.next = 0;
        g_viewsFailed = false;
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
        g_boundVertices = {};  // RendererDX12 drew in between: its own vertex buffer is bound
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

    // `bytes` at an offset of the slot's current upload buffer that is a multiple of `alignment` (any positive value,
    // not only powers of two); a bigger buffer (twice the last, or `bytes`) when it does not fit. Null when one could
    // not be created. The buffer stays mapped and is readable as vertices and as a copy source (GENERIC_READ).
    Upload* Allocate(uint64_t bytes, uint64_t alignment, uint64_t& start) {
      Slot& slot = g_slots[g_context->frameIndex];
      if (!slot.buffers.empty()) {
        Upload& upload = slot.buffers.back();
        start = (slot.used + alignment - 1) / alignment * alignment;
        if (start + bytes <= upload.size) {
          slot.used = start + bytes;
          return &upload;
        }
      }
      Upload upload;
      upload.size = std::max<uint64_t>(slot.buffers.empty() ? 256 * 1024 : slot.buffers.back().size * 2, bytes);
      void* cpu = nullptr;
      if (!g_device->create_resource(resource_desc(upload.size, memory_heap::upload, resource_usage::vertex_buffer), nullptr,
                                     resource_usage::cpu_access, &upload.buffer))
        return nullptr;
      if (!g_device->map_buffer_region(upload.buffer, 0, UINT64_MAX, map_access::write_only, &cpu)) {
        g_device->destroy_resource(upload.buffer);
        return nullptr;
      }
      upload.cpu = static_cast<uint8_t*>(cpu);
      slot.buffers.push_back(upload);
      start = 0;
      slot.used = bytes;
      return &slot.buffers.back();
    }

    // Above this, staging goes through a buffer of its own, destroyed when the slot comes round: the patterns and
    // flipbooks effects upload once (megabytes) would otherwise grow every slot's ring for good.
    constexpr uint64_t kRingLimit = 1024 * 1024;

    // `bytes` of staging at an `alignment` multiple: from the ring, or (above kRingLimit) a buffer of its own. Sets
    // `buffer` and `cpu` to where to write; false when no buffer could be created.
    bool Stage(uint64_t bytes, uint64_t alignment, resource& buffer, uint8_t*& cpu, uint64_t& start) {
      if (bytes <= kRingLimit) {
        Upload* const upload = Allocate(bytes, alignment, start);
        if (!upload) return false;
        buffer = upload->buffer;
        cpu = upload->cpu;
        return true;
      }
      void* mapped = nullptr;
      if (!g_device->create_resource(resource_desc(bytes, memory_heap::upload, resource_usage::copy_source), nullptr,
                                     resource_usage::cpu_access, &buffer))
        return false;
      if (!g_device->map_buffer_region(buffer, 0, UINT64_MAX, map_access::write_only, &mapped)) {
        g_device->destroy_resource(buffer);
        return false;
      }
      g_slots[g_context->frameIndex].retired.push_back(buffer);
      cpu = static_cast<uint8_t*>(mapped);
      start = 0;
      return true;
    }

    bool Draw(const RenderLayerFrame& frame, const void* vertices, unsigned count, unsigned stride) {
      if (g_viewsFailed) return false;
      const uint64_t bytes = uint64_t(count) * stride;
      // Vertices start at a multiple of the stride: the buffer stays bound from its start and each draw picks its
      // first vertex, instead of binding the buffer again for every draw.
      uint64_t start = 0;
      Upload* const found = Allocate(bytes, stride, start);
      if (!found) return false;
      Upload& upload = *found;
      std::memcpy(upload.cpu + start, vertices, static_cast<size_t>(bytes));
      if (g_boundVertices.buffer != upload.buffer.handle || g_boundVertices.stride != stride || g_boundVertices.list != frame.list) {
        const uint64_t zero = 0;
        frame.list->bind_vertex_buffers(0, 1, &upload.buffer, &zero, &stride);
        g_boundVertices = {upload.buffer.handle, stride, frame.list};
      }
      frame.list->draw(count, 1, static_cast<uint32_t>(start / stride), 0);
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

    // A new default-heap buffer filled from the slot's upload ring on the frame's list; the old one is destroyed when
    // this slot comes round again.
    bool Upload(const RenderLayerFrame& frame, RenderLayerBuffer& buffer, const void* data, size_t bytes) {
      Slot& slot = g_slots[g_context->frameIndex];
      if (buffer.buffer != 0) slot.retired.push_back(buffer.buffer);
      buffer = {};
      if (bytes == 0) return true;
      resource staging = {};
      uint8_t* cpu = nullptr;
      uint64_t start = 0;
      if (!Stage(bytes, 16, staging, cpu, start)) return false;
      std::memcpy(cpu + start, data, bytes);
      if (!g_device->create_resource(resource_desc(bytes, memory_heap::default_, resource_usage::vertex_buffer | resource_usage::copy_dest), nullptr,
                                     resource_usage::copy_dest, &buffer.buffer))
        return false;
      frame.list->copy_buffer_region(staging, start, buffer.buffer, 0, bytes);
      const resource_usage from = resource_usage::copy_dest, to = resource_usage::vertex_buffer;
      frame.list->barrier(1, &buffer.buffer, &from, &to);
      buffer.size = bytes;
      return true;
    }

    // Through the slot's upload ring, laid out as the device wants (placed at 512 bytes, rows on 256), copied on the
    // frame's list.
    bool UpdateTexture(const RenderLayerFrame& frame, resource texture, const void* data, unsigned rowPitch, unsigned slicePitch) {
      auto* destination = reinterpret_cast<ID3D12Resource*>(texture.handle);
      const D3D12_RESOURCE_DESC desc = destination->GetDesc();
      D3D12_PLACED_SUBRESOURCE_FOOTPRINT footprint = {};
      UINT rows = 0;
      UINT64 rowBytes = 0, total = 0;
      g_deviceNative->GetCopyableFootprints(&desc, 0, 1, 0, &footprint, &rows, &rowBytes, &total);
      resource staging = {};
      uint8_t* cpu = nullptr;
      uint64_t start = 0;
      if (!Stage(total, D3D12_TEXTURE_DATA_PLACEMENT_ALIGNMENT, staging, cpu, start)) return false;
      footprint.Offset += start;
      const UINT depth = desc.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE3D ? desc.DepthOrArraySize : 1u;
      const size_t copied = static_cast<size_t>(std::min<UINT64>(rowBytes, rowPitch));
      for (UINT z = 0; z < depth; ++z)
        for (UINT y = 0; y < rows; ++y)
          std::memcpy(cpu + footprint.Offset + (SIZE_T(z) * rows + y) * footprint.Footprint.RowPitch,
                      static_cast<const uint8_t*>(data) + SIZE_T(z) * slicePitch + SIZE_T(y) * rowPitch, copied);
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

    RenderLayerBackend kBackend = {Begin, End, CopyTargetCommon, ReadDepth, Draw, WorldDepth, ClearCommon, GameTexture, Upload, UpdateTexture, {0}, BindViews, &g_viewsFailed};

    // RendererDX12 frame sequence -> RenderLayer publish index, for the frames that may still be drawn.
    unsigned g_published[4];

    void PublishDX12(unsigned sequence, void*) {
      g_published[sequence % 4] = Publish();
    }

    RenderLayerFrame Frame(const RendererDX12WorldContext& context) {
      SetDrawing(g_published[g_sequence() % 4]);
      // The null view belongs to the attached device (Attach makes it).
      kBackend.nullTexture = {static_cast<uint64_t>(g_nullSrv.ptr)};
      // A render target view on Direct3D 12 is its CPU descriptor handle.
      return {g_device.get(), g_list, {static_cast<uint64_t>(context.sceneRtv.ptr)},
              {reinterpret_cast<uintptr_t>(context.scene)}, reshade::d3d12::convert_format(context.format), context.width,
              context.height, &kBackend, &context, g_published[g_sequence() % 4]};
    }

    void WorldStage(const RendererDX12WorldContext& context, void*) {
      if (!HasWorldCallbacks() || !Attach(context)) return;
      RunWorldCallbacks(Frame(context));
    }

    void Stage(const RendererDX12WorldContext& context, unsigned stage, void*) {
      if (!HasStageCallbacks() || !Attach(context)) return;
      RunStageCallbacks(Frame(context), static_cast<RenderLayerStage>(stage));
    }

    bool DrawWanted(const void* command, void*) {
      SetDrawing(g_published[g_sequence() % 4]);
      return HasDrawCallbacks() && WantsDraw(command);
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

  void ForgetVertexBinding() {
    g_boundVertices = {};
  }

  bool RegisterLayerDX12(const RoHostApi* host) {
    g_host = host;
    const HMODULE module = GetModuleHandleA("RendererDX12.dll");
    if (!module) return false;
    using AddWorld = bool (*)(RendererDX12WorldCallback, void*);
    using AddStage = bool (*)(RendererDX12StageCallback, void*);
    const auto addWorld = reinterpret_cast<AddWorld>(GetProcAddress(module, "RendererDX12_AddWorldCallback"));
    using AddFilteredDraw = bool (*)(RendererDX12DrawCallback, RendererDX12DrawFilter, void*);
    const auto addDraw = reinterpret_cast<AddFilteredDraw>(GetProcAddress(module, "RendererDX12_AddFilteredDrawCallback"));
    const auto addStage = reinterpret_cast<AddStage>(GetProcAddress(module, "RendererDX12_AddStageCallback"));
    g_textureSrv = reinterpret_cast<TextureSrvFn>(GetProcAddress(module, "RendererDX12_TextureSrv"));
    using AddPublish = bool (*)(void (*)(unsigned, void*), void*);
    using Original = const void* (*)(const void*);
    const auto addPublish = reinterpret_cast<AddPublish>(GetProcAddress(module, "RendererDX12_AddPublishCallback"));
    g_sequence = reinterpret_cast<SequenceFn>(GetProcAddress(module, "RendererDX12_DrawingSequence"));
    const auto original = reinterpret_cast<Original>(GetProcAddress(module, "RendererDX12_OriginalCommand"));
    if (!addPublish || !g_sequence || !original) return false;
    SetOriginalCommand(original);
    if (!addWorld || !addDraw || !addStage || !g_textureSrv || !addWorld(&WorldStage, nullptr) ||
        !addDraw(&DrawStage, &DrawWanted, nullptr) || !addStage(&Stage, nullptr) || !addPublish(&PublishDX12, nullptr)) return false;
    using Demand = void (*)(RendererDX12WorldCallback, RendererDX12StageCallback, bool (*)(unsigned, unsigned));
    const auto demand = reinterpret_cast<Demand>(GetProcAddress(module, "RendererDX12_SetLayerDemand"));
    if (demand) demand(&WorldStage, &Stage, [](unsigned sequence, unsigned stage) {
      return NeedsPass(g_published[sequence % 4], stage);
    });
    using DrawDemand = void (*)(RendererDX12DrawCallback, bool (*)(unsigned));
    const auto drawDemand = reinterpret_cast<DrawDemand>(GetProcAddress(module, "RendererDX12_SetDrawDemand"));
    if (drawDemand) drawDemand(&DrawStage, [](unsigned sequence) { return DrawsIn(g_published[sequence % 4]); });
    return true;
  }
}
