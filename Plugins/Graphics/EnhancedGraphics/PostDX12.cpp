// The post-processing passes on RendererDX12's Direct3D 12 device, run as its world-stage callback
// (RendererDX12World.h): plain D3D12 on the frame's command list, so this plugin does not depend on RendererDX12.
#include <d3d12.h>
#include <d3dcompiler.h>
#include <wrl/client.h>

#include "Post.h"

#include "ColorLut.h"
#include "FrameState.h"
#include "PassConstants.h"
#include "Settings.h"
#include "Shaders.h"

#include "RoPlugin.h"
#include "../RendererDX12/RendererDX12World.h"

#include <cstring>
#include <utility>
#include <vector>

using Microsoft::WRL::ComPtr;

namespace enhanced {
  namespace {
    struct Texture {
      ComPtr<ID3D12Resource> resource;
      D3D12_RESOURCE_STATES state = D3D12_RESOURCE_STATE_COMMON;
      UINT rtv = UINT(-1);
    };

    // Textures: the world's copy, then light diffusion's downsampled levels, then its merged levels (Up(0) is what the
    // final pass reads).
    constexpr UINT Copy = 0;
    constexpr UINT Down(UINT level) { return 1 + level; }
    constexpr UINT Up(UINT level) { return 1 + BloomLevels + level; }
    constexpr UINT TextureCount = 2 * BloomLevels;  // no merged smallest level: Down(BloomLevels - 1) stands for it
    // Descriptor tables, one per pass: t0 its source, t1 its second source, t2-t3 the colour transforms.
    constexpr UINT TableFinal = 0;
    constexpr UINT TableDown(UINT level) { return 1 + level; }  // level 0: the prefilter, from the copy
    constexpr UINT TableUp(UINT level) { return 1 + BloomLevels + level; }
    constexpr UINT TableCount = 2 * BloomLevels;
    // What a merge pass reads below its level: the smallest level as downsampled, then the merged ones.
    constexpr UINT Below(UINT level) { return level + 2 == BloomLevels ? Down(level + 1) : Up(level + 1); }
    // The textures each table's pass reads as t0 and t1.
    constexpr UINT TableSource(UINT table) {
      if (table == TableFinal || table == TableDown(0)) return Copy;
      return table < TableUp(0) ? Down(table - TableDown(1)) : Below(table - TableUp(0));
    }
    constexpr UINT TableSecond(UINT table) {
      return table == TableFinal ? Up(0) : table >= TableUp(0) ? Down(table - TableUp(0)) : Copy;
    }
    // A texture's width or height, from the screen's.
    constexpr UINT SlotSize(UINT size, UINT slot) {
      return slot == Copy ? size : BloomLevelSize(size, slot >= Up(0) ? slot - Up(0) : slot - Down(0));
    }
    constexpr DXGI_FORMAT kBloomFormat = DXGI_FORMAT_R16G16B16A16_FLOAT;
    constexpr UINT kSrvsPerTable = 4;
    // LUT rows padded to D3D12's 256-byte row pitch; each LUT starts on a 512-byte placement boundary.
    constexpr UINT kLutRowPitch = (LutSize * 4 + D3D12_TEXTURE_DATA_PITCH_ALIGNMENT - 1) & ~(D3D12_TEXTURE_DATA_PITCH_ALIGNMENT - 1);
    constexpr UINT64 kLutUploadBytes = UINT64(kLutRowPitch) * LutSize * LutSize;
    static_assert(kLutUploadBytes % D3D12_TEXTURE_DATA_PLACEMENT_ALIGNMENT == 0);

    // Objects that a frame still in flight may use, released frameCount callbacks later.
    struct Retired {
      UINT frames;
      std::vector<ComPtr<ID3D12Object>> objects;
    };

