#include "RenderDevice.h"
#include "FrameStats.h"

void NativeGameDraw(RenderExtensions* world);
void DeleteNativeWorld(RenderExtensions* world);

#include <algorithm>
#include <cstring>

namespace {
  DWORD DwordBits(float value) {
    DWORD result;
    std::memcpy(&result, &value, sizeof(result));
    return result;
  }
}

// DeviceStateDX9::Initialize reads these from a fresh D3D9 device; they are the documented D3D9 defaults.
DeviceStateDX12::DeviceStateDX12() : render{}, textureStage{}, sampler{}, textures{} {
  render[D3DRS_ZENABLE] = D3DZB_TRUE;
  render[D3DRS_FILLMODE] = D3DFILL_SOLID;
  render[D3DRS_SHADEMODE] = D3DSHADE_GOURAUD;
  render[D3DRS_ZWRITEENABLE] = TRUE;
  render[D3DRS_LASTPIXEL] = TRUE;
  render[D3DRS_SRCBLEND] = D3DBLEND_ONE;
  render[D3DRS_DESTBLEND] = D3DBLEND_ZERO;
  render[D3DRS_CULLMODE] = D3DCULL_CCW;
  render[D3DRS_ZFUNC] = D3DCMP_LESSEQUAL;
  render[D3DRS_ALPHAFUNC] = D3DCMP_ALWAYS;
  render[D3DRS_FOGEND] = DwordBits(1.0f);
  render[D3DRS_FOGDENSITY] = DwordBits(1.0f);
  render[D3DRS_STENCILFUNC] = D3DCMP_ALWAYS;
  render[D3DRS_STENCILFAIL] = D3DSTENCILOP_KEEP;
  render[D3DRS_STENCILZFAIL] = D3DSTENCILOP_KEEP;
  render[D3DRS_STENCILPASS] = D3DSTENCILOP_KEEP;
  render[D3DRS_STENCILMASK] = 0xFFFFFFFFu;
  render[D3DRS_STENCILWRITEMASK] = 0xFFFFFFFFu;
  render[D3DRS_TEXTUREFACTOR] = 0xFFFFFFFFu;
  render[D3DRS_CLIPPING] = TRUE;
  render[D3DRS_LIGHTING] = TRUE;
  render[D3DRS_COLORVERTEX] = TRUE;
  render[D3DRS_LOCALVIEWER] = TRUE;
  render[D3DRS_DIFFUSEMATERIALSOURCE] = D3DMCS_COLOR1;
  render[D3DRS_SPECULARMATERIALSOURCE] = D3DMCS_COLOR2;
  render[D3DRS_POINTSIZE] = DwordBits(1.0f);
  render[D3DRS_POINTSIZE_MIN] = DwordBits(1.0f);
  render[D3DRS_POINTSCALE_A] = DwordBits(1.0f);
  render[D3DRS_POINTSIZE_MAX] = DwordBits(64.0f);
  render[D3DRS_MULTISAMPLEANTIALIAS] = TRUE;
  render[D3DRS_MULTISAMPLEMASK] = 0xFFFFFFFFu;
  render[D3DRS_COLORWRITEENABLE] = 0x0000000Fu;
  render[D3DRS_BLENDOP] = D3DBLENDOP_ADD;
  render[D3DRS_POSITIONDEGREE] = D3DDEGREE_CUBIC;
  render[D3DRS_NORMALDEGREE] = D3DDEGREE_LINEAR;
  render[D3DRS_MINTESSELLATIONLEVEL] = DwordBits(1.0f);
  render[D3DRS_MAXTESSELLATIONLEVEL] = DwordBits(1.0f);
  render[D3DRS_CCW_STENCILFAIL] = D3DSTENCILOP_KEEP;
  render[D3DRS_CCW_STENCILZFAIL] = D3DSTENCILOP_KEEP;
  render[D3DRS_CCW_STENCILPASS] = D3DSTENCILOP_KEEP;
  render[D3DRS_CCW_STENCILFUNC] = D3DCMP_ALWAYS;
  render[D3DRS_COLORWRITEENABLE1] = 0x0000000Fu;
  render[D3DRS_COLORWRITEENABLE2] = 0x0000000Fu;
  render[D3DRS_COLORWRITEENABLE3] = 0x0000000Fu;
  render[D3DRS_BLENDFACTOR] = 0xFFFFFFFFu;
  render[D3DRS_SRCBLENDALPHA] = D3DBLEND_ONE;
  render[D3DRS_DESTBLENDALPHA] = D3DBLEND_ZERO;
  render[D3DRS_BLENDOPALPHA] = D3DBLENDOP_ADD;

  for (UINT stage = 0; stage < 2; ++stage) {
    DWORD* ts = textureStage[stage];
    ts[D3DTSS_COLOROP] = stage == 0 ? D3DTOP_MODULATE : D3DTOP_DISABLE;
    ts[D3DTSS_COLORARG1] = D3DTA_TEXTURE;
    ts[D3DTSS_COLORARG2] = D3DTA_CURRENT;
    ts[D3DTSS_ALPHAOP] = stage == 0 ? D3DTOP_SELECTARG1 : D3DTOP_DISABLE;
    ts[D3DTSS_ALPHAARG1] = D3DTA_TEXTURE;
    ts[D3DTSS_ALPHAARG2] = D3DTA_CURRENT;
    ts[D3DTSS_TEXCOORDINDEX] = stage;
    ts[D3DTSS_COLORARG0] = D3DTA_CURRENT;
    ts[D3DTSS_ALPHAARG0] = D3DTA_CURRENT;
    ts[D3DTSS_RESULTARG] = D3DTA_CURRENT;

    DWORD* ss = sampler[stage];
    ss[D3DSAMP_ADDRESSU] = D3DTADDRESS_WRAP;
    ss[D3DSAMP_ADDRESSV] = D3DTADDRESS_WRAP;
    ss[D3DSAMP_ADDRESSW] = D3DTADDRESS_WRAP;
    ss[D3DSAMP_MAGFILTER] = D3DTEXF_POINT;
    ss[D3DSAMP_MINFILTER] = D3DTEXF_POINT;
    ss[D3DSAMP_MIPFILTER] = D3DTEXF_NONE;
    ss[D3DSAMP_MAXANISOTROPY] = 1;
  }
}

