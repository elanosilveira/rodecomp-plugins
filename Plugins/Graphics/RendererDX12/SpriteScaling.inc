// Executed on the drawing thread. All passes use the game's existing root signature, descriptor
// ring and command stream. No readback, command-list handoff or wait for the GPU on a cache miss.
namespace {
  const char scaleShader[] = R"hlsl(
Texture2D<float4> src : register(t0);
Texture2D<float4> aux : register(t1);
cbuffer Bounds : register(b0) { int2 extent; };
float4 Read(int2 p) { return src.Load(int3(clamp(p, 0, extent - 1), 0)); }
float4 Other(int2 p) { return aux.Load(int3(clamp(p, 0, extent - 1), 0)); }
float4 Fullscreen(uint id : SV_VertexID) : SV_Position {
  return float4(id == 1 ? 3 : -1, id == 2 ? -3 : 1, 0, 1);
}
)hlsl"
#include "Xbrz.h"
#include "ScaleFX.h"
R"hlsl(
#ifdef PASS
float4 Main(float4 pos : SV_Position) : SV_Target { return PASS(int2(pos.xy)); }
#endif
)hlsl";
  constexpr UINT64 scaleBudget = 128ull << 20;
  UINT64 PageBytes(const DX12Texture& image) {
    return (UINT64(image.width) * image.height * 4 + 65535) & ~65535ull;
  }
}

bool DeviceDX12::PrepareScaler() {
  const bool xbr = m_spriteScaler == SpriteScaler::Xbrz;
  if (m_scalePso[xbr ? Xbr : Output]) return true;
  ComPtr<ID3DBlob> vs;
  if (FAILED(Compile("Fullscreen", "vs_5_0", nullptr, vs, scaleShader, sizeof(scaleShader)-1))) return false;
  D3D12_GRAPHICS_PIPELINE_STATE_DESC desc = {};
  desc.pRootSignature = m_rootSignature.Get();
  desc.VS = {vs->GetBufferPointer(), vs->GetBufferSize()};
  FillPipelineState(keyTextureTarget, desc);
  constexpr const char* names[] = {"XbrCorners", "XbrOutput", "Metric", "Strength", "Junctions", "Tags", "ScaleOutput"};
  for (int i = xbr ? Corners : Metric; i <= (xbr ? Xbr : Output); ++i) {
    const D3D_SHADER_MACRO defines[] = {{"PASS", names[i]}, {nullptr, nullptr}};
    ComPtr<ID3DBlob> ps;
    if (FAILED(Compile("Main", "ps_5_0", defines, ps, scaleShader, sizeof(scaleShader)-1))) return false;
    desc.PS = {ps->GetBufferPointer(), ps->GetBufferSize()};
    if (FAILED(m_device->CreateGraphicsPipelineState(&desc, IID_PPV_ARGS(&m_scalePso[i])))) return false;
  }
  return true;
}

void DeviceDX12::BeginScaling() {
  ++m_scaleFrame;
  const auto next = (m_magnification & spriteFilter) ? spriteScaler.load(std::memory_order_relaxed) : SpriteScaler::Sharp;
  if (next != m_spriteScaler) {
    m_spriteScaler = next;
    m_scaleFailed = false;
    for (auto& pair : m_scaledPages) pair.second.dirty = true;
  }
  if (next == SpriteScaler::Sharp && m_scaleWork[0].resource) {
    for (auto& work : m_scaleWork) if (work.resource) ReleaseTexture(work);
  }
  if (m_scaledPages.empty() || (next != SpriteScaler::Sharp && m_scaleFrame % 60)) return;
  for (auto it = m_scaledPages.begin(); it != m_scaledPages.end();) {
    if (next != SpriteScaler::Sharp && it->second.lastFrame + 120 >= m_scaleFrame) { ++it; continue; }
    m_scaledBytes -= PageBytes(it->second.image);
    ReleaseTexture(it->second.image);
    it = m_scaledPages.erase(it);
  }
}

void DeviceDX12::InvalidateScale(const DX12Texture& source) {
  if (source.rtv != UINT(-1) || m_scaledPages.empty()) return;
  auto it = m_scaledPages.find(source.srv);
  if (it != m_scaledPages.end()) it->second.dirty = true;
}