    struct State {
      ID3D12Device* device = nullptr;
      bool failed = false;
      bool lutsUploaded = false;
      bool lutsFresh = true;   // the colour transforms were never filled: still in the state they were created in
      bool sizedBloom = false; // the sized textures include the bloom targets
      unsigned revision = 0;   // g_settingsRevision the colour transforms were built for
      UINT width = 0;
      UINT height = 0;
      DXGI_FORMAT format = DXGI_FORMAT_UNKNOWN;
      ComPtr<ID3D12RootSignature> root;
      ComPtr<ID3D12PipelineState> prefilter;
      ComPtr<ID3D12PipelineState> downsample;
      ComPtr<ID3D12PipelineState> upsample;
      ComPtr<ID3D12PipelineState> final;
      ComPtr<ID3D12Resource> luts[2];
      ComPtr<ID3D12Resource> lutUpload;
      Texture textures[TextureCount];
      ComPtr<ID3D12DescriptorHeap> srvHeap;
      ComPtr<ID3D12DescriptorHeap> rtvHeap;
      std::vector<Retired> retired;
    } g_state;

    D3D12_RESOURCE_BARRIER Barrier(ID3D12Resource* resource, D3D12_RESOURCE_STATES before, D3D12_RESOURCE_STATES after) {
      D3D12_RESOURCE_BARRIER barrier = {};
      barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
      barrier.Transition.pResource = resource;
      barrier.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
      barrier.Transition.StateBefore = before;
      barrier.Transition.StateAfter = after;
      return barrier;
    }

    void Transition(ID3D12GraphicsCommandList* list, Texture& texture, D3D12_RESOURCE_STATES state) {
      if (texture.state != state) {
        const D3D12_RESOURCE_BARRIER barrier = Barrier(texture.resource.Get(), texture.state, state);
        list->ResourceBarrier(1, &barrier);
        texture.state = state;
      }
    }

    void Retire(UINT frames, std::vector<ComPtr<ID3D12Object>> objects) {
      g_state.retired.push_back({frames + 1, std::move(objects)});
    }

    void AgeRetired() {
      for (auto it = g_state.retired.begin(); it != g_state.retired.end();) {
        it = --it->frames == 0 ? g_state.retired.erase(it) : it + 1;
      }
    }

    void Reset() {
      g_state = State();
    }

    HRESULT CompileShader(const char* entry, const char* profile, ComPtr<ID3DBlob>& output) {
      const D3D_SHADER_MACRO defines[] = {{"DX12", "1"}, {nullptr, nullptr}};
      ComPtr<ID3DBlob> errors;
      const HRESULT result = D3DCompile(kShaderSource, kShaderSourceLength, kName, defines, nullptr, entry, profile, D3DCOMPILE_OPTIMIZATION_LEVEL3, 0,
                                        &output, &errors);
      if (FAILED(result) && errors) {
        g_host->Log("%s: Direct3D 12 shader %s: %s", kName, entry, static_cast<const char*>(errors->GetBufferPointer()));
      }
      return result;
    }