void DeviceStateDX12::Begin() {
  textures[0] = nullptr;
  textures[1] = nullptr;
}

void DeviceStateDX12::End() {
  textures[0] = nullptr;
  textures[1] = nullptr;
}

void DeviceStateDX12::SetRenderState(D3DRENDERSTATETYPE state, DWORD value) {
  if (static_cast<UINT>(state) < 210 && render[state] != value) {
    render[state] = value;
    ++version;
  }
}

void DeviceStateDX12::SetSamplerState(UINT stage, D3DSAMPLERSTATETYPE state, DWORD value) {
  if (stage < 2 && static_cast<UINT>(state) < 14 && sampler[stage][state] != value) {
    sampler[stage][state] = value;
    ++version;
  }
}

void DeviceStateDX12::SetTexture(UINT stage, GpuResource* texture) {
  if (stage < 2) {
    textures[stage] = texture;
  }
}

void DeviceStateDX12::SetTextureStageState(UINT stage, D3DTEXTURESTAGESTATETYPE state, DWORD value) {
  if (stage < 2 && static_cast<UINT>(state) < 33 && textureStage[stage][state] != value) {
    textureStage[stage][state] = value;
    ++version;
  }
}

ScopedDeviceStateDX12::ScopedDeviceStateDX12(DeviceStateDX12& state) : m_state(&state) {
  std::memcpy(m_render, state.render, sizeof(m_render));
  std::memcpy(m_textureStage, state.textureStage, sizeof(m_textureStage));
  std::memcpy(m_sampler, state.sampler, sizeof(m_sampler));
}