void DeviceDX12::ScaleDraw(ScalePass pass, DX12Texture& input, DX12Texture& aux, DX12Texture& output, UINT w, UINT h) {
  Transition(input, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
  Transition(aux, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
  Transition(output, D3D12_RESOURCE_STATE_RENDER_TARGET);
  const UINT base = transientSrvBase + m_frame * gpuSrvPerFrame + m_gpuSrvUsed;
  m_gpuSrvUsed += 2;
  OpCopyDescriptors copy;
  copy.count = 2;
  copy.step = m_srvSize;
  copy.destination = m_gpuSrvHeap->GetCPUDescriptorHandleForHeapStart();
  copy.destination.ptr += SIZE_T(base) * m_srvSize;
  const auto cpu = m_cpuSrvHeap->GetCPUDescriptorHandleForHeapStart();
  copy.sources[0].ptr = cpu.ptr + SIZE_T(input.srv) * m_srvSize;
  copy.sources[1].ptr = cpu.ptr + SIZE_T(aux.srv) * m_srvSize;
  Record(copy);
  OpTable table;
  table.table = m_gpuSrvHeap->GetGPUDescriptorHandleForHeapStart();
  table.table.ptr += UINT64(base) * m_srvSize;
  Record(table);
  auto rtv = m_rtvHeap->GetCPUDescriptorHandleForHeapStart();
  rtv.ptr += SIZE_T(output.rtv) * m_rtvSize;
  Record(OpTargets{OpType::Targets, FALSE, rtv, {}});
  Record(OpViewport{OpType::Viewport, w, h});
  Record(OpPipeline{OpType::Pipeline, m_scalePso[pass].Get()});
  Record(OpDraw{OpType::Draw, 3, 0});
}

DX12Texture* DeviceDX12::ScaledSprite(DX12Texture& source) {
  if (&source == &m_white || source.rtv != UINT(-1) || m_scaleFailed) return nullptr;
  const UINT w = source.width, h = source.height;
  const bool xbr = m_spriteScaler == SpriteScaler::Xbrz;
  auto it = m_scaledPages.find(source.srv);
  if (it != m_scaledPages.end()) {
    auto& page = it->second;
    if (page.image.width != 3*w || page.image.height != 3*h) {
      m_scaledBytes -= PageBytes(page.image);
      ReleaseTexture(page.image);
      m_scaledPages.erase(it);
      it = m_scaledPages.end();
    } else {
      page.lastFrame = m_scaleFrame;
      if (!page.dirty) return &page.image;
    }
  }
  // Leave two descriptors for the following classic draw. Never flush in the middle of an instance batch.
  if (m_gpuSrvUsed + (xbr ? 6 : 12) > gpuSrvPerFrame || w > 2048 || h > 2048) return nullptr;
  if (!PrepareScaler()) {
    LogDX12("RendererDX12: sprite scaling pipeline unavailable, using sharp bilinear");
    m_scaleFailed = true;
    return nullptr;
  }
  if (it == m_scaledPages.end()) {
    if (m_scaledPages.size() >= 256 || m_scaledBytes + UINT64(w)*h*36 > scaleBudget) return nullptr;
    DX12Texture image;
    if (!CreateTexture(3*w, 3*h, true, image)) return nullptr;
    m_scaledBytes += PageBytes(image);
    it = m_scaledPages.emplace(source.srv, ScaledPage{std::move(image), m_scaleFrame, true}).first;
  }
  for (unsigned i = 0; i < (xbr ? 1u : 3u); ++i) {
    auto& work = m_scaleWork[i];
    if (work.width >= w && work.height >= h) continue;
    const UINT widthNeeded = std::max(w, work.width), heightNeeded = std::max(h, work.height);
    if (work.resource) ReleaseTexture(work);
    if (!CreateTexture(widthNeeded, heightNeeded, true, work)) return nullptr;
  }
  auto& page = it->second;
  auto& a = m_scaleWork[0];
  OpConstants bounds = {};
  bounds.values[0] = w;
  bounds.values[1] = h;
  Record(bounds);
  Record(OpTopology{OpType::Topology, D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST});
  if (xbr) {
    ScaleDraw(Corners, source, source, a, w, h);
    ScaleDraw(Xbr, source, a, page.image, 3*w, 3*h);
  } else {
    auto& b = m_scaleWork[1];
    auto& c = m_scaleWork[2];
    ScaleDraw(Metric, source, source, a, w, h);
    ScaleDraw(Strength, a, a, b, w, h);
    ScaleDraw(Junctions, b, a, c, w, h);
    ScaleDraw(Tags, c, c, a, w, h);
    ScaleDraw(Output, a, source, page.image, 3*w, 3*h);
  }
  Transition(page.image, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
  page.dirty = false;
  m_rebind = true;
  Rebind();
  return &page.image;
}