    bool CreatePipelines(ID3D12Device* device, DXGI_FORMAT format) {
      D3D12_DESCRIPTOR_RANGE range = {};
      range.RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
      range.NumDescriptors = kSrvsPerTable;
      D3D12_ROOT_PARAMETER parameters[2] = {};
      parameters[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
      parameters[0].Constants.Num32BitValues = ConstantCount * 4;
      parameters[0].ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
      parameters[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
      parameters[1].DescriptorTable.NumDescriptorRanges = 1;
      parameters[1].DescriptorTable.pDescriptorRanges = &range;
      parameters[1].ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
      D3D12_STATIC_SAMPLER_DESC sampler = {};
      sampler.Filter = D3D12_FILTER_MIN_MAG_MIP_LINEAR;
      sampler.AddressU = sampler.AddressV = sampler.AddressW = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
      sampler.MaxAnisotropy = 1;
      sampler.ComparisonFunc = D3D12_COMPARISON_FUNC_NEVER;
      sampler.MaxLOD = D3D12_FLOAT32_MAX;
      sampler.ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
      D3D12_ROOT_SIGNATURE_DESC rootDesc = {2, parameters, 1, &sampler, D3D12_ROOT_SIGNATURE_FLAG_NONE};
      ComPtr<ID3DBlob> serialized;
      ComPtr<ID3DBlob> errors;
      if (FAILED(D3D12SerializeRootSignature(&rootDesc, D3D_ROOT_SIGNATURE_VERSION_1, &serialized, &errors)) ||
          FAILED(device->CreateRootSignature(0, serialized->GetBufferPointer(), serialized->GetBufferSize(), IID_PPV_ARGS(&g_state.root)))) {
        return false;
      }

      ComPtr<ID3DBlob> vertex;
      if (FAILED(CompileShader("VSMain", "vs_5_0", vertex))) {
        return false;
      }
      // Light diffusion's levels are half-float: the glow is kept in a range above 1 until the final pass.
      const struct {
        const char* entry;
        ComPtr<ID3D12PipelineState>* pipeline;
        DXGI_FORMAT target;
      } pixels[] = {{"PSBloomPrefilter", &g_state.prefilter, kBloomFormat}, {"PSBloomDown", &g_state.downsample, kBloomFormat},
                    {"PSBloomUp", &g_state.upsample, kBloomFormat}, {"PSFinal", &g_state.final, format}};
      for (const auto& [entry, pipeline, target] : pixels) {
        ComPtr<ID3DBlob> pixel;
        if (FAILED(CompileShader(entry, "ps_5_0", pixel))) {
          return false;
        }
        D3D12_GRAPHICS_PIPELINE_STATE_DESC desc = {};
        desc.pRootSignature = g_state.root.Get();
        desc.VS = {vertex->GetBufferPointer(), vertex->GetBufferSize()};
        desc.PS = {pixel->GetBufferPointer(), pixel->GetBufferSize()};
        desc.BlendState.RenderTarget[0].RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
        desc.BlendState.RenderTarget[0].SrcBlend = desc.BlendState.RenderTarget[0].SrcBlendAlpha = D3D12_BLEND_ONE;
        desc.BlendState.RenderTarget[0].DestBlend = desc.BlendState.RenderTarget[0].DestBlendAlpha = D3D12_BLEND_ZERO;
        desc.BlendState.RenderTarget[0].BlendOp = desc.BlendState.RenderTarget[0].BlendOpAlpha = D3D12_BLEND_OP_ADD;
        desc.BlendState.RenderTarget[0].LogicOp = D3D12_LOGIC_OP_NOOP;
        desc.SampleMask = UINT_MAX;
        desc.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
        desc.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
        desc.RasterizerState.DepthClipEnable = TRUE;
        desc.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
        desc.NumRenderTargets = 1;
        desc.RTVFormats[0] = target;
        desc.SampleDesc.Count = 1;
        if (FAILED(device->CreateGraphicsPipelineState(&desc, IID_PPV_ARGS(&*pipeline)))) {
          return false;
        }
      }
      return true;
    }

    D3D12_HEAP_PROPERTIES Heap(D3D12_HEAP_TYPE type) {
      D3D12_HEAP_PROPERTIES properties = {};
      properties.Type = type;
      return properties;
    }

    bool CreateLutTextures(ID3D12Device* device) {
      const D3D12_HEAP_PROPERTIES defaultHeap = Heap(D3D12_HEAP_TYPE_DEFAULT);
      D3D12_RESOURCE_DESC desc = {};
      desc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE3D;
      desc.Width = desc.Height = LutSize;
      desc.DepthOrArraySize = LutSize;
      desc.MipLevels = 1;
      desc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
      desc.SampleDesc.Count = 1;
      for (ComPtr<ID3D12Resource>& lut : g_state.luts) {
        if (FAILED(device->CreateCommittedResource(&defaultHeap, D3D12_HEAP_FLAG_NONE, &desc, D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&lut)))) {
          return false;
        }
      }

      return true;
    }

    // Builds both colour transforms for the current settings into a new upload buffer; UploadLuts copies them.
    bool FillLutUpload(ID3D12Device* device) {
      const D3D12_HEAP_PROPERTIES uploadHeap = Heap(D3D12_HEAP_TYPE_UPLOAD);
      D3D12_RESOURCE_DESC buffer = {};
      buffer.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
      buffer.Width = kLutUploadBytes * 2;
      buffer.Height = buffer.DepthOrArraySize = buffer.MipLevels = 1;
      buffer.SampleDesc.Count = 1;
      buffer.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
      void* mapped = nullptr;
      if (FAILED(device->CreateCommittedResource(&uploadHeap, D3D12_HEAP_FLAG_NONE, &buffer, D3D12_RESOURCE_STATE_GENERIC_READ, nullptr,
                                                 IID_PPV_ARGS(&g_state.lutUpload))) ||
          FAILED(g_state.lutUpload->Map(0, nullptr, &mapped))) {
        return false;
      }
      static std::uint32_t texels[LutSize * LutSize * LutSize];
      for (UINT i = 0; i < 2; ++i) {
        BuildLut(i == 0 ? Lut::Weather : Lut::Grade, texels);
        std::uint8_t* base = static_cast<std::uint8_t*>(mapped) + kLutUploadBytes * i;
        for (UINT row = 0; row < LutSize * LutSize; ++row) {
          auto* dst = reinterpret_cast<std::uint32_t*>(base + SIZE_T(row) * kLutRowPitch);
          for (UINT x = 0; x < LutSize; ++x) {
            const auto argb = texels[row * LutSize + x];
            dst[x] = (argb & 0xff00ff00u) | ((argb >> 16) & 255u) | ((argb & 255u) << 16);
          }
        }
      }
      g_state.lutUpload->Unmap(0, nullptr);
      return true;
    }

    void UploadLuts(ID3D12GraphicsCommandList* list, bool fresh) {
      for (UINT i = 0; i < 2; ++i) {
        if (!fresh) {
          const D3D12_RESOURCE_BARRIER back = Barrier(g_state.luts[i].Get(), D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_COPY_DEST);
          list->ResourceBarrier(1, &back);
        }
        D3D12_TEXTURE_COPY_LOCATION to = {};
        to.pResource = g_state.luts[i].Get();
        to.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
        D3D12_TEXTURE_COPY_LOCATION from = {};
        from.pResource = g_state.lutUpload.Get();
        from.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
        from.PlacedFootprint.Offset = kLutUploadBytes * i;
        from.PlacedFootprint.Footprint = {DXGI_FORMAT_R8G8B8A8_UNORM, LutSize, LutSize, LutSize, kLutRowPitch};
        list->CopyTextureRegion(&to, 0, 0, 0, &from, nullptr);
        const D3D12_RESOURCE_BARRIER barrier = Barrier(g_state.luts[i].Get(), D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
        list->ResourceBarrier(1, &barrier);
      }
    }

    // The size-dependent textures and their descriptors; the previous set is retired, not released, since a frame in
    // flight may still read it.
    bool CreateSized(const RendererDX12WorldContext& context) {
      std::vector<ComPtr<ID3D12Object>> old;
      for (Texture& texture : g_state.textures) {
        if (texture.resource) old.push_back(std::move(texture.resource));
        texture = Texture();
      }
      if (g_state.srvHeap) old.push_back(std::move(g_state.srvHeap));
      if (g_state.rtvHeap) old.push_back(std::move(g_state.rtvHeap));
      if (!old.empty()) Retire(context.frameCount, std::move(old));
      g_state.width = g_state.height = 0;

      ID3D12Device* device = context.device;
      const bool needsBloom = g_settings.Bloom();
      g_state.sizedBloom = needsBloom;
      const UINT tables = needsBloom ? TableCount : 1;
      D3D12_DESCRIPTOR_HEAP_DESC heapDesc = {D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, tables * kSrvsPerTable, D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE, 0};
      if (FAILED(device->CreateDescriptorHeap(&heapDesc, IID_PPV_ARGS(&g_state.srvHeap)))) return false;
      heapDesc = {D3D12_DESCRIPTOR_HEAP_TYPE_RTV, TextureCount - 1, D3D12_DESCRIPTOR_HEAP_FLAG_NONE, 0};
      if (needsBloom && FAILED(device->CreateDescriptorHeap(&heapDesc, IID_PPV_ARGS(&g_state.rtvHeap)))) return false;

      const D3D12_HEAP_PROPERTIES defaultHeap = Heap(D3D12_HEAP_TYPE_DEFAULT);
      const UINT rtvSize = device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_RTV);
      for (UINT slot = 0; slot < (needsBloom ? TextureCount : 1u); ++slot) {
        const bool bloom = slot != Copy;
        D3D12_RESOURCE_DESC desc = {};
        desc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
        desc.Width = SlotSize(context.width, slot);
        desc.Height = SlotSize(context.height, slot);
        desc.DepthOrArraySize = 1;
        desc.MipLevels = 1;
        desc.Format = bloom ? kBloomFormat : context.format;
        desc.SampleDesc.Count = 1;
        desc.Flags = bloom ? D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET : D3D12_RESOURCE_FLAG_NONE;
        D3D12_CLEAR_VALUE clear = {};
        clear.Format = desc.Format;
        Texture& texture = g_state.textures[slot];
        texture.state = D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;
        if (FAILED(device->CreateCommittedResource(&defaultHeap, D3D12_HEAP_FLAG_NONE, &desc, texture.state, bloom ? &clear : nullptr,
                                                   IID_PPV_ARGS(&texture.resource)))) {
          return false;
        }
        if (bloom) {
          texture.rtv = slot - Down(0);
          D3D12_CPU_DESCRIPTOR_HANDLE handle = g_state.rtvHeap->GetCPUDescriptorHandleForHeapStart();
          handle.ptr += SIZE_T(texture.rtv) * rtvSize;
          device->CreateRenderTargetView(texture.resource.Get(), nullptr, handle);
        }
      }

      const UINT srvSize = device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
      for (UINT table = 0; table < tables; ++table) {
        const UINT second = table == TableFinal && !needsBloom ? Copy : TableSecond(table);
        ID3D12Resource* sources[kSrvsPerTable] = {g_state.textures[TableSource(table)].resource.Get(),
          g_state.textures[second].resource.Get(), g_state.luts[0].Get(), g_state.luts[1].Get()};
        for (UINT i = 0; i < kSrvsPerTable; ++i) {
          D3D12_CPU_DESCRIPTOR_HANDLE handle = g_state.srvHeap->GetCPUDescriptorHandleForHeapStart();
          handle.ptr += SIZE_T(table * kSrvsPerTable + i) * srvSize;
          device->CreateShaderResourceView(sources[i], nullptr, handle);
        }
      }
      g_state.width = context.width;
      g_state.height = context.height;
      return true;
    }

    bool Prepare(const RendererDX12WorldContext& context) {
      if (g_state.device != context.device || g_state.format != context.format) {
        // A new device (the render system restarted, after the old one drained its queue): nothing old is in flight.
        Reset();
        g_state.device = context.device;
        g_state.format = context.format;
      }
      if (g_state.failed) {
        return false;
      }
      if (!g_state.final) {
        if (!CreatePipelines(context.device, context.format) || !CreateLutTextures(context.device) || !FillLutUpload(context.device)) {
          g_host->Log("%s: Direct3D 12 post-processing unavailable (pipelines or textures could not be created)", kName);
          ID3D12Device* device = context.device;
          Reset();
          g_state.device = device;
          g_state.format = context.format;
          g_state.failed = true;
          return false;
        }
        g_state.revision = g_settingsRevision;
        g_host->Log("%s: Direct3D 12 post-processing ready", kName);
      }
      if (g_state.revision != g_settingsRevision) {
        // The settings changed in the panel: the colour transforms are functions of them. A buffer still waiting to
        // be copied was never given to a command list, so replacing it is safe.
        g_state.revision = g_settingsRevision;
        if (!FillLutUpload(context.device)) return false;
        g_state.lutsUploaded = false;
      }
      if (g_state.width != context.width || g_state.height != context.height || g_state.sizedBloom != g_settings.Bloom()) {
        if (!CreateSized(context)) {
          g_host->Log("%s: Direct3D 12 post-processing textures for %ux%u could not be created", kName, context.width, context.height);
          return false;
        }
      }
      return true;
    }

    D3D12_GPU_DESCRIPTOR_HANDLE TableHandle(ID3D12Device* device, UINT table) {
      D3D12_GPU_DESCRIPTOR_HANDLE handle = g_state.srvHeap->GetGPUDescriptorHandleForHeapStart();
      handle.ptr += UINT64(table) * kSrvsPerTable * device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
      return handle;
    }

    void Pass(const RendererDX12WorldContext& context, D3D12_CPU_DESCRIPTOR_HANDLE target, UINT width, UINT height, ID3D12PipelineState* pipeline,
              UINT table, const Constants& constants) {
      ID3D12GraphicsCommandList* list = context.list;
      list->OMSetRenderTargets(1, &target, FALSE, nullptr);
      const D3D12_VIEWPORT viewport = {0.0f, 0.0f, float(width), float(height), 0.0f, 1.0f};
      const D3D12_RECT scissor = {0, 0, LONG(width), LONG(height)};
      list->RSSetViewports(1, &viewport);
      list->RSSetScissorRects(1, &scissor);
      list->SetPipelineState(pipeline);
      list->SetGraphicsRoot32BitConstants(0, ConstantCount * 4, &constants.k[0][0], 0);
      list->SetGraphicsRootDescriptorTable(1, TableHandle(context.device, table));
      list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
      list->DrawInstanced(3, 1, 0, 0);
    }

    D3D12_CPU_DESCRIPTOR_HANDLE BloomRtv(ID3D12Device* device, UINT slot) {
      D3D12_CPU_DESCRIPTOR_HANDLE handle = g_state.rtvHeap->GetCPUDescriptorHandleForHeapStart();
      handle.ptr += SIZE_T(g_state.textures[slot].rtv) * device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_RTV);
      return handle;
    }