ScopedDeviceStateDX12::~ScopedDeviceStateDX12() {
  std::memcpy(m_state->render, m_render, sizeof(m_render));
  std::memcpy(m_state->textureStage, m_textureStage, sizeof(m_textureStage));
  std::memcpy(m_state->sampler, m_sampler, sizeof(m_sampler));
  ++m_state->version;
}

void RenderDevice::Draw(D3DPRIMITIVETYPE type, UINT primitiveCount, const void* vertices, UINT vertexCount, UINT stride, const std::uint16_t* indices,
                      UINT indexCount, bool lightmapped) {
  const std::lock_guard<RenderLock> lock(m_lock);
  if (m_lost) return;
  if (primitiveCount == 0 || vertexCount == 0) {
    return;
  }

  D3D_PRIMITIVE_TOPOLOGY topology;
  std::uint32_t topologyType = 0;
  UINT count;
  switch (type) {
    case D3DPT_POINTLIST:
      topology = D3D_PRIMITIVE_TOPOLOGY_POINTLIST;
      topologyType = 2;
      count = primitiveCount;
      break;
    case D3DPT_LINELIST:
      topology = D3D_PRIMITIVE_TOPOLOGY_LINELIST;
      topologyType = 1;
      count = primitiveCount * 2;
      break;
    case D3DPT_LINESTRIP:
      topology = D3D_PRIMITIVE_TOPOLOGY_LINESTRIP;
      topologyType = 1;
      count = primitiveCount + 1;
      break;
    case D3DPT_TRIANGLESTRIP:
      topology = D3D_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP;
      count = primitiveCount + 2;
      break;
    case D3DPT_TRIANGLEFAN:
      topology = D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST;
      count = primitiveCount * 3;
      break;
    default:
      topology = D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST;
      count = primitiveCount * 3;
      break;
  }

  if (type == D3DPT_TRIANGLEFAN) {
    m_fanIndices.resize(count);
    for (UINT i = 0; i < primitiveCount; ++i) {
      std::uint16_t* triangle = &m_fanIndices[i * 3];
      if (indices) {
        triangle[0] = indices[0];
        triangle[1] = indices[i + 1];
        triangle[2] = indices[i + 2];
      } else {
        triangle[0] = 0;
        triangle[1] = std::uint16_t(i + 1);
        triangle[2] = std::uint16_t(i + 2);
      }
    }
    indices = m_fanIndices.data();
  } else if (indices) {
    count = std::min(count, indexCount);
  }

  const DerivedState& derived = Pipeline(lightmapped);
  const auto key = derived.key | (topologyType << keyTopologyShift);
  CountDraw(vertexCount, topologyType ? 0 : (topology == D3D_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP ? count - 2 : count / 3));
  SubmitDraw(topology, count, vertices, vertexCount, stride, indices, key, derived.constants);
}

// DrawQueues holds the device lock for these scene-only fast paths.
static AlphaSprites alphaSprites;

void RendererCore_SetAlphaSprites(AlphaSprites draw) {
  alphaSprites = draw;
}

bool RenderDevice::DrawAlphaSprites(const SpriteSource* sprites, UINT count) {
  // RendererDX12's (it casts `fast` to its device): native renderers have extensions too, for world callbacks.
  if (!extensions || native || !alphaSprites || m_lost || Target() || state.textureStage[1][D3DTSS_COLOROP] != D3DTOP_DISABLE)
    return false;
  const auto& derived = Pipeline(false);
  if (!alphaSprites(fast, sprites, count, derived.key, derived.constants)) return false;
  CountDraw(count * 4, count * 2);
  CountDraw(count * 4, count * 2);
  return true;
}

bool RenderDevice::DrawSprites(const SpriteQuad* quads, UINT count) {
  if (m_lost || Target() || state.textureStage[1][D3DTSS_COLOROP] != D3DTOP_DISABLE) return false;
  const auto& derived = Pipeline(false);
  if (!fast->Sprites(quads, count, derived.key, derived.constants)) return false;
  if (native) NativeGameDraw(extensions);
  CountDraw(count * 4, count * 2);
  return true;
}

const RenderDevice::DerivedState& RenderDevice::Pipeline(bool lightmapped) {
  GpuResource* output = Target();
  const bool textureTarget = output != nullptr;
  const GpuResource scene{width, height};
  const GpuResource& target = output ? *output : scene;
  DerivedState& derived = m_derived;
  if (!m_optimized || derived.version != state.version || derived.target != output || derived.lightmapped != lightmapped ||
      derived.targetWidth != target.width || derived.targetHeight != target.height) {
    derived.version = state.version;
    derived.target = output;
    derived.targetWidth = target.width;
    derived.targetHeight = target.height;
    derived.lightmapped = lightmapped;
    DeriveState(derived, target, textureTarget, lightmapped);
  }
  return derived;
}

void RenderDevice::DeriveState(DerivedState& derived, const GpuResource& target, bool textureTarget, bool lightmapped) {
  const DWORD* rs = state.render;
  std::uint32_t key = (rs[D3DRS_CULLMODE] & 3) << keyCullShift;
  if (rs[D3DRS_ALPHABLENDENABLE]) {
    key |= keyBlend | ((rs[D3DRS_SRCBLEND] & 15) << keySrcShift) | ((rs[D3DRS_DESTBLEND] & 15) << keyDstShift) | ((rs[D3DRS_BLENDOP] & 7) << keyOpShift);
  }
  if (!textureTarget && rs[D3DRS_ZENABLE]) {
    key |= keyZEnable | ((rs[D3DRS_ZFUNC] & 15) << keyZFuncShift);
    if (rs[D3DRS_ZWRITEENABLE]) {
      key |= keyZWrite;
    }
  }
  if (lightmapped) key |= keyLightmapped;
  if (textureTarget) key |= keyTextureTarget;
  derived.key = key;

  DrawConstants& constants = derived.constants;
  constants.targetWidth = float(target.width);
  constants.targetHeight = float(target.height);
  for (UINT stage = 0; stage < 2; ++stage) {
    const DWORD* ts = state.textureStage[stage];
    const DWORD* ss = state.sampler[stage];
    constants.stage[stage][0] = ts[D3DTSS_COLOROP];
    constants.stage[stage][1] = ts[D3DTSS_COLORARG1];
    constants.stage[stage][2] = ts[D3DTSS_COLORARG2];
    constants.stage[stage][3] = ts[D3DTSS_ALPHAOP];
    constants.stage[stage][4] = ts[D3DTSS_ALPHAARG1];
    constants.stage[stage][5] = ts[D3DTSS_ALPHAARG2];
    const bool linearFilter = ss[D3DSAMP_MAGFILTER] >= D3DTEXF_LINEAR || ss[D3DSAMP_MINFILTER] >= D3DTEXF_LINEAR;
    constants.address[stage] = (ss[D3DSAMP_ADDRESSU] & 0xFF) | (linearFilter ? 0x100u : 0u);
    constants.coordinate[stage] = lightmapped ? (ts[D3DTSS_TEXCOORDINDEX] & 1) : 0;
  }
  constants.alphaTest = rs[D3DRS_ALPHATESTENABLE] ? 1 : 0;
  constants.alphaFunction = rs[D3DRS_ALPHAFUNC];
  constants.alphaReference = rs[D3DRS_ALPHAREF] & 0xFF;
  constants.fog = ((rs[D3DRS_FOGENABLE] && rs[D3DRS_FOGTABLEMODE] == D3DFOG_NONE) ? 1u : 0u) | (rs[D3DRS_SPECULARENABLE] ? 2u : 0u);
  constants.fogColor = rs[D3DRS_FOGCOLOR];
  constants.textureFactor = rs[D3DRS_TEXTUREFACTOR];
}