    void CopyScene(ID3D12GraphicsCommandList* list, ID3D12Resource* scene, Texture& destination) {
      Transition(list, destination, D3D12_RESOURCE_STATE_COPY_DEST);
      D3D12_RESOURCE_BARRIER barrier = Barrier(scene, D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_COPY_SOURCE);
      list->ResourceBarrier(1, &barrier);
      list->CopyResource(destination.resource.Get(), scene);
      barrier = Barrier(scene, D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_RENDER_TARGET);
      list->ResourceBarrier(1, &barrier);
      Transition(list, destination, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
    }

    void WorldCallback(const RendererDX12WorldContext& context, void*) {
      AgeRetired();
      const bool world = g_frame.pending;
      g_frame.pending = false;
      if (!world || !Prepare(context)) {
        return;
      }
      ID3D12GraphicsCommandList* list = context.list;
      if (!g_state.lutsUploaded) {
        UploadLuts(list, g_state.lutsFresh);
        g_state.lutsFresh = false;
        g_state.lutsUploaded = true;
        Retire(context.frameCount, {std::move(g_state.lutUpload)});
      }

      CopyScene(list, context.scene, g_state.textures[Copy]);
      ID3D12DescriptorHeap* heaps[] = {g_state.srvHeap.Get()};
      list->SetDescriptorHeaps(1, heaps);
      list->SetGraphicsRootSignature(g_state.root.Get());

      Constants constants;
      if (g_settings.Bloom()) {
        // Each pass renders one level from the previous ones: a level is a render target while written, read after.
        const auto pass = [&](UINT slot, UINT table, ID3D12PipelineState* pipeline, UINT from, float scatter) {
          const UINT width = SlotSize(context.width, slot), height = SlotSize(context.height, slot);
          const UINT fromWidth = SlotSize(context.width, from), fromHeight = SlotSize(context.height, from);
          Texture& target = g_state.textures[slot];
          Transition(list, target, D3D12_RESOURCE_STATE_RENDER_TARGET);
          FillPassConstants(constants, width, height, 1.0f / fromWidth, 1.0f / fromHeight);
          constants.k[4][2] = scatter;
          Pass(context, BloomRtv(context.device, slot), width, height, pipeline, table, constants);
          Transition(list, target, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
        };
        pass(Down(0), TableDown(0), g_state.prefilter.Get(), Copy, 0.0f);
        for (UINT i = 1; i < BloomLevels; ++i) pass(Down(i), TableDown(i), g_state.downsample.Get(), Down(i - 1), 0.0f);
        for (UINT i = BloomLevels - 1; i-- > 0;) {
          pass(Up(i), TableUp(i), g_state.upsample.Get(), Below(i), BloomScatter);
        }
      }

      FillFinalConstants(constants, context.width, context.height);
      Pass(context, context.sceneRtv, context.width, context.height, g_state.final.Get(), TableFinal, constants);
    }
  }

  bool InstallPostDX12() {
    const HMODULE module = GetModuleHandleA("RendererDX12.dll");
    using Add = bool (*)(RendererDX12WorldCallback, void*);
    const auto add = module ? reinterpret_cast<Add>(GetProcAddress(module, "RendererDX12_AddWorldCallback")) : nullptr;
    if (!add) {
      return false;
    }
    return add(&WorldCallback, nullptr);
  }
}