// NativeWorld.cpp: the queues' world callbacks for a driver that offers them, else null.
RenderExtensions* MakeNativeWorldExtensions(RenderDevice& owner, NativeDevice* driver);
void ForgetNativeWorld(RenderDevice& owner);

namespace {
  class NativeRenderer final : public RenderDevice {
  public:
    explicit NativeRenderer(NativeDevice* driver) : m_driver(driver) { native = driver; }
    ~NativeRenderer() override {
      ForgetNativeWorld(*this);
      m_driver.reset();
    }
    HRESULT Initialize(HWND handle, UINT w, UINT h, const char* display, bool uncapped) override {
      window = handle;
      width = w;
      height = h;
      m_uncapped = uncapped;
      native->fastEnabled = fastEnabled;
      const HRESULT result = native->Initialize(handle, w, h, display, uncapped);
      if (SUCCEEDED(result)) {
        fast = native->fast;
        m_world.reset(MakeNativeWorldExtensions(*this, native));
        extensions = m_world.get();
      }
      return result;
    }
    HRESULT Resize(UINT w, UINT h) override {
      auto lock = HoldLock();
      if (!w || !h) return E_INVALIDARG;
      const HRESULT result = native->Resize(w, h);
      if (SUCCEEDED(result)) {
        width = w;
        height = h;
      }
      return result;
    }
    HRESULT Present() override {
      auto lock = HoldLock();
      return native->Present(m_uncapped);
    }
    void Clear(bool color, bool depth, DWORD argb) override {
      auto lock = HoldLock();
      native->Clear(m_target, color, depth, argb);
    }
    GpuResource* Target() override { return m_target; }
    void SetRenderTarget(GpuResource* target) override {
      auto lock = HoldLock();
      m_target = target;
    }
    void SubmitDraw(D3D_PRIMITIVE_TOPOLOGY topology, UINT count, const void* vertices, UINT vertexCount, UINT stride,
                    const std::uint16_t* indices, std::uint32_t key, const DrawConstants& constants) override {
      NativeGameDraw(extensions);
      native->Draw(m_target, topology, count, vertices, vertexCount, stride, indices, key, constants, state.textures[0], state.textures[1]);
    }
    void Blit(GpuResource& source, const RECT& from, const RECT& to) override {
      auto lock = HoldLock();
      native->Blit(source, from, to);
    }
    GpuResource* AllocateTexture(UINT w, UINT h, bool target) override {
      auto lock = HoldLock();
      auto texture = std::make_unique<GpuResource>();
      texture->width = w;
      texture->height = h;
      if (!native->CreateTexture(*texture, target)) return nullptr;
      TextureCreated(w, h);
      return texture.release();
    }
    void RetireTexture(const void*, GpuResource* texture) override {
      auto lock = HoldLock();
      if (texture == m_target) m_target = nullptr;
      for (auto& bound : state.textures) if (bound == texture) bound = nullptr;
      TextureRetired(texture->width, texture->height);
      native->ReleaseTexture(*texture);
      delete texture;
    }
    void UploadTexture(GpuResource& texture, const std::uint32_t* pixels, UINT pitch, UINT x, UINT y, UINT w, UINT h) override {
      auto lock = HoldLock();
      if (w && h) {
        CountUpload(w, h);
        native->UploadTexture(texture, pixels, pitch, x, y, w, h);
      }
    }
    std::vector<std::uint32_t> ReadScene() override {
      auto lock = HoldLock();
      return native->ReadScene();
    }
    void WriteScene(const std::uint32_t* pixels) override {
      auto lock = HoldLock();
      native->WriteScene(pixels);
    }
  private:
    std::unique_ptr<RenderExtensions, decltype(&DeleteNativeWorld)> m_world{nullptr, DeleteNativeWorld};
    std::unique_ptr<NativeDevice> m_driver;
    GpuResource* m_target = nullptr;
    bool m_uncapped = false;
  };
}

RenderDevice* WrapNativeDevice(NativeDevice* driver) {
  return new NativeRenderer(driver);
}
