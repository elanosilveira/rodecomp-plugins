#include "DeviceDX12.h"
#include "RendererCoreApi.h"
#include "../RendererCore/Texture.h"
#include "../RendererCore/FrameStats.h"

#include <d3dcompiler.h>

#include <dxgi1_5.h>

#include <algorithm>
#include <atomic>
#include <cstddef>
#include <cstdio>
#include <cstring>
#include <iterator>
#include <type_traits>
#include <xmmintrin.h>

#pragma comment(lib, "d3d12.lib")
#pragma comment(lib, "dxgi.lib")
#pragma comment(lib, "d3dcompiler.lib")

namespace {
  constexpr unsigned spriteFilter = 1, worldFilter = 2;
  std::atomic<unsigned> magnification{0};
  std::atomic<SpriteScaler> spriteScaler{SpriteScaler::Sharp};
}

void RendererDX12_SetSpriteScaler(SpriteScaler scaler) {
  spriteScaler.store(scaler, std::memory_order_relaxed);
}

void RendererDX12_SetMagnification(bool sprites, bool world) {
  magnification.store((sprites ? spriteFilter : 0u) | (world ? worldFilter : 0u), std::memory_order_relaxed);
}

namespace {
  bool Diagnostics(unsigned flag = DiagActive) {
    return (diagFlagsDX12.load(std::memory_order_relaxed) & flag) != 0;
  }

  void NameObject(ID3D12Object* object, const wchar_t* role, UINT index = 0, UINT w = 0, UINT h = 0) {
    if (!object || !Diagnostics()) return;
    wchar_t text[128];
    swprintf_s(text, L"%s[%u] %ux%u @%p", role, index, w, h, static_cast<void*>(object));
    object->SetName(text);
  }

  // Scope only active work, never idle frame gaps or an idle worker waiting for new commands.
  struct DiagnosticWork {
    const char* stage;
    explicit DiagnosticWork(const char* name, UINT code = 0, UINT64 value = 0) : stage(Diagnostics() ? name : nullptr) {
      if (stage) DiagStageDX12(stage, code, value);
    }
    ~DiagnosticWork() { if (stage) DiagStageDX12("WorkEnd"); }
  };

  void TrackTexture(const char* event, const DX12Texture& texture, UINT64 fence) {
    if (!Diagnostics(DiagResources) || !texture.resource) return;
    const UINT id = UINT(uintptr_t(texture.resource.Get()));
    DiagStageDX12(event, id, fence);
    DiagStageDX12("Resource:SRV/RTV", id, (UINT64(texture.srv) << 32) | texture.rtv);
  }

  constexpr DXGI_FORMAT colorFormat = DXGI_FORMAT_B8G8R8A8_UNORM;
  constexpr DXGI_FORMAT depthFormat = DXGI_FORMAT_D32_FLOAT_S8X24_UINT;
  constexpr UINT cpuSrvCapacity = 16384;
  constexpr UINT kReserveSize = 32;  // text balloons over characters
  constexpr std::size_t kReserveCount = 4096;  // 16 MB; a hundred monsters casting at once need about 3000
  bool IsReserveTexture(const DX12Texture& texture) {
    return texture.width == kReserveSize && texture.height == kReserveSize && texture.rtv == UINT(-1);
  }
  constexpr UINT rtvCapacity = 1024;
  constexpr UINT gpuSrvPerFrame = 8192;
  constexpr UINT64 uploadPageSize = 4u << 20;
  // The shader-visible heap: first a persistent mirror of the CPU srv heap (texture N's view at index N, written when
  // the view is created, so a texture's index is stable for its life and needs no copy per frame), then one transient
  // block of gpuSrvPerFrame per frame slot for the legacy two-texture tables, reused once the slot's fence passes.
  constexpr UINT transientSrvBase = cpuSrvCapacity;
  constexpr UINT gpuSrvCapacity = transientSrvBase + gpuSrvPerFrame * DeviceDX12::FrameCount;

  // FAST: the draw's two texture indices in b1 (instanced sprites carry theirs per instance) and the whole
  // shader-visible heap as a texture array in space1, indexed by the textures' persistent srv indices (bindless).
  // The pixel logic (Shade) is the same for every variant.
  constexpr UINT fastTableSize = 40960;  // == gpuSrvCapacity, checked below
  const char shaderSource[] = R"(
cbuffer DrawConstants : register(b0) {
  float2 targetSize; uint2 stage0a;
  uint4 stage0b;
  uint4 stage1a;
  uint4 stage1b;
  uint4 misc0;
  uint4 misc1;
};
#ifdef FAST
cbuffer TextureIndices : register(b1) {
  uint2 drawTextures;
};
Texture2D frameTextures[40960] : register(t0, space1);
#define TEXTURE_ARG uint
#define TEXTURE(t) frameTextures[NonUniformResourceIndex(t)]
#else
Texture2D texture0 : register(t0);
Texture2D texture1 : register(t1);
#define TEXTURE_ARG Texture2D
#define TEXTURE(t) t
#endif
SamplerState pointWrap : register(s0);
SamplerState pointClamp : register(s1);
SamplerState pointBorder : register(s2);
SamplerState linearWrap : register(s3);
SamplerState linearClamp : register(s4);
SamplerState linearBorder : register(s5);

struct PSIn {
  float4 position : SV_Position;
  float4 diffuse : COLOR0;
  float4 specular : COLOR1;
  float2 uv0 : TEXCOORD0;
  float2 uv1 : TEXCOORD1;
#ifdef FAST
  nointerpolation uint2 textures : TEXINDEX;
#endif
};

// A pretransformed D3D9 vertex (x, y in pixels, z, rhw) to D3D12 clip space.
float4 ClipPosition(float4 position) {
  // D3D9 pixel centers sit on integer coordinates, D3D12's on half-integers.
  float x = (position.x + 0.5) / targetSize.x * 2.0 - 1.0;
  float y = 1.0 - (position.y + 0.5) / targetSize.y * 2.0;
  float w = position.w > 0.0 ? 1.0 / position.w : 1.0;
  return float4(x * w, y * w, position.z * w, w);
}

#if defined(BILLBOARD)
// Particle and actor strips share depth and fog within each row. Expand two diagonal corners in strip order.
PSIn VSMain(float4 a : POSITION0, float4 b : POSITION1, float4 da : COLOR0, float4 sa : COLOR1,
            float4 db : COLOR2, float4 sb : COLOR3, float2 ta : TEXCOORD0, float2 tb : TEXCOORD1,
            uint2 textures : TEXINDEX, uint corner : SV_VertexID) {
  PSIn output;
  bool right = (corner & 1) != 0, bottom = corner >= 2;
  output.position = ClipPosition(float4(right ? b.x : a.x, bottom ? b.yzw : a.yzw));
  output.diffuse = bottom ? db : da;
  output.specular = bottom ? sb : sa;
  output.uv0 = float2(right ? tb.x : ta.x, bottom ? tb.y : ta.y);
  output.uv1 = output.uv0;
  output.textures = textures;
  return output;
}
#elif defined(SPRITE)
// One instance per quad: its four pretransformed corners (triangle strip order) and its texture slots.
struct VSIn {
  float4 p0 : POSITION0; float4 p1 : POSITION1; float4 p2 : POSITION2; float4 p3 : POSITION3;
  float4 d0 : COLOR0; float4 s0 : COLOR1; float4 d1 : COLOR2; float4 s1 : COLOR3;
  float4 d2 : COLOR4; float4 s2 : COLOR5; float4 d3 : COLOR6; float4 s3 : COLOR7;
  float2 t0 : TEXCOORD0; float2 t1 : TEXCOORD1; float2 t2 : TEXCOORD2; float2 t3 : TEXCOORD3;
  uint2 textures : TEXINDEX;
  uint corner : SV_VertexID;
};

PSIn VSMain(VSIn input) {
  PSIn output;
  uint c = input.corner;
  float4 p = c == 0 ? input.p0 : c == 1 ? input.p1 : c == 2 ? input.p2 : input.p3;
  output.position = ClipPosition(p);
  output.diffuse = c == 0 ? input.d0 : c == 1 ? input.d1 : c == 2 ? input.d2 : input.d3;
  output.specular = c == 0 ? input.s0 : c == 1 ? input.s1 : c == 2 ? input.s2 : input.s3;
  output.uv0 = c == 0 ? input.t0 : c == 1 ? input.t1 : c == 2 ? input.t2 : input.t3;
  output.uv1 = output.uv0;
  output.textures = input.textures;
  return output;
}
#else
struct VSIn {
  float4 position : POSITION;
  float4 diffuse : COLOR0;
  float4 specular : COLOR1;
  float2 uv0 : TEXCOORD0;
#ifdef LIGHTMAPPED
  float2 uv1 : TEXCOORD1;
#endif
};

PSIn VSMain(VSIn input) {
  PSIn output;
  output.position = ClipPosition(input.position);
  output.diffuse = input.diffuse;
  output.specular = input.specular;
  output.uv0 = input.uv0;
#ifdef LIGHTMAPPED
  output.uv1 = input.uv1;
#else
  output.uv1 = input.uv0;
#endif
#ifdef FAST
  output.textures = drawTextures;
#endif
  return output;
}
#endif

float4 SampleStage(TEXTURE_ARG source, uint address, float2 uv) {
  uint mode = address & 0xFF;
  bool linearFilter = (address & 0x100) != 0;
  if (mode == 3) return linearFilter ? TEXTURE(source).Sample(linearClamp, uv) : TEXTURE(source).Sample(pointClamp, uv);
  if (mode == 4) return linearFilter ? TEXTURE(source).Sample(linearBorder, uv) : TEXTURE(source).Sample(pointBorder, uv);
  return linearFilter ? TEXTURE(source).Sample(linearWrap, uv) : TEXTURE(source).Sample(pointWrap, uv);
}

// Explicit LOD inside the footprint-dependent branch. Preserve wrap, clamp and transparent border.
float4 Tap(TEXTURE_ARG source, uint mode, float2 uv) {
  if (mode == 3) return TEXTURE(source).SampleLevel(linearClamp, uv, 0);
  if (mode == 4) return TEXTURE(source).SampleLevel(linearBorder, uv, 0);
  return TEXTURE(source).SampleLevel(linearWrap, uv, 0);
}

float4 Associated(float4 c) { return float4(c.rgb * c.a, c.a); }

float4 Magnify(TEXTURE_ARG source, TEXTURE_ARG scaled, uint address, float2 uv) {
  uint filterId = address >> 16;
  [branch] if (!filterId) return SampleStage(source, address, uv);
  uint w, h;
  TEXTURE(source).GetDimensions(w, h);
  float2 size = float2(w, h);
  float2 dx = ddx(uv) * size, dy = ddy(uv) * size;
  float footprint = max(dot(dx, dx), dot(dy, dy));
  // Fade into the game's own sampler near 1:1, without sampling it at high magnification.
  float amount = 1 - smoothstep(0.444444, 1.0, footprint);
  float4 nativeColor = 0;
  [branch] if (amount < 1) {
    // Game resources have one mip; explicit LOD avoids undefined derivatives in divergent quads.
    uint m = address & 255;
    if (address & 256) nativeColor = Tap(source, m, uv);
    else if (m == 3) nativeColor = TEXTURE(source).SampleLevel(pointClamp, uv, 0);
    else if (m == 4) nativeColor = TEXTURE(source).SampleLevel(pointBorder, uv, 0);
    else nativeColor = TEXTURE(source).SampleLevel(pointWrap, uv, 0);
    if (amount == 0) return nativeColor;
  }
  uint mode = address & 255;
  // Sprite draws have a spare second slot. An uncached page repeats the original slot.
  [branch] if (filterId == 3) {
    uint sw, sh;
    TEXTURE(scaled).GetDimensions(sw, sh);
    if (sw == w * 3 && sh == h * 3) return lerp(nativeColor, Tap(scaled, mode, uv), amount);
    filterId = 1;
  }
  float2 p = uv * size - 0.5, f = frac(p), stepUV = 1 / size;
  float2 a = (floor(p) + 0.5) * stepUV, b = a + stepUV;
  float4 result;
  [branch] if (filterId == 1) {
    // Sharp bilinear: restrict each pixel transition to one screen pixel. Interpolate coverage
    // separately so invisible palette entries cannot colour a silhouette.
    float2 t = saturate((f - 0.5) / max(abs(dx) + abs(dy), 0.00001) + 0.5);
    float4 top = lerp(Associated(Tap(source, mode, a)), Associated(Tap(source, mode, float2(b.x,a.y))), t.x);
    float4 bottom = lerp(Associated(Tap(source, mode, float2(a.x,b.y))), Associated(Tap(source, mode, b)), t.x);
    result = lerp(top, bottom, t.y);
    result.rgb /= max(result.a, 0.00001);
  } else {
    // Catmull-Rom: combine the two positive central weights per axis in hardware (9 taps, not 16).
    float2 lo = -0.5 * f * (1-f) * (1-f), hi = -0.5 * f * f * (1-f);
    float2 mid = 1 - lo - hi;
    float2 right = f * (0.5 + f * (2 - 1.5*f));
    float2 x0 = a - stepUV, x1 = a + stepUV * right / mid, x2 = b + stepUV;
    float4 row0 = lo.x*Tap(source,mode,x0) + mid.x*Tap(source,mode,float2(x1.x,x0.y)) + hi.x*Tap(source,mode,float2(x2.x,x0.y));
    float4 row1 = lo.x*Tap(source,mode,float2(x0.x,x1.y)) + mid.x*Tap(source,mode,x1) + hi.x*Tap(source,mode,float2(x2.x,x1.y));
    float4 row2 = lo.x*Tap(source,mode,float2(x0.x,x2.y)) + mid.x*Tap(source,mode,float2(x1.x,x2.y)) + hi.x*Tap(source,mode,x2);
    result = saturate(lo.y*row0 + mid.y*row1 + hi.y*row2);
  }
  return lerp(nativeColor, result, amount);
}

float4 Unpack(uint c) {
  return float4((c >> 16) & 0xFF, (c >> 8) & 0xFF, c & 0xFF, c >> 24) / 255.0;
}

float4 Argument(uint arg, float4 diffuse, float4 current, float4 tex, float4 factor, float4 specular) {
  uint source = arg & 0xF;
  float4 v = current;
  if (source == 0) v = diffuse;
  else if (source == 2) v = tex;
  else if (source == 3) v = factor;
  else if (source == 4) v = specular;
  if (arg & 0x10) v = 1.0 - v;
  if (arg & 0x20) v = v.aaaa;
  return v;
}

float4 Operation(uint op, float4 a1, float4 a2, float4 diffuse, float4 current, float4 tex, float4 factor) {
  float4 r = a1;
  if (op == 3) r = a2;
  else if (op == 4) r = a1 * a2;
  else if (op == 5) r = a1 * a2 * 2.0;
  else if (op == 6) r = a1 * a2 * 4.0;
  else if (op == 7) r = a1 + a2;
  else if (op == 8) r = a1 + a2 - 0.5;
  else if (op == 9) r = (a1 + a2 - 0.5) * 2.0;
  else if (op == 10) r = a1 - a2;
  else if (op == 11) r = a1 + a2 - a1 * a2;
  else if (op == 12) r = lerp(a2, a1, diffuse.a);
  else if (op == 13) r = lerp(a2, a1, tex.a);
  else if (op == 14) r = lerp(a2, a1, factor.a);
  else if (op == 15) r = a1 + a2 * (1.0 - tex.a);
  else if (op == 16) r = lerp(a2, a1, current.a);
  else if (op == 18) r = a1 + a1.a * a2;          // MODULATEALPHA_ADDCOLOR
  else if (op == 19) r = a1 * a2 + a1.a;          // MODULATECOLOR_ADDALPHA
  else if (op == 20) r = a1 + (1.0 - a1.a) * a2;  // MODULATEINVALPHA_ADDCOLOR
  else if (op == 21) r = (1.0 - a1) * a2 + a1.a;  // MODULATEINVCOLOR_ADDALPHA
  else if (op == 24) r = saturate(dot(a1.rgb - 0.5, a2.rgb - 0.5) * 4.0);  // DOTPRODUCT3
  return saturate(r);
}

float4 Stage(uint colorOp, uint colorArg1, uint colorArg2, uint alphaOp, uint alphaArg1, uint alphaArg2, float4 tex, float4 diffuse,
             float4 current, float4 factor, float4 specular) {
  float4 c1 = Argument(colorArg1, diffuse, current, tex, factor, specular);
  float4 c2 = Argument(colorArg2, diffuse, current, tex, factor, specular);
  float3 rgb = Operation(colorOp, c1, c2, diffuse, current, tex, factor).rgb;
  float a = current.a;
  if (alphaOp > 1) {
    float4 x1 = Argument(alphaArg1, diffuse, current, tex, factor, specular);
    float4 x2 = Argument(alphaArg2, diffuse, current, tex, factor, specular);
    a = Operation(alphaOp, x1.aaaa, x2.aaaa, diffuse, current, tex, factor).a;
  }
  return float4(rgb, a);
}

bool AlphaPasses(uint func, uint value, uint reference) {
  if (func == 1) return false;
  if (func == 2) return value < reference;
  if (func == 3) return value == reference;
  if (func == 4) return value <= reference;
  if (func == 5) return value > reference;
  if (func == 6) return value != reference;
  if (func == 7) return value >= reference;
  return true;
}

float4 Shade(PSIn input, TEXTURE_ARG first, TEXTURE_ARG second) {
  float4 factor = Unpack(misc1.w);
  float4 current = input.diffuse;
  if (stage0a.x > 1) {
    float4 tex0 = Magnify(first, second, stage1b.z, misc0.x == 1 ? input.uv1 : input.uv0);
    // Uniform branches bypass the general DX9 operation interpreter for the game's
    // common texture * diffuse and unmodified texture passes.
    [branch] if (all(stage0a == uint2(4, 2)) && all(stage0b == uint4(0, 4, 2, 0)))
      current = saturate(tex0 * input.diffuse);
    else if (stage0a.x == 2 && stage0a.y == 2 && stage0b.y == 2 && stage0b.z == 2)
      current = tex0;
    else
      current = Stage(stage0a.x, stage0a.y, stage0b.x, stage0b.y, stage0b.z, stage0b.w, tex0, input.diffuse, input.diffuse, factor, input.specular);
    if (stage1a.x > 1) {
      float4 tex1 = SampleStage(second, stage1b.w, misc0.y == 1 ? input.uv1 : input.uv0);
      [branch] if (all(stage1a == uint4(18, 2, 1, 1)))
        current.rgb = saturate(tex1.rgb + tex1.a * current.rgb);
      else
        current = Stage(stage1a.x, stage1a.y, stage1a.z, stage1a.w, stage1b.x, stage1b.y, tex1, input.diffuse, current, factor, input.specular);
    }
  }
  if (misc0.z != 0 && !AlphaPasses(misc0.w, (uint)round(saturate(current.a) * 255.0), misc1.x)) discard;
  if (misc1.y & 2) current.rgb = saturate(current.rgb + input.specular.rgb);
  if (misc1.y & 1) current.rgb = lerp(Unpack(misc1.z).rgb, current.rgb, input.specular.a);
  return current;
}

float4 PSMain(PSIn input) : SV_Target {
#ifdef FAST
  return Shade(input, input.textures.x, input.textures.y);
#else
  return Shade(input, texture0, texture1);
#endif
}
)";

  D3D12_RESOURCE_BARRIER TransitionBarrier(ID3D12Resource* resource, D3D12_RESOURCE_STATES before, D3D12_RESOURCE_STATES after) {
    D3D12_RESOURCE_BARRIER barrier = {};
    barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    barrier.Transition.pResource = resource;
    barrier.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
    barrier.Transition.StateBefore = before;
    barrier.Transition.StateAfter = after;
    return barrier;
  }

  D3D12_RESOURCE_DESC TextureDesc(UINT width, UINT height, DXGI_FORMAT format, D3D12_RESOURCE_FLAGS flags) {
    D3D12_RESOURCE_DESC desc = {};
    desc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    desc.Width = width;
    desc.Height = height;
    desc.DepthOrArraySize = 1;
    desc.MipLevels = 1;
    desc.Format = format;
    desc.SampleDesc.Count = 1;
    desc.Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN;
    desc.Flags = flags;
    return desc;
  }

  D3D12_RESOURCE_DESC BufferDesc(UINT64 size) {
    D3D12_RESOURCE_DESC desc = {};
    desc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    desc.Width = size;
    desc.Height = 1;
    desc.DepthOrArraySize = 1;
    desc.MipLevels = 1;
    desc.SampleDesc.Count = 1;
    desc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    return desc;
  }

  D3D12_HEAP_PROPERTIES HeapProperties(D3D12_HEAP_TYPE type) {
    D3D12_HEAP_PROPERTIES properties = {};
    properties.Type = type;
    return properties;
  }

  HRESULT Compile(const char* entry, const char* target, const D3D_SHADER_MACRO* defines, ComPtr<ID3DBlob>& output,
                  const char* source = shaderSource, std::size_t size = sizeof(shaderSource) - 1) {
    ComPtr<ID3DBlob> errors;
    HRESULT result = D3DCompile(source, size, "DeviceDX12", defines, nullptr, entry, target, D3DCOMPILE_OPTIMIZATION_LEVEL3, 0,
                                &output, &errors);
    if (errors) {
      OutputDebugStringA(static_cast<const char*>(errors->GetBufferPointer()));
      if (FAILED(result)) LogDX12("RendererDX12: shader %s (%s) failed: %s", entry, target, static_cast<const char*>(errors->GetBufferPointer()));
    }
    return result;
  }

  // s0-s5: {point, linear} x {wrap, clamp, border}; the shader picks one from DrawConstants::address.
  void StaticSamplers(D3D12_STATIC_SAMPLER_DESC (&samplers)[6]) {
    const D3D12_TEXTURE_ADDRESS_MODE modes[3] = {D3D12_TEXTURE_ADDRESS_MODE_WRAP, D3D12_TEXTURE_ADDRESS_MODE_CLAMP,
                                                 D3D12_TEXTURE_ADDRESS_MODE_BORDER};
    for (UINT i = 0; i < 6; ++i) {
      D3D12_STATIC_SAMPLER_DESC& s = samplers[i];
      s = {};
      s.Filter = i < 3 ? D3D12_FILTER_MIN_MAG_MIP_POINT : D3D12_FILTER_MIN_MAG_MIP_LINEAR;
      s.AddressU = s.AddressV = s.AddressW = modes[i % 3];
      s.MaxAnisotropy = 1;
      s.ComparisonFunc = D3D12_COMPARISON_FUNC_NEVER;
      s.BorderColor = D3D12_STATIC_BORDER_COLOR_OPAQUE_BLACK;
      s.MaxLOD = D3D12_FLOAT32_MAX;
      s.ShaderRegister = i;
      s.ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
    }
  }

  HRESULT CreateRoot(ID3D12Device* device, const D3D12_ROOT_SIGNATURE_DESC& desc, ComPtr<ID3D12RootSignature>& output) {
    ComPtr<ID3DBlob> serialized;
    ComPtr<ID3DBlob> errors;
    HRESULT hr = D3D12SerializeRootSignature(&desc, D3D_ROOT_SIGNATURE_VERSION_1, &serialized, &errors);
    if (FAILED(hr)) {
      if (errors) LogDX12("RendererDX12: root signature: %s", static_cast<const char*>(errors->GetBufferPointer()));
      return hr;
    }
    return device->CreateRootSignature(0, serialized->GetBufferPointer(), serialized->GetBufferSize(), IID_PPV_ARGS(&output));
  }

  constexpr UINT kSpriteStride = 136;
  // One sprite instance (the SPRITE vertex shader's VSIn).
  struct SpriteInstance {
    SpriteQuad::Vertex vertices[4];
    std::uint32_t textures[2];
  };
  static_assert(sizeof(SpriteInstance) == kSpriteStride);
  struct BillboardInstance { SpriteQuad::Vertex top, bottom; UINT texture, white; };
  static_assert(sizeof(BillboardInstance) == 72);

  // A sprite's four vertices and texture, from a gathered quad or read in place from the frame.
  const SpriteQuad::Vertex* SpriteVertices(const SpriteQuad& quad) { return quad.vertices; }
  const SpriteQuad::Vertex* SpriteVertices(const SpriteSource& source) { return source.vertices; }
  GpuResource* SpriteTexture(const SpriteQuad& quad) { return quad.texture; }
  GpuResource* SpriteTexture(const SpriteSource& source) { return source.texture; }

  bool Billboard(const SpriteQuad::Vertex* v) {
    const auto row = [](const auto& a, const auto& b) {
      return a.y == b.y && a.z == b.z && a.rhw == b.rhw && a.diffuse == b.diffuse && a.specular == b.specular && a.v == b.v;
    };
    return v[0].x == v[2].x && v[1].x == v[3].x && v[0].u == v[2].u && v[1].u == v[3].u &&
           row(v[0], v[1]) && row(v[2], v[3]);
  }

  D3D12_BLEND ColorBlend(std::uint32_t blend, bool source, bool textureTarget) {
    blend = OpaqueBlend(blend, textureTarget);
    switch (blend) {
      case D3DBLEND_BOTHSRCALPHA:
        return source ? D3D12_BLEND_SRC_ALPHA : D3D12_BLEND_INV_SRC_ALPHA;
      case D3DBLEND_BOTHINVSRCALPHA:
        return source ? D3D12_BLEND_INV_SRC_ALPHA : D3D12_BLEND_SRC_ALPHA;
      case 0:
        return source ? D3D12_BLEND_ONE : D3D12_BLEND_ZERO;
      default:
        return static_cast<D3D12_BLEND>(blend);  // D3DBLEND 1-11, 14, 15 share D3D12_BLEND values
    }
  }

  D3D12_BLEND AlphaBlend(D3D12_BLEND blend) {
    switch (blend) {
      case D3D12_BLEND_SRC_COLOR:
        return D3D12_BLEND_SRC_ALPHA;
      case D3D12_BLEND_INV_SRC_COLOR:
        return D3D12_BLEND_INV_SRC_ALPHA;
      case D3D12_BLEND_DEST_COLOR:
        return D3D12_BLEND_DEST_ALPHA;
      case D3D12_BLEND_INV_DEST_COLOR:
        return D3D12_BLEND_INV_DEST_ALPHA;
      default:
        return blend;
    }
  }

  // The commands DeviceDX12 records, as plain data (DeviceDX12::Record): each starts with its OpType and takes a
  // multiple of 8 bytes in a chunk. Resources are referenced raw: everything they name lives until the frame's GPU
  // work is finished, long after the list is closed.
  enum class OpType : std::uint32_t {
    Barrier, BindRoot, Table, Pipeline, Constants, Topology, VertexBuffer, IndexBuffer, Draw, DrawIndexed, Targets, Viewport,
    ClearColor, ClearDepth, Query, Resolve, CopyResource, CopyRegion, CopyDescriptors,
    DrawInstances, TextureIndices,
    Count
  };
  struct OpBarrier { OpType type = OpType::Barrier; D3D12_RESOURCE_BARRIER barrier; };
  struct OpBindRoot { OpType type = OpType::BindRoot; ID3D12DescriptorHeap* heap; ID3D12RootSignature* root; };
  struct OpTable { OpType type = OpType::Table; UINT index = 1; D3D12_GPU_DESCRIPTOR_HANDLE table; };
  // FastDraw: an instanced sprite draw.
  struct OpDrawInstances { OpType type = OpType::DrawInstances; UINT vertices; UINT instances; UINT firstInstance; };
  struct OpTextureIndices { OpType type; UINT first, second; };
  struct OpPipeline { OpType type = OpType::Pipeline; ID3D12PipelineState* pipeline; };
  struct OpConstants { OpType type = OpType::Constants; std::uint32_t values[24]; };
  struct OpTopology { OpType type = OpType::Topology; D3D_PRIMITIVE_TOPOLOGY topology; };
  struct OpVertexBuffer { OpType type = OpType::VertexBuffer; D3D12_VERTEX_BUFFER_VIEW view; };
  struct OpIndexBuffer { OpType type = OpType::IndexBuffer; D3D12_INDEX_BUFFER_VIEW view; };
  struct OpDraw { OpType type = OpType::Draw; UINT count; UINT first; };
  struct OpDrawIndexed { OpType type = OpType::DrawIndexed; UINT count; UINT firstIndex; INT baseVertex; };
  struct OpTargets { OpType type = OpType::Targets; BOOL depth; D3D12_CPU_DESCRIPTOR_HANDLE rtv; D3D12_CPU_DESCRIPTOR_HANDLE dsv; };
  struct OpViewport { OpType type = OpType::Viewport; UINT width; UINT height; };
  struct OpClearColor { OpType type = OpType::ClearColor; float rgba[4]; D3D12_CPU_DESCRIPTOR_HANDLE rtv; };
  struct OpClearDepth { OpType type = OpType::ClearDepth; D3D12_CPU_DESCRIPTOR_HANDLE dsv; };
  struct OpQuery { OpType type = OpType::Query; UINT index; ID3D12QueryHeap* heap; };
  struct OpResolve { OpType type = OpType::Resolve; UINT first; UINT count; ID3D12QueryHeap* heap; ID3D12Resource* readback; UINT64 offset; };
  struct OpCopyResource { OpType type = OpType::CopyResource; ID3D12Resource* destination; ID3D12Resource* source; };
  struct OpCopyRegion {
    OpType type = OpType::CopyRegion;
    UINT x, y;
    BOOL hasBox;
    D3D12_BOX box;
    D3D12_TEXTURE_COPY_LOCATION destination;
    D3D12_TEXTURE_COPY_LOCATION source;
  };
  // Device-level, not a list command; with the draw that uses them so the main thread does not call the driver.
  struct OpCopyDescriptors {
    OpType type = OpType::CopyDescriptors;
    UINT count;
    UINT step;  // the heap's descriptor increment
    D3D12_CPU_DESCRIPTOR_HANDLE destination;
    D3D12_CPU_DESCRIPTOR_HANDLE sources[2];
  };

  template <class Op>
  constexpr std::size_t OpSize = (sizeof(Op) + 7) & ~std::size_t(7);

  // Records the op at `at` into `list`; its size.
  std::size_t Apply(ID3D12Device* device, ID3D12GraphicsCommandList* list, const std::uint8_t* at) {
    switch (*reinterpret_cast<const OpType*>(at)) {
      case OpType::Barrier:
        list->ResourceBarrier(1, &reinterpret_cast<const OpBarrier*>(at)->barrier);
        return OpSize<OpBarrier>;
      case OpType::BindRoot: {
        const auto& op = *reinterpret_cast<const OpBindRoot*>(at);
        ID3D12DescriptorHeap* heaps[] = {op.heap};
        list->SetDescriptorHeaps(1, heaps);
        list->SetGraphicsRootSignature(op.root);
        return OpSize<OpBindRoot>;
      }
      case OpType::Table: {
        const auto& op = *reinterpret_cast<const OpTable*>(at);
        if (Diagnostics()) DiagStageDX12("Runtime:Table", op.index, op.table.ptr);
        list->SetGraphicsRootDescriptorTable(op.index, op.table);
        return OpSize<OpTable>;
      }
      case OpType::DrawInstances: {
        const auto& op = *reinterpret_cast<const OpDrawInstances*>(at);
        list->DrawInstanced(op.vertices, op.instances, 0, op.firstInstance);
        return OpSize<OpDrawInstances>;
      }
      case OpType::Count:
        break;
      case OpType::Pipeline:
        list->SetPipelineState(reinterpret_cast<const OpPipeline*>(at)->pipeline);
        return OpSize<OpPipeline>;
      case OpType::Constants:
        list->SetGraphicsRoot32BitConstants(0, 24, reinterpret_cast<const OpConstants*>(at)->values, 0);
        return OpSize<OpConstants>;
      case OpType::Topology:
        list->IASetPrimitiveTopology(reinterpret_cast<const OpTopology*>(at)->topology);
        return OpSize<OpTopology>;
      case OpType::VertexBuffer:
        list->IASetVertexBuffers(0, 1, &reinterpret_cast<const OpVertexBuffer*>(at)->view);
        return OpSize<OpVertexBuffer>;
      case OpType::IndexBuffer:
        list->IASetIndexBuffer(&reinterpret_cast<const OpIndexBuffer*>(at)->view);
        return OpSize<OpIndexBuffer>;
      case OpType::TextureIndices: {
        const auto& op = *reinterpret_cast<const OpTextureIndices*>(at);
        const UINT indices[2] = {op.first, op.second};
        list->SetGraphicsRoot32BitConstants(2, 2, indices, 0);
        return OpSize<OpTextureIndices>;
      }
      case OpType::Draw: {
        const auto& op = *reinterpret_cast<const OpDraw*>(at);
        list->DrawInstanced(op.count, 1, op.first, 0);
        return OpSize<OpDraw>;
      }
      case OpType::DrawIndexed: {
        const auto& op = *reinterpret_cast<const OpDrawIndexed*>(at);
        list->DrawIndexedInstanced(op.count, 1, op.firstIndex, op.baseVertex, 0);
        return OpSize<OpDrawIndexed>;
      }
      case OpType::Targets: {
        const auto& op = *reinterpret_cast<const OpTargets*>(at);
        list->OMSetRenderTargets(1, &op.rtv, FALSE, op.depth ? &op.dsv : nullptr);
        return OpSize<OpTargets>;
      }
      case OpType::Viewport: {
        const auto& op = *reinterpret_cast<const OpViewport*>(at);
        const D3D12_VIEWPORT viewport = {0.0f, 0.0f, float(op.width), float(op.height), 0.0f, 1.0f};
        const D3D12_RECT scissor = {0, 0, LONG(op.width), LONG(op.height)};
        list->RSSetViewports(1, &viewport);
        list->RSSetScissorRects(1, &scissor);
        return OpSize<OpViewport>;
      }
      case OpType::ClearColor: {
        const auto& op = *reinterpret_cast<const OpClearColor*>(at);
        list->ClearRenderTargetView(op.rtv, op.rgba, 0, nullptr);
        return OpSize<OpClearColor>;
      }
      case OpType::ClearDepth:
        list->ClearDepthStencilView(reinterpret_cast<const OpClearDepth*>(at)->dsv, D3D12_CLEAR_FLAG_DEPTH | D3D12_CLEAR_FLAG_STENCIL, 1.0f, 0, 0,
                                    nullptr);
        return OpSize<OpClearDepth>;
      case OpType::Query: {
        const auto& op = *reinterpret_cast<const OpQuery*>(at);
        list->EndQuery(op.heap, D3D12_QUERY_TYPE_TIMESTAMP, op.index);
        return OpSize<OpQuery>;
      }
      case OpType::Resolve: {
        const auto& op = *reinterpret_cast<const OpResolve*>(at);
        list->ResolveQueryData(op.heap, D3D12_QUERY_TYPE_TIMESTAMP, op.first, op.count, op.readback, op.offset);
        return OpSize<OpResolve>;
      }
      case OpType::CopyResource: {
        const auto& op = *reinterpret_cast<const OpCopyResource*>(at);
        list->CopyResource(op.destination, op.source);
        return OpSize<OpCopyResource>;
      }
      case OpType::CopyRegion: {
        const auto& op = *reinterpret_cast<const OpCopyRegion*>(at);
        list->CopyTextureRegion(&op.destination, op.x, op.y, 0, &op.source, op.hasBox ? &op.box : nullptr);
        return OpSize<OpCopyRegion>;
      }
      case OpType::CopyDescriptors: {
        const auto& op = *reinterpret_cast<const OpCopyDescriptors*>(at);
        D3D12_CPU_DESCRIPTOR_HANDLE destination = op.destination;
        for (UINT i = 0; i < op.count; ++i) {
          device->CopyDescriptorsSimple(1, destination, op.sources[i], D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
          destination.ptr += op.step;
        }
        return OpSize<OpCopyDescriptors>;
      }
    }
    return std::size_t(-1);
  }

}

DeviceDX12::~DeviceDX12() {
  Close();
}

namespace {
  // The DXGI adapter with an output named displayDevice: the DX9 adapter list is per output, keyed by that name.
  ComPtr<IDXGIAdapter1> FindAdapter(IDXGIFactory4* factory, const char* displayDevice) {
    if (!displayDevice || !*displayDevice) return nullptr;
    wchar_t wanted[32];
    if (!MultiByteToWideChar(CP_ACP, 0, displayDevice, -1, wanted, 32)) return nullptr;
    ComPtr<IDXGIAdapter1> adapter;
    for (UINT a = 0; factory->EnumAdapters1(a, &adapter) != DXGI_ERROR_NOT_FOUND; ++a) {
      ComPtr<IDXGIOutput> output;
      for (UINT o = 0; adapter->EnumOutputs(o, &output) != DXGI_ERROR_NOT_FOUND; ++o) {
        DXGI_OUTPUT_DESC desc;
        if (SUCCEEDED(output->GetDesc(&desc)) && _wcsicmp(desc.DeviceName, wanted) == 0) return adapter;
      }
    }
    return nullptr;
  }
}

HRESULT DeviceDX12::InitializeDirect3D(const char* displayDevice) {
  const auto fail = [](const char* stage, HRESULT result) {
    DiagInitFailedDX12(stage, result);
    return result;
  };
  // RENDERERDX12_DEBUG=1: the D3D12 debug layer validates every call and reports why one fails (DebugView, debugger).
  if (char flag[4] = {}; GetEnvironmentVariableA("RENDERERDX12_DEBUG", flag, sizeof(flag)) && flag[0] == '1') {
    ComPtr<ID3D12Debug> debug;
    const HRESULT result = D3D12GetDebugInterface(IID_PPV_ARGS(&debug));
    DiagStageDX12("DebugLayer:interface", unsigned(result));
    if (SUCCEEDED(result)) {
      debug->EnableDebugLayer();
      ComPtr<ID3D12Debug1> advanced;
      if (SUCCEEDED(debug.As(&advanced))) {
        char option[2];
        if (GetEnvironmentVariableA("RENDERERDX12_GPUVALIDATION", option, 2) == 1 && option[0] == '1') {
          advanced->SetEnableGPUBasedValidation(TRUE);
          DiagStageDX12("GPUValidation:enabled");
        }
        if (GetEnvironmentVariableA("RENDERERDX12_SYNCVALIDATION", option, 2) == 1 && option[0] == '1') {
          advanced->SetEnableSynchronizedCommandQueueValidation(TRUE);
          DiagStageDX12("SyncValidation:enabled");
        }
      } else DiagStageDX12("AdvancedValidation:unavailable");
    }
  }
  // DRED (RENDERERDX12_DRED=1): if the GPU hangs or faults, the device keeps the last commands it ran and the faulting
  // address, which ReportDeviceLost logs. Off by default: the runtime then wraps every command, which costs a third
  // of each draw call. Must be set before the device is created.
  if (char dredFlag[2] = {}; GetEnvironmentVariableA("RENDERERDX12_DRED", dredFlag, sizeof(dredFlag)) && dredFlag[0] == '1') {
    ComPtr<ID3D12DeviceRemovedExtendedDataSettings> dred;
    if (SUCCEEDED(D3D12GetDebugInterface(IID_PPV_ARGS(&dred)))) {
      dred->SetAutoBreadcrumbsEnablement(D3D12_DRED_ENABLEMENT_FORCED_ON);
      dred->SetPageFaultEnablement(D3D12_DRED_ENABLEMENT_FORCED_ON);
      DiagStageDX12("DRED:enabled");
      if (Diagnostics(DiagMarkers)) {
        ComPtr<ID3D12DeviceRemovedExtendedDataSettings1> contexts;
        if (SUCCEEDED(dred.As(&contexts))) {
          contexts->SetBreadcrumbContextEnablement(D3D12_DRED_ENABLEMENT_FORCED_ON);
          DiagStageDX12("DRED:contexts");
        } else DiagStageDX12("DRED:contexts-unavailable");
      }
    } else DiagStageDX12("DRED:unavailable");
  }
  const bool gpuTime = [] {
    char flag[2] = {};
    return GetEnvironmentVariableA("RENDERERDX12_GPUTIME", flag, sizeof(flag)) && flag[0] == '1';
  }();
  DiagStageDX12("InitializeDirect3D:CreateDXGIFactory1");
  HRESULT hr = CreateDXGIFactory1(IID_PPV_ARGS(&m_factory));
  if (FAILED(hr)) { DiagInitFailedDX12("CreateDXGIFactory1", hr); return hr; }
  DiagInitializingDX12(nullptr, m_factory.Get());
  const ComPtr<IDXGIAdapter1> adapter = FindAdapter(m_factory.Get(), displayDevice);
  DiagStageDX12("InitializeDirect3D:D3D12CreateDevice", unsigned(adapter != nullptr));
  hr = adapter ? D3D12CreateDevice(adapter.Get(), D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&m_device)) : E_FAIL;
  if (FAILED(hr)) {
    if (adapter) DiagStageDX12("D3D12CreateDevice:adapter-failed", unsigned(hr));
    hr = D3D12CreateDevice(nullptr, D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&m_device));
  }
  if (FAILED(hr)) { DiagInitFailedDX12("D3D12CreateDevice", hr); return hr; }
  DiagInitializingDX12(m_device.Get(), m_factory.Get());
  // Optional: PerfMonitor's driver section. Neither is required to render.
  if (const HMODULE core = GetModuleHandleA("RendererCore.dll")) {
    m_reportDriver = reinterpret_cast<void (*)(const void*)>(GetProcAddress(core, "RendererCore_ReportDriver"));
  }
  if (m_reportDriver) {
    ComPtr<IDXGIAdapter1> used;
    if (SUCCEEDED(m_factory->EnumAdapterByLuid(m_device->GetAdapterLuid(), IID_PPV_ARGS(&used)))) used.As(&m_adapter3);
  }

  D3D12_COMMAND_QUEUE_DESC queueDesc = {};
  queueDesc.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
  DiagStageDX12("InitializeDirect3D:CreateCommandQueue");
  hr = m_device->CreateCommandQueue(&queueDesc, IID_PPV_ARGS(&m_queue));
  if (FAILED(hr)) { DiagInitFailedDX12("CreateCommandQueue", hr); return hr; }
  NameObject(m_queue.Get(), L"GraphicsQueue");
  const bool stats = gpuTime || [] {
    char flag[2] = {};
    return GetEnvironmentVariableA("RENDERERDX12_STATS", flag, sizeof(flag)) && flag[0] == '1';
  }();
  if (stats) m_counts = std::make_unique<Counts>();
  {
    char flag[2] = {};
    m_tableReuse = !(GetEnvironmentVariableA("RENDERERDX12_TABLES", flag, sizeof(flag)) && flag[0] == '0');
    if (!m_tableReuse) LogDX12("RendererDX12: descriptor table reuse off (RENDERERDX12_TABLES=0)");
    m_offscreen = GetEnvironmentVariableA("RENDERERDX12_OFFSCREEN", flag, sizeof(flag)) && flag[0] == '1';
    if (GetEnvironmentVariableA("RENDERERDX12_EARLYSUBMIT", flag, sizeof(flag)) && (flag[0] == '0' || flag[0] == '1')) {
      m_earlySubmitForced = flag[0] - '0';
      m_earlySubmit = m_earlySubmitForced != 0;
      LogDX12("RendererDX12: early submit forced %s (RENDERERDX12_EARLYSUBMIT)", m_earlySubmit ? "on" : "off");
    }
    if (m_offscreen) LogDX12("RendererDX12: OFFSCREEN diagnostic (RENDERERDX12_OFFSCREEN=1): frames are rendered and fenced, never presented");
    // In throughput mode keep recording complete, independent renders into one
    // command list. Never delay a requested present, use a stale picture or group
    // callback-owned frame slots. Timestamp diagnostics keep one slot per render.
    if (!gpuTime && (m_presentInterval || m_offscreen)) {
      m_groupLimit = 8;
      if (GetEnvironmentVariableA("RENDERERDX12_GROUP", flag, sizeof(flag)) == 1 && flag[0] >= '1' && flag[0] <= '8')
        m_groupLimit = flag[0] - '0';
      LogDX12("RendererDX12: up to %u rendered frames per submission", m_groupLimit);
    }
  }
  if (gpuTime) {
    auto timer = std::make_unique<GpuTimer>();
    D3D12_QUERY_HEAP_DESC queryDesc = {D3D12_QUERY_HEAP_TYPE_TIMESTAMP, FrameCount * GpuTimer::maxMarks, 0};
    D3D12_HEAP_PROPERTIES readbackHeap = HeapProperties(D3D12_HEAP_TYPE_READBACK);
    D3D12_RESOURCE_DESC readbackDesc = BufferDesc(FrameCount * GpuTimer::maxMarks * sizeof(UINT64));
    if (SUCCEEDED(m_queue->GetTimestampFrequency(&timer->frequency)) &&
        SUCCEEDED(m_device->CreateQueryHeap(&queryDesc, IID_PPV_ARGS(&timer->heap))) &&
        SUCCEEDED(m_device->CreateCommittedResource(&readbackHeap, D3D12_HEAP_FLAG_NONE, &readbackDesc, D3D12_RESOURCE_STATE_COPY_DEST,
                                                    nullptr, IID_PPV_ARGS(&timer->readback)))) {
      timer->lastLog = GetTickCount64();
      m_gpuTimer = std::move(timer);
    }
  }

  DXGI_SWAP_CHAIN_DESC1 swapDesc = {};
  swapDesc.Width = width;
  swapDesc.Height = height;
  swapDesc.Format = colorFormat;
  swapDesc.SampleDesc.Count = 1;
  swapDesc.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
  swapDesc.BufferCount = FrameCount;
  swapDesc.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;
  // Uncapped: sync interval 0. In a window a flip-model swap chain still waits for the compositor unless tearing is
  // allowed (Windows 10 1607+, a driver that supports it); without it the rate is capped at the refresh rate there.
  m_swapChainFlags = 0;
  if (m_uncapped) {
    ComPtr<IDXGIFactory5> factory5;
    BOOL tearing = FALSE;
    if (SUCCEEDED(m_factory.As(&factory5)) &&
        SUCCEEDED(factory5->CheckFeatureSupport(DXGI_FEATURE_PRESENT_ALLOW_TEARING, &tearing, sizeof(tearing))) && tearing) {
      m_swapChainFlags = DXGI_SWAP_CHAIN_FLAG_ALLOW_TEARING;
    }
  }
  swapDesc.Flags = m_swapChainFlags;
  DiagStageDX12("InitializeDirect3D:CreateSwapChainForHwnd", m_swapChainFlags, (UINT64(width) << 32) | height);
  ComPtr<IDXGISwapChain1> swapChain;
  hr = m_factory->CreateSwapChainForHwnd(m_queue.Get(), window, &swapDesc, nullptr, nullptr, &swapChain);
  if (FAILED(hr)) { DiagInitFailedDX12("CreateSwapChainForHwnd", hr); return hr; }
  m_factory->MakeWindowAssociation(window, DXGI_MWA_NO_ALT_ENTER);
  hr = swapChain.As(&m_swapChain);
  if (FAILED(hr)) { DiagInitFailedDX12("QuerySwapChain3", hr); return hr; }

  for (Frame& frame : m_frames) {
    hr = m_device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&frame.allocator));
    if (FAILED(hr)) return fail("CreateFrameAllocator", hr);
    NameObject(frame.allocator.Get(), L"FrameAllocator", UINT(&frame - &m_frames[0]));
    hr = m_device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&frame.callbackAllocator));
    if (FAILED(hr)) return fail("CreateCallbackAllocator", hr);
    NameObject(frame.callbackAllocator.Get(), L"CallbackAllocator", UINT(&frame - &m_frames[0]));
  }
  hr = m_device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&m_spareAllocator));
  if (FAILED(hr)) return fail("CreateSpareAllocator", hr);
  NameObject(m_spareAllocator.Get(), L"SpareAllocator");
  m_backBuffer = m_swapChain->GetCurrentBackBufferIndex();
  m_stop = false;
  m_workerError = S_OK;
  m_workerWhere = nullptr;
  m_worker = CreateThread(nullptr, 0, &DeviceDX12::WorkerMain, this, 0, nullptr);
  if (!m_worker) return fail("CreateWorkerThread", HRESULT_FROM_WIN32(GetLastError()));

  hr = m_device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&m_fence));
  if (FAILED(hr)) return fail("CreateFence", hr);
  NameObject(m_fence.Get(), L"Fence");
  m_fenceEvent = CreateEventW(nullptr, FALSE, FALSE, nullptr);
  if (!m_fenceEvent) return fail("CreateFenceEvent", HRESULT_FROM_WIN32(GetLastError()));

  D3D12_DESCRIPTOR_HEAP_DESC heapDesc = {};
  heapDesc.Type = D3D12_DESCRIPTOR_HEAP_TYPE_RTV;
  heapDesc.NumDescriptors = rtvCapacity;
  hr = m_device->CreateDescriptorHeap(&heapDesc, IID_PPV_ARGS(&m_rtvHeap));
  if (FAILED(hr)) return fail("CreateRTV", hr);
  NameObject(m_rtvHeap.Get(), L"RTV");
  heapDesc.Type = D3D12_DESCRIPTOR_HEAP_TYPE_DSV;
  heapDesc.NumDescriptors = 1;
  hr = m_device->CreateDescriptorHeap(&heapDesc, IID_PPV_ARGS(&m_dsvHeap));
  if (FAILED(hr)) return fail("CreateDSV", hr);
  NameObject(m_dsvHeap.Get(), L"DSV");
  heapDesc.Type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
  heapDesc.NumDescriptors = cpuSrvCapacity;
  hr = m_device->CreateDescriptorHeap(&heapDesc, IID_PPV_ARGS(&m_cpuSrvHeap));
  if (FAILED(hr)) return fail("CreateCpuSRV", hr);
  NameObject(m_cpuSrvHeap.Get(), L"CpuSRV");
  heapDesc.NumDescriptors = gpuSrvCapacity;
  heapDesc.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
  hr = m_device->CreateDescriptorHeap(&heapDesc, IID_PPV_ARGS(&m_gpuSrvHeap));
  if (FAILED(hr)) return fail("CreateGpuSRV", hr);
  NameObject(m_gpuSrvHeap.Get(), L"GpuSRV");
  m_rtvSize = m_device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_RTV);
  m_srvSize = m_device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);

  DiagStageDX12("InitializeDirect3D:CreateSizedResources", 0, (UINT64(width) << 32) | height);
  hr = CreateSizedResources();
  if (FAILED(hr)) { DiagInitFailedDX12("CreateSizedResources", hr); return hr; }

  if (!CreateTexture(1, 1, false, m_white)) { DiagInitFailedDX12("CreateWhiteTexture", E_FAIL); return E_FAIL; }

  DiagStageDX12("InitializeDirect3D:CreatePipelineObjects");
  hr = CreatePipelineObjects();
  if (FAILED(hr)) { DiagInitFailedDX12("CreatePipelineObjects", hr); return hr; }
  DiagStageDX12("InitializeDirect3D:StartPipelineCache");
  StartPipelineCache();

  m_frame = 0;
  DiagStageDX12("InitializeDirect3D:BeginRecording");
  if (!BeginRecording()) { DiagInitFailedDX12("BeginRecording", DXGI_ERROR_DEVICE_REMOVED); return DXGI_ERROR_DEVICE_REMOVED; }
  BeginSceneFrame();
  const std::uint32_t white = 0xFFFFFFFFu;
  UploadTexture(m_white, &white, 1, 0, 0, 1, 1);
  if (m_lost) { DiagInitFailedDX12("UploadWhiteTexture", DXGI_ERROR_DEVICE_REMOVED); return DXGI_ERROR_DEVICE_REMOVED; }
  return S_OK;
}

HRESULT DeviceDX12::Initialize(HWND handle, UINT w, UINT h, const char* display, bool uncapped) {
  window = handle;
  width = w;
  height = h;
  m_uncapped = uncapped;
  m_presentInterval = m_nextPresent = 0;
  if (m_uncapped && m_presentationRate) {
    LARGE_INTEGER hz;
    QueryPerformanceFrequency(&hz);
    m_presentInterval = hz.QuadPart / m_presentationRate;
    LogDX12("RendererDX12: rendering uncapped, presenting up to %u times/s", m_presentationRate);
  }
  const HRESULT result = InitializeDirect3D(display);
  if (SUCCEEDED(result)) {
    SetActiveDeviceDX12(this);
    if (m_fastReady) fast = this;
    RendererDX12DeviceInfo info = {};
    info.size = sizeof(info);
    info.version = 1;
    info.flags = (m_fastCapable ? RendererDX12InfoFastCapable : 0) |
                 (m_fastReady ? RendererDX12InfoFastReady : 0) |
                 (m_directEnabled != 0 ? RendererDX12InfoDirectEnabled : 0) |
                 (m_tableReuse ? RendererDX12InfoTableReuse : 0) |
                 (ThreadAllowed() ? RendererDX12InfoRenderThread : 0) |
                 (m_uncapped ? RendererDX12InfoUncapped : 0) |
                 (m_earlySubmit ? RendererDX12InfoEarlySubmit : 0) |
                 (m_offscreen ? RendererDX12InfoOffscreen : 0);
    {
      char psoFlag[2] = {};
      if (!(GetEnvironmentVariableA("RENDERERDX12_PSOCACHE", psoFlag, sizeof(psoFlag)) && psoFlag[0] == '0'))
        info.flags |= RendererDX12InfoPsoCache;
    }
    info.width = width;
    info.height = height;
    info.swapChainFlags = m_swapChainFlags;
    info.groupLimit = m_groupLimit;
    info.presentationRate = m_presentationRate;
    info.displayDevice = display;
    DiagDeviceReadyDX12(m_device.Get(), m_factory.Get(), m_swapChain.Get(), info);
  }
  return result;
}

bool DeviceDX12::ThreadAllowed() const { return RenderThreadDX12(); }
void DeviceDX12::Publish(unsigned sequence) { PublishFrameDX12(sequence); }
// While a frame's queues are drawn, for that frame (its publishers already ran); elsewhere, whether any is registered.
bool DeviceDX12::HasDrawCallbacks() const {
  return HasDrawCallbacksDX12() && (!drawing.active || DrawsInDX12(drawing.sequence));
}
bool DeviceDX12::DrawWanted(const void* command) const { return DrawWantedDX12(command); }

void DeviceDX12::Close() {
  DiagStageDX12("Close");

  // Unpublished first: a background stats reader (RendererDX12_GetStats) no longer reaches the device it tears down.
  SetActiveDeviceDX12(nullptr);
  // Every packet the game handed over is drawn first; the device is the calling thread's from then on.
  StopRenderThread();
  const std::lock_guard<RenderLock> lock(m_lock);
  if (!m_lost && m_device && m_queue && m_fence && m_fenceEvent) {
    // The list is open (BeginRecording) after a successful Initialize; drain it before teardown.
    Drain();
    if (CheckWorker() && m_list) m_list->Close();
  }
  if (!m_lost && m_device && m_queue && m_fence && m_fenceEvent) {
    ++m_fenceValue;
    if (CheckGpu("signalling shutdown", m_queue->Signal(m_fence.Get(), m_fenceValue))) WaitForFence(m_fenceValue);
  }

  StopWorker();
  ClosePipelineCache();
  m_telemetryReady = false;
  m_window = {};
  m_frameFences.clear();
  m_groupedRenders = 0;
  m_groupLimit = 1;
  m_pendingLists.clear();
  m_textureMap.clear();
  fast = nullptr;
  m_fastReady = m_fastCapable = m_fastBound = false;
  m_spritePipelines.clear();
  m_billboardPipelines.clear();
  m_spriteShader.Reset();
  m_billboardShader.Reset();
  m_fastPixelShader.Reset();
  m_indexedVertex.Reset();
  m_indexedLightmapped.Reset();
  m_pipelines.clear();
  m_lastPipelineKey = ~0u;
  m_lastPipeline = nullptr;
  m_pixelShader.Reset();
  m_vertexShaderLightmapped.Reset();
  m_vertexShader.Reset();
  m_scaledPages.clear();
  m_scaledBytes = 0;
  for (auto& work : m_scaleWork) work = {};
  for (auto& pso : m_scalePso) pso.Reset();
  m_scaleFailed = false;
  m_rootSignature.Reset();
  m_pipeline = nullptr;
  m_tableTextures[0] = m_tableTextures[1] = nullptr;
  m_target = nullptr;
  m_white = DX12Texture();
  m_glyphAtlas = DX12Texture();
  m_glyphSlots.reset();
  m_glyphUnavailable = false;
  m_depth = DX12Texture();
  m_scene = DX12Texture();
  for (DX12Texture& buffer : m_backBuffers) buffer = DX12Texture();
  m_directEnabled = -1;
  m_directFrame = m_directDrawn = m_sceneStale = false;
  m_sceneHold = 0;
  for (Frame& frame : m_frames) frame = Frame();
  m_spareAllocator.Reset();
  m_texturePool.clear();
  m_texturePoolBytes = 0;
  m_reserveInPool = 0;
  m_freeSrv.clear();
  m_freeRtv.clear();
  m_nextSrv = m_nextRtv = m_gpuSrvUsed = 0;
  m_gpuSrvHeap.Reset();
  m_cpuSrvHeap.Reset();
  m_dsvHeap.Reset();
  m_rtvHeap.Reset();
  if (m_fenceEvent) {
    CloseHandle(m_fenceEvent);
    m_fenceEvent = nullptr;
  }
  m_fence.Reset();
  m_reportDriver = nullptr;
  m_adapter3.Reset();
  m_driverFrame = DriverFrame();
  m_list = nullptr;
  m_swapChain.Reset();
  m_queue.Reset();
  DiagDeviceClosingDX12(m_device.Get());
  m_device.Reset();
  m_factory.Reset();
  m_fenceValue = 0;
  m_lost = false;
}

HRESULT DeviceDX12::CreateSizedResources() {
  for (UINT i = 0; i < FrameCount; ++i) {
    DX12Texture& buffer = m_backBuffers[i];
    const HRESULT hr = m_swapChain->GetBuffer(i, IID_PPV_ARGS(&buffer.resource));
    if (FAILED(hr)) return hr;
    buffer.state = D3D12_RESOURCE_STATE_PRESENT;
    NameObject(buffer.resource.Get(), L"BackBuffer", i, width, height);
    buffer.width = width;
    buffer.height = height;
    // Its own RTV for direct frames (BeginSceneFrame); the index survives Resize, the view is made again.
    if (buffer.rtv == UINT(-1)) {
      buffer.rtv = AllocateDescriptor(m_freeRtv, m_nextRtv, rtvCapacity);
      if (buffer.rtv == UINT(-1)) return E_OUTOFMEMORY;
    }
    D3D12_CPU_DESCRIPTOR_HANDLE rtv = m_rtvHeap->GetCPUDescriptorHandleForHeapStart();
    rtv.ptr += SIZE_T(buffer.rtv) * m_rtvSize;
    m_device->CreateRenderTargetView(buffer.resource.Get(), nullptr, rtv);
  }

  if (!CreateTexture(width, height, true, m_scene)) return E_FAIL;

  D3D12_HEAP_PROPERTIES defaultHeap = HeapProperties(D3D12_HEAP_TYPE_DEFAULT);
  // Typeless so that callbacks can read it (RendererDX12World.h): D32_FLOAT_S8X24_UINT as the depth buffer (the stencil
  // is the callbacks'), R32_FLOAT_X8X24_TYPELESS as a texture.
  D3D12_RESOURCE_DESC depthDesc = TextureDesc(width, height, DXGI_FORMAT_R32G8X24_TYPELESS, D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL);
  D3D12_CLEAR_VALUE depthClear = {};
  depthClear.Format = depthFormat;
  depthClear.DepthStencil.Depth = 1.0f;
  const HRESULT hr = m_device->CreateCommittedResource(&defaultHeap, D3D12_HEAP_FLAG_NONE, &depthDesc, D3D12_RESOURCE_STATE_DEPTH_WRITE,
                                                       &depthClear, IID_PPV_ARGS(&m_depth.resource));
  if (FAILED(hr)) return hr;
  m_depth.state = D3D12_RESOURCE_STATE_DEPTH_WRITE;
  NameObject(m_depth.resource.Get(), L"Depth", 0, width, height);
  m_depth.width = width;
  m_depth.height = height;
  D3D12_DEPTH_STENCIL_VIEW_DESC dsvDesc = {};
  dsvDesc.Format = depthFormat;
  dsvDesc.ViewDimension = D3D12_DSV_DIMENSION_TEXTURE2D;
  m_device->CreateDepthStencilView(m_depth.resource.Get(), &dsvDesc, m_dsvHeap->GetCPUDescriptorHandleForHeapStart());
  if (m_depth.srv == UINT(-1)) {
    m_depth.srv = AllocateDescriptor(m_freeSrv, m_nextSrv, cpuSrvCapacity);
    if (m_depth.srv == UINT(-1)) return E_OUTOFMEMORY;
  }
  D3D12_SHADER_RESOURCE_VIEW_DESC srvDesc = {};
  srvDesc.Format = DXGI_FORMAT_R32_FLOAT_X8X24_TYPELESS;
  srvDesc.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
  srvDesc.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
  srvDesc.Texture2D.MipLevels = 1;
  CreateSrv(m_depth.resource.Get(), &srvDesc, m_depth.srv);
  return S_OK;
}

HRESULT DeviceDX12::Resize(UINT targetWidth, UINT targetHeight) {
  if (Deferring()) {
    HRESULT result = E_FAIL;
    SyncCall([&] { result = Resize(targetWidth, targetHeight); });
    return result;
  }
  const std::lock_guard<RenderLock> lock(m_lock);
  if (m_lost) return DXGI_ERROR_DEVICE_REMOVED;
  if (!m_swapChain || targetWidth == 0 || targetHeight == 0) {
    return E_INVALIDARG;
  }

  // Everything recorded so far runs at the old size; then no command list references the old buffers.
  // The worker is idle after it: no Present or list of its own references the swap chain's buffers.
  if (!Submit() || !WaitForFence(m_fenceValue)) return DXGI_ERROR_DEVICE_REMOVED;
  WaitIdle();
  for (Frame& frame : m_frames) {
    DropRetired(frame);
  }

  // The scene's old content is dropped: the next frame redraws everything. Nothing may keep pointing at the old
  // scene or back buffers: the target and the bound textures go back to none; the scene object itself (Scene(), the
  // address deferred ops hold) stays the same and gets the new resource. The frame restarts in scene mode until
  // BeginSceneFrame decides again.
  m_directFrame = m_directDrawn = false;
  if (m_target == &m_scene) {
    m_target = nullptr;
  }
  m_targetBound = false;
  ReleaseTexture(m_scene);
  DropRetired(m_frames[m_frame]);
  const UINT depthSrv = m_depth.srv;
  m_depth = DX12Texture();
  m_depth.srv = depthSrv;
  for (DX12Texture& buffer : m_backBuffers) {
    const UINT rtv = buffer.rtv;
    buffer = DX12Texture();
    buffer.rtv = rtv;
  }

  DiagStageDX12("Resize", m_swapChainFlags, (UINT64(targetWidth) << 32) | targetHeight);
  DiagnosticWork work("Work:ResizeBuffers", m_swapChainFlags, (UINT64(targetWidth) << 32) | targetHeight);
  HRESULT hr = m_swapChain->ResizeBuffers(FrameCount, targetWidth, targetHeight, colorFormat, m_swapChainFlags);
  if (SUCCEEDED(hr)) {
    width = targetWidth;
    height = targetHeight;
    hr = CreateSizedResources();
  }
  m_backBuffer = m_swapChain->GetCurrentBackBufferIndex();
  m_frame = m_backBuffer % FrameCount;
  if (!CheckGpu("resizing the scene", hr)) return hr;
  if (!BeginRecording()) return DXGI_ERROR_DEVICE_REMOVED;
  BeginSceneFrame();
  return hr;
}

void DeviceDX12::BeginSceneFrame() {
  m_magnification = magnification.load(std::memory_order_relaxed);
  BeginScaling();
  DiagStageDX12("Runtime:BeginFrame", m_backBuffer, m_fenceValue);
  if (m_directEnabled < 0) {
    char flag[2] = {};
    m_directEnabled = !(GetEnvironmentVariableA("RENDERERDX12_DIRECT", flag, sizeof(flag)) && flag[0] == '0');
    if (!m_directEnabled) LogDX12("RendererDX12: direct swap chain rendering off (RENDERERDX12_DIRECT=0)");
  }
  if (m_sceneHold) --m_sceneHold;
  // Callbacks get the scene as a resource they may copy or sample (RendererDX12World.h): the back buffer cannot be
  // one of a later frame's, so those frames keep the scene texture. The offscreen diagnostic never touches the swap chain.
  const bool direct = m_directEnabled && !m_lost && !m_offscreen && !m_presentInterval && m_sceneHold == 0 && m_target == nullptr &&
                      m_backBuffers[m_backBuffer].resource && m_backBuffers[m_backBuffer].rtv != UINT(-1) &&
                      !HasFrameCallbacksDX12() && !HasWorldCallbacksDX12() && !HasStageCallbacksDX12() && !HasDrawCallbacksDX12();
  m_directFrame = direct;
  m_directDrawn = false;
  m_targetBound = false;
}

void DeviceDX12::DemoteDirect(bool preserve) {
  // Several frames: a readback or an effect that wants the scene once usually wants it again soon.
  m_sceneHold = 2 * FrameCount + 30;
  if (!m_directFrame) return;
  DX12Texture& backBuffer = m_backBuffers[m_backBuffer];
  m_directFrame = false;
  m_targetBound = false;
  if (preserve && m_directDrawn) {
    Transition(backBuffer, D3D12_RESOURCE_STATE_COPY_SOURCE);
    Transition(m_scene, D3D12_RESOURCE_STATE_COPY_DEST);
    Record(OpCopyResource{OpType::CopyResource, m_scene.resource.Get(), backBuffer.resource.Get()});
    m_sceneStale = false;
  }
  // Present copies the scene over it; until then it is in the state Present expects.
  Transition(backBuffer, D3D12_RESOURCE_STATE_PRESENT);
  m_directDrawn = false;
}

HRESULT DeviceDX12::CreatePipelineObjects() {
  // FastDraw needs a shader-visible table of the whole heap, partly unwritten: resource binding tier 2.
  m_fastCapable = false;
  if (fastEnabled) {
    char flag[2] = {};
    D3D12_FEATURE_DATA_D3D12_OPTIONS options = {};
    if (GetEnvironmentVariableA("RENDERERDX12_FAST", flag, sizeof(flag)) && flag[0] == '0') {
      LogDX12("RendererDX12: fast sprite drawing off (RENDERERDX12_FAST=0)");
    } else if (FAILED(m_device->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS, &options, sizeof(options))) ||
               options.ResourceBindingTier < D3D12_RESOURCE_BINDING_TIER_2) {
      LogDX12("RendererDX12: fast sprite drawing off: the GPU has resource binding tier %d, it needs 2",
              int(options.ResourceBindingTier));
    } else {
      m_fastCapable = true;
    }
  }
  static_assert(fastTableSize == gpuSrvCapacity, "the shader's frameTextures array is the whole shader-visible heap");
  D3D12_ROOT_PARAMETER parameters[4] = {};
  parameters[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
  parameters[0].Constants.ShaderRegister = 0;
  parameters[0].Constants.Num32BitValues = sizeof(DrawConstants) / 4;
  parameters[0].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;

  D3D12_DESCRIPTOR_RANGE range = {};
  range.RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
  range.NumDescriptors = 2;
  range.BaseShaderRegister = 0;
  parameters[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
  parameters[1].DescriptorTable.NumDescriptorRanges = 1;
  parameters[1].DescriptorTable.pDescriptorRanges = &range;
  parameters[1].ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
  // Fast only: b1, the draw's two texture indices (OpTextureIndices), and space1, the whole shader-visible heap.
  parameters[2].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
  parameters[2].Constants.ShaderRegister = 1;
  parameters[2].Constants.Num32BitValues = 2;
  parameters[2].ShaderVisibility = D3D12_SHADER_VISIBILITY_VERTEX;
  D3D12_DESCRIPTOR_RANGE frameRange = {};
  frameRange.RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
  frameRange.NumDescriptors = fastTableSize;
  frameRange.BaseShaderRegister = 0;
  frameRange.RegisterSpace = 1;
  parameters[3].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
  parameters[3].DescriptorTable.NumDescriptorRanges = 1;
  parameters[3].DescriptorTable.pDescriptorRanges = &frameRange;
  parameters[3].ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;

  D3D12_STATIC_SAMPLER_DESC samplers[6];
  StaticSamplers(samplers);

  D3D12_ROOT_SIGNATURE_DESC rootDesc = {};
  rootDesc.NumParameters = m_fastCapable ? 4 : 2;
  rootDesc.pParameters = parameters;
  rootDesc.NumStaticSamplers = 6;
  rootDesc.pStaticSamplers = samplers;
  rootDesc.Flags = D3D12_ROOT_SIGNATURE_FLAG_ALLOW_INPUT_ASSEMBLER_INPUT_LAYOUT;
  HRESULT hr = CreateRoot(m_device.Get(), rootDesc, m_rootSignature);
  if (FAILED(hr) && m_fastCapable) {
    LogDX12("RendererDX12: no root signature for fast drawing (0x%08X); it is off", unsigned(hr));
    m_fastCapable = false;
    rootDesc.NumParameters = 2;
    hr = CreateRoot(m_device.Get(), rootDesc, m_rootSignature);
  }
  if (FAILED(hr)) return hr;

  const D3D_SHADER_MACRO lightmapped[] = {{"LIGHTMAPPED", "1"}, {nullptr, nullptr}};
  hr = Compile("VSMain", "vs_5_0", nullptr, m_vertexShader);
  if (FAILED(hr)) return hr;
  hr = Compile("VSMain", "vs_5_0", lightmapped, m_vertexShaderLightmapped);
  if (FAILED(hr)) return hr;
  hr = Compile("PSMain", "ps_5_0", nullptr, m_pixelShader);
  if (FAILED(hr)) return hr;
  if (m_fastCapable) {
    const HRESULT fastResult = CreateFastObjects();
    m_fastReady = SUCCEEDED(fastResult);
    if (!m_fastReady) LogDX12("RendererDX12: fast sprite drawing could not start (0x%08X); it is off", unsigned(fastResult));
  }
  return S_OK;
}

HRESULT DeviceDX12::CreateFastObjects() {
  const D3D_SHADER_MACRO sprite[] = {{"FAST", "1"}, {"SPRITE", "1"}, {nullptr, nullptr}};
  const D3D_SHADER_MACRO billboard[] = {{"FAST", "1"}, {"BILLBOARD", "1"}, {nullptr, nullptr}};
  const D3D_SHADER_MACRO pixel[] = {{"FAST", "1"}, {nullptr, nullptr}};
  HRESULT hr = Compile("VSMain", "vs_5_1", sprite, m_spriteShader);
  if (SUCCEEDED(hr)) hr = Compile("VSMain", "vs_5_1", billboard, m_billboardShader);
  if (SUCCEEDED(hr)) hr = Compile("PSMain", "ps_5_1", pixel, m_fastPixelShader);
  const D3D_SHADER_MACRO indexedLightmapped[] = {{"FAST", "1"}, {"LIGHTMAPPED", "1"}, {nullptr, nullptr}};
  if (SUCCEEDED(hr)) hr = Compile("VSMain", "vs_5_1", pixel, m_indexedVertex);
  if (SUCCEEDED(hr)) hr = Compile("VSMain", "vs_5_1", indexedLightmapped, m_indexedLightmapped);
  if (FAILED(hr)) return hr;
  LogDX12("RendererDX12: fast drawing on: instanced sprites, bindless textures");
  return S_OK;
}

ID3D12PipelineState* DeviceDX12::Pipeline(std::uint32_t key) {
  auto found = m_pipelines.find(key);
  if (found != m_pipelines.end()) {
    return found->second.Get();
  }
  ComPtr<ID3D12PipelineState> pipeline = m_psoCache.Take(PsoCacheDX12::Kind::Classic, key);
  if (!pipeline) pipeline = BuildPipeline(PsoCacheDX12::Kind::Classic, key);
  ID3D12PipelineState* result = pipeline.Get();
  // Cached as nullptr too: a state that cannot be built is tried once, not on every draw (that froze the game).
  m_pipelines.emplace(key, std::move(pipeline));
  return result;
}

ComPtr<ID3D12PipelineState> DeviceDX12::BuildPipeline(PsoCacheDX12::Kind kind, std::uint32_t key) {
  const bool sprite = kind == PsoCacheDX12::Kind::Sprite;
  const bool billboard = kind == PsoCacheDX12::Kind::Billboard;
  constexpr auto instance = D3D12_INPUT_CLASSIFICATION_PER_INSTANCE_DATA;
  const D3D12_INPUT_ELEMENT_DESC billboardElements[] = {
      {"POSITION", 0, DXGI_FORMAT_R32G32B32A32_FLOAT, 0, 0, instance, 1},
      {"POSITION", 1, DXGI_FORMAT_R32G32B32A32_FLOAT, 0, 32, instance, 1},
      {"COLOR", 0, DXGI_FORMAT_B8G8R8A8_UNORM, 0, 16, instance, 1},
      {"COLOR", 1, DXGI_FORMAT_B8G8R8A8_UNORM, 0, 20, instance, 1},
      {"COLOR", 2, DXGI_FORMAT_B8G8R8A8_UNORM, 0, 48, instance, 1},
      {"COLOR", 3, DXGI_FORMAT_B8G8R8A8_UNORM, 0, 52, instance, 1},
      {"TEXCOORD", 0, DXGI_FORMAT_R32G32_FLOAT, 0, 24, instance, 1},
      {"TEXCOORD", 1, DXGI_FORMAT_R32G32_FLOAT, 0, 56, instance, 1},
      {"TEXINDEX", 0, DXGI_FORMAT_R32G32_UINT, 0, 64, instance, 1},
  };
  // Match the producer's interleaved vertices. The input assembler selects the
  // attributes directly; no per-corner transpose on the render thread.
  const D3D12_INPUT_ELEMENT_DESC spriteElements[] = {
      {"POSITION", 0, DXGI_FORMAT_R32G32B32A32_FLOAT, 0, 0, instance, 1},
      {"POSITION", 1, DXGI_FORMAT_R32G32B32A32_FLOAT, 0, 32, instance, 1},
      {"POSITION", 2, DXGI_FORMAT_R32G32B32A32_FLOAT, 0, 64, instance, 1},
      {"POSITION", 3, DXGI_FORMAT_R32G32B32A32_FLOAT, 0, 96, instance, 1},
      {"COLOR", 0, DXGI_FORMAT_B8G8R8A8_UNORM, 0, 16, instance, 1},
      {"COLOR", 1, DXGI_FORMAT_B8G8R8A8_UNORM, 0, 20, instance, 1},
      {"COLOR", 2, DXGI_FORMAT_B8G8R8A8_UNORM, 0, 48, instance, 1},
      {"COLOR", 3, DXGI_FORMAT_B8G8R8A8_UNORM, 0, 52, instance, 1},
      {"COLOR", 4, DXGI_FORMAT_B8G8R8A8_UNORM, 0, 80, instance, 1},
      {"COLOR", 5, DXGI_FORMAT_B8G8R8A8_UNORM, 0, 84, instance, 1},
      {"COLOR", 6, DXGI_FORMAT_B8G8R8A8_UNORM, 0, 112, instance, 1},
      {"COLOR", 7, DXGI_FORMAT_B8G8R8A8_UNORM, 0, 116, instance, 1},
      {"TEXCOORD", 0, DXGI_FORMAT_R32G32_FLOAT, 0, 24, instance, 1},
      {"TEXCOORD", 1, DXGI_FORMAT_R32G32_FLOAT, 0, 56, instance, 1},
      {"TEXCOORD", 2, DXGI_FORMAT_R32G32_FLOAT, 0, 88, instance, 1},
      {"TEXCOORD", 3, DXGI_FORMAT_R32G32_FLOAT, 0, 120, instance, 1},
      {"TEXINDEX", 0, DXGI_FORMAT_R32G32_UINT, 0, 128, instance, 1},
  };
  static_assert(sizeof(SpriteQuad::Vertex) == 32 && offsetof(SpriteQuad::Vertex, diffuse) == 16 &&
                offsetof(SpriteQuad::Vertex, u) == 24 && offsetof(SpriteInstance, textures) == 128);

  const bool lightmapped = (key & keyLightmapped) != 0;
  const D3D12_INPUT_ELEMENT_DESC elements[] = {
      {"POSITION", 0, DXGI_FORMAT_R32G32B32A32_FLOAT, 0, 0, D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0},
      {"COLOR", 0, DXGI_FORMAT_B8G8R8A8_UNORM, 0, 16, D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0},
      {"COLOR", 1, DXGI_FORMAT_B8G8R8A8_UNORM, 0, 20, D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0},
      {"TEXCOORD", 0, DXGI_FORMAT_R32G32_FLOAT, 0, 24, D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0},
      {"TEXCOORD", 1, DXGI_FORMAT_R32G32_FLOAT, 0, 32, D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0},
  };
  D3D12_GRAPHICS_PIPELINE_STATE_DESC desc = {};
  desc.pRootSignature = m_rootSignature.Get();
  if (kind == PsoCacheDX12::Kind::Classic) {
    ID3DBlob* vertexShader = m_fastReady ? (lightmapped ? m_indexedLightmapped.Get() : m_indexedVertex.Get())
                                        : (lightmapped ? m_vertexShaderLightmapped.Get() : m_vertexShader.Get());
    ID3DBlob* pixel = m_fastReady ? m_fastPixelShader.Get() : m_pixelShader.Get();
    desc.VS = {vertexShader->GetBufferPointer(), vertexShader->GetBufferSize()};
    desc.PS = {pixel->GetBufferPointer(), pixel->GetBufferSize()};
    desc.InputLayout = {elements, lightmapped ? 5u : 4u};
    FillPipelineState(key, desc);
  } else {
    ID3DBlob* vertexShader = billboard ? m_billboardShader.Get() : m_spriteShader.Get();
    desc.VS = {vertexShader->GetBufferPointer(), vertexShader->GetBufferSize()};
    desc.PS = {m_fastPixelShader->GetBufferPointer(), m_fastPixelShader->GetBufferSize()};
    if (billboard) {
      desc.InputLayout = {billboardElements, UINT(std::size(billboardElements))};
    } else {
      desc.InputLayout = {spriteElements, UINT(std::size(spriteElements))};
    }
    FillPipelineState(key, desc);
    desc.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
  }

  // The driver's blob from an earlier session skips its compile; one it refuses (D3D12_ERROR_ADAPTER_NOT_FOUND,
  // D3D12_ERROR_DRIVER_VERSION_MISMATCH, E_INVALIDARG for a stale blob) is dropped and the pipeline built from scratch.
  desc.CachedPSO = m_psoCache.Blob(kind, key);
  const bool fromBlob = desc.CachedPSO.CachedBlobSizeInBytes != 0;
  DiagStageDX12(fromBlob ? "BuildPipeline:cached" : "BuildPipeline:fresh", key, unsigned(kind));
  ComPtr<ID3D12PipelineState> pipeline;
  HRESULT hr = m_device->CreateGraphicsPipelineState(&desc, IID_PPV_ARGS(&pipeline));
  if (FAILED(hr) && fromBlob) {
    DiagStageDX12("BuildPipeline:cache-reject", unsigned(hr), key);
    m_psoCache.Reject(kind, key);
    desc.CachedPSO = {};
    hr = m_device->CreateGraphicsPipelineState(&desc, IID_PPV_ARGS(&pipeline));
  }
  NameObject(pipeline.Get(), L"Pipeline", key);
  if (FAILED(hr)) {
    if (kind == PsoCacheDX12::Kind::Classic) {
      char line[160];
      std::snprintf(line, sizeof(line), "RendererDX12: no pipeline for state key 0x%08X (0x%08X); its draws are skipped\n",
                    key, static_cast<unsigned>(hr));
      OutputDebugStringA(line);
    } else {
      LogDX12("RendererDX12: no fast %s pipeline for state key 0x%08X (0x%08X)", billboard ? "billboard" : "sprite", key, unsigned(hr));
    }
    return nullptr;
  }
  m_psoCache.Built(kind, key, pipeline.Get(), desc.CachedPSO.CachedBlobSizeInBytes != 0);
  return pipeline;
}

void DeviceDX12::StartPipelineCache() {
  // The shader set and root signature layout: FNV-1a over the compiled bytecode the pipelines are built from.
  std::uint64_t hash = 0xCBF29CE484222325ull;
  const auto mix = [&hash](const void* data, std::size_t size) {
    const auto* bytes = static_cast<const std::uint8_t*>(data);
    for (std::size_t i = 0; i < size; ++i) hash = (hash ^ bytes[i]) * 0x100000001B3ull;
  };
  for (ID3DBlob* blob : {m_vertexShader.Get(), m_vertexShaderLightmapped.Get(), m_pixelShader.Get(),
                         m_spriteShader.Get(), m_billboardShader.Get(), m_fastPixelShader.Get(),
                         m_indexedVertex.Get(), m_indexedLightmapped.Get()}) {
    const std::uint64_t size = blob ? blob->GetBufferSize() : 0;
    mix(&size, sizeof(size));
    if (blob) mix(blob->GetBufferPointer(), blob->GetBufferSize());
  }
  const std::uint32_t layout[] = {m_fastReady ? 4u : 2u, std::uint32_t(sizeof(DrawConstants)), std::uint32_t(colorFormat),
                                  std::uint32_t(depthFormat)};
  mix(layout, sizeof(layout));
  m_psoCache.Open(m_device.Get(), m_factory.Get(), hash);

  // Prewarming: the pipelines earlier sessions used most recently, from their driver blobs, so the first frames of a
  // map do not stall on compiles. Bounded in count and time; the rest are built on first use as before.
  constexpr std::size_t kPrewarmCount = 256;
  constexpr ULONGLONG kPrewarmMilliseconds = 1500;
  const ULONGLONG start = GetTickCount64();
  std::size_t built = 0;
  for (const PsoCacheDX12::Observed& observed : m_psoCache.PrewarmKeys(kPrewarmCount)) {
    if (observed.kind != PsoCacheDX12::Kind::Classic && !m_fastReady) continue;
    if (GetTickCount64() - start > kPrewarmMilliseconds) break;
    if (ComPtr<ID3D12PipelineState> pipeline = BuildPipeline(observed.kind, observed.key)) {
      m_psoCache.Warm(observed.kind, observed.key, std::move(pipeline));
      ++built;
    }
  }
  if (built) LogDX12("RendererDX12: %u pipelines prewarmed in %llu ms", unsigned(built), GetTickCount64() - start);
}

void DeviceDX12::ClosePipelineCache() {
  m_psoCache.Close();
}

// Everything of a pipeline the state key decides: blending, culling, depth, topology type and the target formats.
void DeviceDX12::FillPipelineState(std::uint32_t key, D3D12_GRAPHICS_PIPELINE_STATE_DESC& desc) {
  const bool textureTarget = (key & keyTextureTarget) != 0;
  D3D12_RENDER_TARGET_BLEND_DESC& blend = desc.BlendState.RenderTarget[0];
  blend.RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
  blend.LogicOp = D3D12_LOGIC_OP_NOOP;
  if (key & keyBlend) {
    const std::uint32_t op = (key >> keyOpShift) & 7;
    blend.BlendEnable = TRUE;
    blend.SrcBlend = ColorBlend((key >> keySrcShift) & 15, true, textureTarget);
    blend.DestBlend = ColorBlend((key >> keyDstShift) & 15, false, textureTarget);
    blend.BlendOp = op ? static_cast<D3D12_BLEND_OP>(op) : D3D12_BLEND_OP_ADD;
    blend.SrcBlendAlpha = AlphaBlend(blend.SrcBlend);
    blend.DestBlendAlpha = AlphaBlend(blend.DestBlend);
    blend.BlendOpAlpha = blend.BlendOp;
  } else {
    blend.SrcBlend = blend.SrcBlendAlpha = D3D12_BLEND_ONE;
    blend.DestBlend = blend.DestBlendAlpha = D3D12_BLEND_ZERO;
    blend.BlendOp = blend.BlendOpAlpha = D3D12_BLEND_OP_ADD;
  }

  desc.SampleMask = UINT_MAX;
  desc.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
  switch ((key >> keyCullShift) & 3) {
    case D3DCULL_CW:
      desc.RasterizerState.CullMode = D3D12_CULL_MODE_FRONT;
      break;
    case D3DCULL_CCW:
      desc.RasterizerState.CullMode = D3D12_CULL_MODE_BACK;
      break;
    default:
      desc.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
      break;
  }
  desc.RasterizerState.DepthClipEnable = TRUE;

  if (!textureTarget && (key & keyZEnable)) {
    const std::uint32_t func = (key >> keyZFuncShift) & 15;
    desc.DepthStencilState.DepthEnable = TRUE;
    desc.DepthStencilState.DepthWriteMask = (key & keyZWrite) ? D3D12_DEPTH_WRITE_MASK_ALL : D3D12_DEPTH_WRITE_MASK_ZERO;
    desc.DepthStencilState.DepthFunc = func ? static_cast<D3D12_COMPARISON_FUNC>(func) : D3D12_COMPARISON_FUNC_LESS_EQUAL;
  }

  switch ((key >> keyTopologyShift) & 3) {
    case 1:
      desc.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_LINE;
      break;
    case 2:
      desc.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_POINT;
      break;
    default:
      desc.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
      break;
  }
  desc.NumRenderTargets = 1;
  desc.RTVFormats[0] = colorFormat;
  desc.DSVFormat = textureTarget ? DXGI_FORMAT_UNKNOWN : depthFormat;
  desc.SampleDesc.Count = 1;
}

DeviceDX12::Allocation DeviceDX12::Allocate(UINT64 size, UINT64 alignment) {
  Frame& frame = m_frames[m_frame];
  for (UploadPage& page : frame.pages) {
    const UINT64 offset = (page.used + alignment - 1) & ~(alignment - 1);
    if (offset + size <= page.size) {
      page.used = offset + size;
      return {page.cpu + offset, page.gpu + offset, page.buffer.Get(), offset};
    }
  }

  UploadPage page;
  page.size = std::max(uploadPageSize, (size + alignment + 0xFFFF) & ~UINT64(0xFFFF));
  D3D12_HEAP_PROPERTIES uploadHeap = HeapProperties(D3D12_HEAP_TYPE_UPLOAD);
  D3D12_RESOURCE_DESC desc = BufferDesc(page.size);
  if (!CheckGpu("allocating upload memory", m_device->CreateCommittedResource(&uploadHeap, D3D12_HEAP_FLAG_NONE, &desc,
                 D3D12_RESOURCE_STATE_GENERIC_READ, nullptr, IID_PPV_ARGS(&page.buffer)))) return {};
  D3D12_RANGE noRead = {0, 0};
  void* cpu = nullptr;
  if (!CheckGpu("mapping upload memory", page.buffer->Map(0, &noRead, &cpu))) return {};
  page.cpu = static_cast<std::uint8_t*>(cpu);
  page.gpu = page.buffer->GetGPUVirtualAddress();
  NameObject(page.buffer.Get(), L"Upload", m_frame);
  if (Diagnostics(DiagResources)) {
    const UINT id = UINT(uintptr_t(page.buffer.Get()));
    DiagStageDX12("Resource:UploadVA", id, page.gpu);
    DiagStageDX12("Resource:UploadBytes", id, page.size);
  }
  page.used = size;  // a fresh page starts at offset 0, which satisfies every alignment
  frame.pages.push_back(std::move(page));
  UploadPage& added = frame.pages.back();
  return {added.cpu, added.gpu, added.buffer.Get(), 0};
}

void DeviceDX12::Transition(DX12Texture& resource, D3D12_RESOURCE_STATES next) {
  if (resource.state == next) {
    return;
  }
  OpBarrier op;
  op.barrier = TransitionBarrier(resource.resource.Get(), resource.state, next);
  Record(op);
  resource.state = next;
  DX12Texture* target = m_target ? m_target : &SceneTarget();
  if (&resource == target && next != D3D12_RESOURCE_STATE_RENDER_TARGET) {
    m_targetBound = false;
  }
}

bool DeviceDX12::CheckGpu(const char* operation, HRESULT result) {
  if (SUCCEEDED(result)) return true;
  const HRESULT reason = m_device->GetDeviceRemovedReason();
  ReportDeviceLost(operation, FAILED(reason) ? reason : result);
  return false;
}

bool DeviceDX12::BeginRecording() {
  DiagnosticWork work("Work:BeginRecording", m_frame, m_frames[m_frame].fence);
  Frame& frame = m_frames[m_frame];
  // Once the slot's fence is reached the worker has submitted its lists and the GPU finished them: the allocators can
  // be reset, and the first list too (the worker records nothing on this slot's allocator before the Begin of a
  // later list, published after this).
  if (!WaitForFence(frame.fence) || !CheckGpu("resetting the allocator", frame.allocator->Reset()) ||
      !CheckGpu("resetting the callback allocator", frame.callbackAllocator->Reset())) return false;
  frame.listsUsed = frame.callbackListsUsed = 0;
  ID3D12GraphicsCommandList* list = NextList(frame.lists, frame.listsUsed);
  if (!list || !CheckGpu("resetting the command list", list->Reset(frame.allocator.Get(), nullptr))) return false;
  m_list = list;
  m_callbackOpen = false;
  if (Diagnostics(DiagMarkers)) list->SetMarker(1, "Scene", 6);
  for (UploadPage& page : frame.pages) {
    page.used = 0;
  }
  if (!frame.retired.empty()) m_reserveTaken = true;  // a burst releases them by the hundred: not a time to create more
  for (DX12Texture& texture : frame.retired) {
    TrackTexture("Resource:FencePassed", texture, frame.fence);
    if (texture.srv != UINT(-1)) {
      m_texturePoolBytes += UINT64(texture.width) * texture.height * 4;
      m_reserveInPool += IsReserveTexture(texture);
      m_texturePool.push_back(std::move(texture));
    }
  }
  frame.retired.clear();
  // Bounded by memory, not count: a burst of balloons and names releases about a thousand small textures in one
  // frame and asks for as many right after, so a count limit would destroy and recreate most of them. Past this
  // much idle texture memory (or past what the descriptor heap can spare), the oldest are really released.
  constexpr UINT64 poolBytes = 64ull << 20;  // besides the balloon reserve (FillTextureReserve), 4 MB
  constexpr std::size_t poolCount = cpuSrvCapacity / 2;
  // The oldest go first. The newest kReserveCount 32x32 textures are the balloon reserve and stay: that is the size
  // released by the thousand, so keeping them is what stops a burst from creating them again.
  std::size_t reserveLeft = m_reserveInPool > kReserveCount ? m_reserveInPool - kReserveCount : 0;  // old 32x32 that may go
  UINT64 bytes = m_texturePoolBytes;
  std::size_t count = m_texturePool.size();
  const auto overLimit = [&] {
    return bytes > poolBytes + kReserveCount * kReserveSize * kReserveSize * 4 || count > poolCount;
  };
  // The pool holds thousands of textures: it is walked only when one of them has to go.
  if (reserveLeft > 0 || overLimit()) {
    auto keep = m_texturePool.begin();
    for (auto it = m_texturePool.begin(); it != m_texturePool.end(); ++it) {
      const bool reserve = IsReserveTexture(*it);
      if ((reserve && reserveLeft > 0) || (!reserve && overLimit())) {
        if (reserve) --reserveLeft, --m_reserveInPool;
        bytes -= UINT64(it->width) * it->height * 4;
        --count;
        FreeTextureDescriptors(*it);
        continue;
      }
      if (keep != it) *keep = std::move(*it);
      ++keep;
    }
    m_texturePool.erase(keep, m_texturePool.end());
    m_texturePoolBytes = bytes;
  }
  FillTextureReserve();
  m_gpuSrvUsed = 0;
  // The tables written in this slot's part of the heap before are gone.
  if (++m_tableCache->stamp == 0) {
    std::fill(std::begin(m_tableCache->stamps), std::end(m_tableCache->stamps), 0u);
    m_tableCache->stamp = 1;
  }
  m_tableTextures[0] = m_tableTextures[1] = nullptr;
  m_targetBound = false;
  m_pipeline = nullptr;
  m_rebind = false;
  ForgetInputBindings();
  m_fastBound = false;

  OpBindRoot root;
  root.heap = m_gpuSrvHeap.Get();
  root.root = m_rootSignature.Get();
  Record(root);
  return true;
}

struct DeviceDX12::OpChunk {
  // Small enough that the worker starts early in the frame and little is left for the main thread at Submit.
  static constexpr std::size_t capacity = 16 * 1024;
  std::size_t size = 0;
  alignas(8) std::uint8_t data[capacity];
};

bool DeviceDX12::Submit() {
  return SubmitJob(false, false);
}

// The worker closes and executes the list, signals the fence and, with `present`, presents; the main thread does not
// wait for it. One fence signal per call: a frame costs one submission (two when a mid-frame Flush ran).
bool DeviceDX12::SubmitJob(bool present, bool frame) {
  DiagnosticWork work("Work:SubmitJob");
  if (m_lost || !CheckWorker()) return false;
  if (m_chunk && m_chunk->size) Publish();
  // A callback's list ends the frame: it goes after the game's lists, and the worker has no open list to close.
  ID3D12GraphicsCommandList* list = m_list;
  if (m_callbackOpen) {
    CloseCallbackList();
    list = nullptr;
  }
  ++m_fenceValue;
  m_frames[m_frame].fence = m_fenceValue;
  PublishJob({JobKind::Submit, nullptr, list, nullptr, m_fenceValue, present});
  m_list = nullptr;
  const unsigned renders = m_groupedRenders + unsigned(frame);
  m_groupedRenders = 0;
  if (renders) {
    // A mid-frame readback may flush prior complete frames, but never count the
    // partially drawn frame. Completion belongs to the actual submission fence.
    m_frameFences.push_back({m_fenceValue, renders});
    m_window.submitted += renders;
    RollTelemetry();
  }
  return true;
}

void DeviceDX12::PublishJob(const Job& job) {
  AcquireSRWLockExclusive(&m_queueLock);
  m_published.push_back(job);
  ++m_outstanding;
  ReleaseSRWLockExclusive(&m_queueLock);
  WakeConditionVariable(&m_queueWake);
}

ID3D12GraphicsCommandList* DeviceDX12::NextList(std::vector<ComPtr<ID3D12GraphicsCommandList>>& pool, UINT& used) {
  if (used == pool.size()) {
    // Made on the spare allocator and closed at once: it is reset on the frame's allocator before it records.
    ComPtr<ID3D12GraphicsCommandList> list;
    if (!CheckGpu("creating a command list",
                  m_device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, m_spareAllocator.Get(), nullptr, IID_PPV_ARGS(&list))) ||
        !CheckGpu("closing a new command list", list->Close())) return nullptr;
    NameObject(list.Get(), &pool == &m_frames[m_frame].lists ? L"MainList" : L"CallbackList", m_frame);
    pool.push_back(std::move(list));
  }
  return pool[used++].Get();
}

// The game's next commands go into a new list after a callback's: the worker resets it once it has closed the
// previous one on the same allocator.
void DeviceDX12::BeginGameList() {
  Frame& frame = m_frames[m_frame];
  ID3D12GraphicsCommandList* list = NextList(frame.lists, frame.listsUsed);
  if (!list) return;
  PublishJob({JobKind::Begin, nullptr, list, frame.allocator.Get(), 0, false});
  m_list = list;
}

void DeviceDX12::OpenCallbackList() {
  Frame& frame = m_frames[m_frame];
  ID3D12GraphicsCommandList* list = NextList(frame.callbackLists, frame.callbackListsUsed);
  if (!list || !CheckGpu("resetting a callback command list", list->Reset(frame.callbackAllocator.Get(), nullptr))) return;
  if (Diagnostics(DiagMarkers)) list->SetMarker(1, "Callback", 9);
  m_list = list;
  m_callbackOpen = true;
}

void DeviceDX12::CloseCallbackList() {
  ID3D12GraphicsCommandList* list = m_list;
  m_callbackOpen = false;
  m_list = nullptr;
  if (!CheckGpu("closing a callback command list", list->Close())) return;
  PublishJob({JobKind::Append, nullptr, list, nullptr, 0, false});
}

bool DeviceDX12::CheckWorker() {
  AcquireSRWLockExclusive(&m_queueLock);
  const HRESULT error = m_workerError;
  const char* where = m_workerWhere;
  ReleaseSRWLockExclusive(&m_queueLock);
  return SUCCEEDED(error) || CheckGpu(where, error);
}

bool DeviceDX12::WaitForFence(UINT64 value) {
  DiagnosticWork work("Work:WaitFence", 0, value);
  if (m_lost) return false;
  UINT64 done = m_fence->GetCompletedValue();
  DiagStageDX12("Runtime:CompletedFence", 0, done);
  if (done < value) {
    LARGE_INTEGER waitStart, waitEnd;
    QueryPerformanceCounter(&waitStart);
    struct Count {
      DriverFrame& frame;
      LONGLONG& window;
      LARGE_INTEGER& start;
      LARGE_INTEGER& end;
      ~Count() {
        QueryPerformanceCounter(&end);
        frame.fenceWaitTicks += end.QuadPart - start.QuadPart;
        window += end.QuadPart - start.QuadPart;
        ++frame.fenceWaits;
      }
    } count{m_driverFrame, m_window.fenceWaitTicks, waitStart, waitEnd};
    // The worker may not have signalled it yet, or have failed before: then it never will. Only that signal is
    // waited for, not the jobs queued after it (the frame just submitted and its Present).
    WaitSubmitted(value);
    if (!CheckWorker()) return false;
    // Submission can take longer than execution. Don't arm and wait on a completed fence.
    done = m_fence->GetCompletedValue();
    if (done >= value) return done != UINT64_MAX || CheckGpu("waiting for the GPU", DXGI_ERROR_DEVICE_REMOVED);
    if (!CheckGpu("arming the GPU fence", m_fence->SetEventOnCompletion(value, m_fenceEvent))) return false;
    for (;;) {
      const DWORD wait = WaitForSingleObject(m_fenceEvent, 5000);
      if (wait == WAIT_FAILED) return CheckGpu("waiting for the GPU", HRESULT_FROM_WIN32(GetLastError()));
      done = m_fence->GetCompletedValue();
      DiagStageDX12("Runtime:CompletedFence", 0, done);
      if (wait != WAIT_TIMEOUT || done >= value) break;
      // Slow work is not removal. Keep the same event armed and all referenced resources alive.
      if (!CheckGpu("waiting for the GPU", m_device->GetDeviceRemovedReason())) return false;
    }
  }
  // Removal reports UINT64_MAX even on the first poll. A wakeup alone never authorizes reuse.
  if (done == UINT64_MAX) return CheckGpu("waiting for the GPU", DXGI_ERROR_DEVICE_REMOVED);
  if (done < value) return CheckGpu("waiting for the GPU", HRESULT_FROM_WIN32(ERROR_TIMEOUT));
  return true;
}

// Callbacks record into a list of their own on the main thread, in the game's order: the game's list so far goes to
// the worker to be closed, and the callback's list stays open (ops apply to it at once) until the game needs its own
// state again (Rebind), so consecutive callbacks share it.
class DeviceDX12::DirectScope {
public:
  explicit DirectScope(DeviceDX12& device) : m_device(device), m_previous(device.m_direct) {
    if (!device.m_callbackOpen && !device.m_lost) {
      // The game's list ends here.
      if (device.m_chunk && device.m_chunk->size) device.Publish();
      device.PublishJob({JobKind::Close, nullptr, device.m_list, nullptr, 0, false});
      device.OpenCallbackList();
    }
    device.m_direct = true;
  }
  ~DirectScope() {
    m_device.m_direct = m_previous;
  }
  DirectScope(const DirectScope&) = delete;
  DirectScope& operator=(const DirectScope&) = delete;

private:
  DeviceDX12& m_device;
  bool m_previous;
};

namespace {
  // Consecutive transitions go to the list in one ResourceBarrier call. A batch ends at any other op, at a barrier
  // that is not a transition, and before a second transition of a resource already in it, so the states each
  // barrier names stay the ones its resource is in when it runs.
  void ReplayChunk(ID3D12Device* device, ID3D12GraphicsCommandList* list, const std::uint8_t* at, std::size_t size,
                   LONG& barrierCalls, LONG& transitions) {
    constexpr UINT capacity = 16;
    D3D12_RESOURCE_BARRIER batch[capacity];
    UINT count = 0;
    const auto flush = [&] {
      if (!count) return;
      list->ResourceBarrier(count, batch);
      ++barrierCalls;
      transitions += LONG(count);
      count = 0;
    };
    for (const std::uint8_t* end = at + size; at < end;) {
      if (*reinterpret_cast<const OpType*>(at) == OpType::Barrier) {
        const D3D12_RESOURCE_BARRIER& barrier = reinterpret_cast<const OpBarrier*>(at)->barrier;
        at += OpSize<OpBarrier>;
        if (barrier.Type != D3D12_RESOURCE_BARRIER_TYPE_TRANSITION) {
          flush();
          list->ResourceBarrier(1, &barrier);
          ++barrierCalls;
          ++transitions;
          continue;
        }
        bool clash = count == capacity;
        for (UINT i = 0; i < count && !clash; ++i) clash = batch[i].Transition.pResource == barrier.Transition.pResource;
        if (clash) flush();
        batch[count++] = barrier;
        continue;
      }
      flush();
      at += Apply(device, list, at);
    }
    flush();
  }
}

template <class Op>
void DeviceDX12::Record(const Op& op) {
  static_assert(std::is_trivially_copyable_v<Op> && alignof(Op) <= 8 && OpSize<Op> <= OpChunk::capacity);
  // After a loss the list is closed for good: nothing more goes into it.
  if (m_lost) return;
  if (m_counts) {
    ++m_counts->ops[std::size_t(op.type)];
    if constexpr (std::is_same_v<Op, OpCopyDescriptors>) m_counts->descriptorCopies += op.count;
  }
  // Into a callback's list: barriers, copies and queries keep the callback's bindings, which the next callback may
  // still use (RendererDX12Draw::continued). The game's state-dependent commands go through Rebind first.
  if (m_direct || m_callbackOpen) {
    Apply(m_device.Get(), m_list, reinterpret_cast<const std::uint8_t*>(&op));
    return;
  }
  if (!m_chunk) {
    m_chunk = TakeChunk();
  } else if (m_chunk->size + OpSize<Op> > OpChunk::capacity) {
    Publish();
    m_chunk = TakeChunk();
  }
  std::memcpy(m_chunk->data + m_chunk->size, &op, sizeof(Op));
  m_chunk->size += OpSize<Op>;
}

DeviceDX12::OpChunk* DeviceDX12::TakeChunk() {
  AcquireSRWLockExclusive(&m_queueLock);
  OpChunk* chunk = nullptr;
  if (!m_freeChunks.empty()) {
    chunk = m_freeChunks.back();
    m_freeChunks.pop_back();
  }
  ReleaseSRWLockExclusive(&m_queueLock);
  if (!chunk) {
    chunk = new OpChunk;
    AcquireSRWLockExclusive(&m_queueLock);
    m_chunks.push_back(chunk);
    ReleaseSRWLockExclusive(&m_queueLock);
  }
  chunk->size = 0;
  return chunk;
}

void DeviceDX12::Publish() {
  OpChunk* chunk = m_chunk;
  m_chunk = nullptr;
  PublishJob({JobKind::Replay, chunk, m_list, nullptr, 0, false});
}

void DeviceDX12::WaitSubmitted(UINT64 value) {
  DiagnosticWork work("Work:WaitSubmitted", 0, value);
  AcquireSRWLockExclusive(&m_queueLock);
  while (m_submittedFence < value && SUCCEEDED(m_workerError) && m_outstanding != 0) {
    SleepConditionVariableSRW(&m_idleWake, &m_queueLock, INFINITE, 0);
  }
  ReleaseSRWLockExclusive(&m_queueLock);
}

void DeviceDX12::WaitIdle() {
  DiagnosticWork work("Work:WaitIdle");
  AcquireSRWLockExclusive(&m_queueLock);
  while (m_outstanding != 0) SleepConditionVariableSRW(&m_idleWake, &m_queueLock, INFINITE, 0);
  ReleaseSRWLockExclusive(&m_queueLock);
}

void DeviceDX12::Drain() {
  WaitIdle();
  if (!m_chunk) return;
  // After a failure of the worker nothing more is recorded (CheckWorker reports it).
  AcquireSRWLockExclusive(&m_queueLock);
  const bool failed = FAILED(m_workerError);
  ReleaseSRWLockExclusive(&m_queueLock);
  if (failed) {
    m_chunk->size = 0;
    return;
  }
  // The worker is idle and only the main thread publishes: the list is this thread's now.
  if (!m_lost) {
    LONG calls = 0, transitions = 0;
    ReplayChunk(m_device.Get(), m_list, m_chunk->data, m_chunk->size, calls, transitions);
    InterlockedExchangeAdd(&m_barrierCalls, calls);
    InterlockedExchangeAdd(&m_transitions, transitions);
  }
  m_chunk->size = 0;
}

DWORD WINAPI DeviceDX12::WorkerMain(void* self) {
  static_cast<DeviceDX12*>(self)->WorkerLoop();
  return 0;
}

void DeviceDX12::WorkerLoop() {
  DiagStageDX12("WorkerThread");
  AcquireSRWLockExclusive(&m_queueLock);
  for (;;) {
    if (m_publishedHead == m_published.size()) {
      m_published.clear();
      m_publishedHead = 0;
      if (m_stop) break;
      SleepConditionVariableSRW(&m_queueWake, &m_queueLock, INFINITE, 0);
      continue;
    }
    const Job job = m_published[m_publishedHead++];
    const bool failed = FAILED(m_workerError);
    ReleaseSRWLockExclusive(&m_queueLock);
    // The lists, the queue and the swap chain stay valid while jobs are outstanding: Resize, Close and StopWorker
    // wait for the worker first.
    if (!failed) RunJob(job);
    AcquireSRWLockExclusive(&m_queueLock);
    if (job.chunk) m_freeChunks.push_back(job.chunk);
    if (--m_outstanding == 0) WakeAllConditionVariable(&m_idleWake);
  }
  ReleaseSRWLockExclusive(&m_queueLock);
}

void DeviceDX12::RunJob(const Job& job) {
  DiagnosticWork jobWork("Work:WorkerJob", unsigned(job.kind), job.fence);
  const char* where = nullptr;
  HRESULT hr = S_OK;
  switch (job.kind) {
  case JobKind::Replay: {
    LONG calls = 0, transitions = 0;
    ReplayChunk(m_device.Get(), job.list, job.chunk->data, job.chunk->size, calls, transitions);
    InterlockedExchangeAdd(&m_barrierCalls, calls);
    InterlockedExchangeAdd(&m_transitions, transitions);
    return;
  }
  case JobKind::Begin:
    hr = job.list->Reset(job.allocator, nullptr);
    where = "resetting the command list";
    break;
  case JobKind::Close:
    hr = job.list->Close();
    if (SUCCEEDED(hr)) ExecutePending(job.list);
    where = "closing the command list";
    break;
  case JobKind::Append:
    ExecutePending(job.list);
    return;
  case JobKind::Submit:
    break;
  }
  if (job.kind != JobKind::Submit) {
    if (FAILED(hr)) {
      AcquireSRWLockExclusive(&m_queueLock);
      m_workerError = hr;
      m_workerWhere = where;
      ReleaseSRWLockExclusive(&m_queueLock);
    }
    return;
  }
  if (job.list) {
    hr = job.list->Close();
    if (SUCCEEDED(hr)) ExecutePending(job.list);
  }
  if (FAILED(hr)) {
    where = "closing the command list";
  } else {
    FlushPending();
    DiagnosticWork signalWork("Work:SignalFence", 0, job.fence);
    hr = m_queue->Signal(m_fence.Get(), job.fence);
    InterlockedIncrement(&m_signals);
    if (FAILED(hr)) {
      where = "signalling the GPU fence";
    } else {
      // Before Present: the main thread waiting for this fence (WaitForFence) can arm its event now.
      DiagStageDX12("Runtime:SignaledFence", 0, job.fence);
      AcquireSRWLockExclusive(&m_queueLock);
      m_submittedFence = job.fence;
      ReleaseSRWLockExclusive(&m_queueLock);
      WakeAllConditionVariable(&m_idleWake);
    }
  }
  if (SUCCEEDED(hr) && job.present) {
    // ALLOW_TEARING is only valid with sync interval 0 and not in exclusive fullscreen (this renderer never enters it).
    LARGE_INTEGER start, end;
    QueryPerformanceCounter(&start);
    DiagnosticWork presentWork("Work:Present", m_uncapped ? 0 : 1, m_uncapped && m_swapChainFlags ? DXGI_PRESENT_ALLOW_TEARING : 0);
    hr = m_uncapped ? m_swapChain->Present(0, m_swapChainFlags ? DXGI_PRESENT_ALLOW_TEARING : 0) : m_swapChain->Present(1, 0);
    QueryPerformanceCounter(&end);
    InterlockedExchangeAdd64(&m_presentCpuTicks, end.QuadPart - start.QuadPart);
    DiagStageDX12("Runtime:PresentResult", unsigned(hr), job.fence);
    if (m_gpuTimer) InterlockedExchangeAdd64(&m_presentTicks, end.QuadPart - start.QuadPart);
    if (FAILED(hr)) {
      where = "presenting";
    } else if (hr == S_OK) {
      InterlockedIncrement(&m_presents);
    }
  }
  if (FAILED(hr)) {
    AcquireSRWLockExclusive(&m_queueLock);
    m_workerError = hr;
    m_workerWhere = where;
    ReleaseSRWLockExclusive(&m_queueLock);
  }
}

// Each list goes to the GPU as soon as it is closed, in recording order (resource states carry from one to the next):
// the GPU starts on the frame while the rest of it is still recorded, instead of waiting for Submit.
void DeviceDX12::ExecutePending(ID3D12CommandList* list) {
  if (!m_optimized || !m_earlySubmit) {
    m_pendingLists.push_back(list);
    return;
  }
  FlushPending();
  DiagnosticWork work("Work:ExecuteCommandLists", 1);
  m_queue->ExecuteCommandLists(1, &list);
  InterlockedIncrement(&m_executes);
}

void DeviceDX12::FlushPending() {
  if (m_pendingLists.empty()) return;
  DiagnosticWork work("Work:ExecuteCommandLists", UINT(m_pendingLists.size()));
  m_queue->ExecuteCommandLists(UINT(m_pendingLists.size()), m_pendingLists.data());
  InterlockedIncrement(&m_executes);
  m_pendingLists.clear();
}

void DeviceDX12::StopWorker() {
  if (m_worker) {
    AcquireSRWLockExclusive(&m_queueLock);
    m_stop = true;
    ReleaseSRWLockExclusive(&m_queueLock);
    WakeConditionVariable(&m_queueWake);
    DiagnosticWork work("Work:WorkerJoin", 0);
    WaitForSingleObject(m_worker, INFINITE);
    CloseHandle(m_worker);
    m_worker = nullptr;
  }
  for (OpChunk* chunk : m_chunks) delete chunk;
  m_chunks.clear();
  m_freeChunks.clear();
  m_published.clear();
  m_publishedHead = 0;
  m_outstanding = 0;
  m_chunk = nullptr;
  m_direct = false;
  m_callbackOpen = false;
}

void DeviceDX12::Mark(const char* point) {
  if (!m_gpuTimer) return;
  if (Defer([this, point] { Mark(point); })) return;
  const std::lock_guard<RenderLock> lock(m_lock);
  UINT& count = m_gpuTimer->marks[m_frame];
  if (count >= GpuTimer::maxMarks - 1) return;  // the last slot is the frame end's
  m_gpuTimer->names[m_frame][count] = point;
  OpQuery op;
  op.index = m_frame * GpuTimer::maxMarks + count;
  op.heap = m_gpuTimer->heap.Get();
  Record(op);
  ++count;
}

void DeviceDX12::MarkFrameEnd(const char* point) {
  UINT& count = m_gpuTimer->marks[m_frame];
  if (count == 0 || count >= GpuTimer::maxMarks) return;
  m_gpuTimer->names[m_frame][count] = point;
  OpQuery op;
  op.index = m_frame * GpuTimer::maxMarks + count;
  op.heap = m_gpuTimer->heap.Get();
  Record(op);
  ++count;
}

void DeviceDX12::CollectGpuTimes(UINT frame) {
  GpuTimer& timer = *m_gpuTimer;
  timer.presentTicks += InterlockedExchange64(&m_presentTicks, 0);
  const UINT count = timer.marks[frame];
  timer.marks[frame] = 0;
  if (count < 2) {
    Mark("frame start");
    return;
  }
  UINT64* ticks = nullptr;
  const D3D12_RANGE range = {frame * GpuTimer::maxMarks * sizeof(UINT64), (frame + 1) * GpuTimer::maxMarks * sizeof(UINT64)};
  if (SUCCEEDED(timer.readback->Map(0, &range, reinterpret_cast<void**>(&ticks)))) {
    const UINT64* t = ticks + frame * GpuTimer::maxMarks;
    // By label: an optional effect that skipped its mark this frame leaves the other labels' intervals in place.
    for (UINT i = 1; i < count; ++i) {
      const char* name = timer.names[frame][i];
      const double ms = double(t[i] - t[i - 1]) * 1000.0 / double(timer.frequency);
      auto label = std::find_if(timer.labels.begin(), timer.labels.end(),
                                [name](const GpuLabel& l) { return l.name == name || std::strcmp(l.name, name) == 0; });
      if (label == timer.labels.end()) {
        timer.labels.push_back({name, ms, 1});
      } else {
        label->sum += ms;
        ++label->frames;
      }
    }
    timer.total += double(t[count - 1] - t[0]) * 1000.0 / double(timer.frequency);
    m_driverFrame.gpuUs = float(double(t[count - 1] - t[0]) * 1000000.0 / double(timer.frequency));
    if (m_counts) {
      m_counts->gpuMs += double(t[count - 1] - t[0]) * 1000.0 / double(timer.frequency);
      ++m_counts->gpuFrames;
    }
    const D3D12_RANGE none = {0, 0};
    timer.readback->Unmap(0, &none);
    ++timer.frames;
  }
  const ULONGLONG now = GetTickCount64();
  if (now - timer.lastLog >= 5000 && timer.frames) {
    char line[1024];
    int at = std::snprintf(line, sizeof(line), "RendererDX12: GPU ms/frame over %u frames: total %.3f", timer.frames, timer.total / timer.frames);
    // Each label's average over the frames it was marked in (x frames when fewer than all).
    for (const GpuLabel& label : timer.labels) {
      if (at >= int(sizeof(line))) break;
      at += label.frames == timer.frames
              ? std::snprintf(line + at, sizeof(line) - at, ", until %s %.3f", label.name, label.sum / label.frames)
              : std::snprintf(line + at, sizeof(line) - at, ", until %s %.3f (x%u)", label.name, label.sum / label.frames, label.frames);
    }
    LARGE_INTEGER frequency;
    QueryPerformanceFrequency(&frequency);
    LogDX12("%s; CPU in Present %.3f ms, uncapped %d, tearing %d", line,
            double(timer.presentTicks) * 1000.0 / double(frequency.QuadPart) / timer.frames, m_uncapped ? 1 : 0, m_swapChainFlags ? 1 : 0);
    LogDX12("RendererDX12: textures: %u created (%.1f ms), %u reused, %u released, %zu pooled", timer.texturesCreated,
            timer.createMs, timer.texturesReused, timer.texturesReleased, m_texturePool.size());
    const std::size_t* q = timer.queueMax;
    LogDX12("RendererDX12: largest queues: opaque %zu, depthAlpha %zu, alphaTested %zu, noDepthAlpha %zu, alpha %zu, "
            "secondaryAlpha %zu, depthAdditive %zu, additive %zu, noDepthAdditive %zu, customBlend %zu, topmostAlpha %zu, "
            "highAlphaRef %zu, noDepthCustom %zu",
            q[0], q[1], q[2], q[3], q[4], q[5], q[6], q[7], q[8], q[9], q[10], q[11], q[12]);
    for (const auto& [size, count] : timer.createdSizes) {
      if (count >= 5) LogDX12("RendererDX12:   created %ux%u x%u", size >> 16, size & 0xFFFF, count);
    }
    // The other slots' frames are still in flight: their marks are kept for their own CollectGpuTimes.
    GpuTimer fresh;
    fresh.heap = timer.heap;
    fresh.readback = timer.readback;
    fresh.frequency = timer.frequency;
    fresh.lastLog = now;
    std::memcpy(fresh.names, timer.names, sizeof(fresh.names));
    std::memcpy(fresh.marks, timer.marks, sizeof(fresh.marks));
    fresh.labels.reserve(timer.labels.size());
    *m_gpuTimer = std::move(fresh);
  }
  Mark("frame start");
}

bool DeviceDX12::Flush() {
  const std::lock_guard<RenderLock> lock(m_lock);
  return Submit() && BeginRecording();
}

HRESULT DeviceDX12::Present() {
  if (Deferring()) {
    HRESULT result = E_FAIL;
    SyncCall([&] { result = Present(); });
    return result;
  }
  const std::lock_guard<RenderLock> lock(m_lock);
  if (m_lost || !CheckWorker()) {
    return DXGI_ERROR_DEVICE_REMOVED;
  }
  // Dependent plugins draw over the finished frame (scene and HUD) before it is copied to the swap chain. The frame
  // so far is in the list first: a capture tool (RenderDocCapture) ends its capture there.
  if (HasFrameCallbacksDX12()) {
    // Registered during a direct frame: callbacks get the scene texture, with what the frame drew so far.
    DemoteDirect();
    Drain();
    RunFrameCallbacksDX12(*this);
  }
  if (m_lost) return DXGI_ERROR_DEVICE_REMOVED;
  // Tracked here: the swap chain's own index moves only when the worker has presented. Flip-model back buffers are
  // presented in turn.
  // Offscreen: no copy and no Present; the frame's fence is still signalled, so slot reuse waits exactly as presented.
  // m_scene keeps the frame for diagnostic readback (offscreen frames are never direct).
  // Direct: the frame is already in the back buffer; only its transition to PRESENT is left (also when nothing drew).
  if (m_readbackRequested && InterlockedExchange(&m_readbackRequested, 0)) DemoteDirect();
  bool present = !m_offscreen;
  if (present && m_presentInterval) {
    LARGE_INTEGER now;
    QueryPerformanceCounter(&now);
    present = now.QuadPart >= m_nextPresent;
    if (present) m_nextPresent = now.QuadPart + m_presentInterval;
  }
  const bool direct = m_directFrame;
  if (present) {
    DX12Texture& backBuffer = m_backBuffers[m_backBuffer];
    m_backBuffer = (m_backBuffer + 1) % FrameCount;
    if (!direct) {
      Transition(m_scene, D3D12_RESOURCE_STATE_COPY_SOURCE);
      Transition(backBuffer, D3D12_RESOURCE_STATE_COPY_DEST);
      Record(OpCopyResource{OpType::CopyResource, backBuffer.resource.Get(), m_scene.resource.Get()});
    }
    Transition(backBuffer, D3D12_RESOURCE_STATE_PRESENT);
  }
  m_directFrame = m_directDrawn = false;
  m_targetBound = false;
  m_sceneStale = direct;
  if (m_gpuTimer && m_gpuTimer->marks[m_frame]) {
    MarkFrameEnd(!present ? "frame end (not presented)" : direct ? "frame end (direct)" : "present copy");
    Record(OpResolve{OpType::Resolve, m_frame * GpuTimer::maxMarks, m_gpuTimer->marks[m_frame], m_gpuTimer->heap.Get(),
                     m_gpuTimer->readback.Get(), UINT64(m_frame) * GpuTimer::maxMarks * sizeof(UINT64)});
  }
  if (!present && m_groupedRenders + 1 < m_groupLimit && !m_target && !m_callbackOpen &&
      !HasFrameCallbacksDX12() && !HasWorldCallbacksDX12() && !HasStageCallbacksDX12() && !HasDrawCallbacksDX12()) {
    ++m_groupedRenders;
    if (m_counts) RollStats();
    if (m_reportDriver) ReportDriver();
    // No allocator rewind here. Upload ranges, descriptors and
    // retired textures stay owned by this slot until the group's fence completes.
    return S_FALSE;
  }
  if (!SubmitJob(present, true)) return DXGI_ERROR_DEVICE_REMOVED;
  m_frame = (m_frame + 1) % FrameCount;
  if (!BeginRecording()) return DXGI_ERROR_DEVICE_REMOVED;
  BeginSceneFrame();
  // The slot's previous frame is finished (BeginRecording waited for it): its timestamps can be read.
  if (m_gpuTimer) CollectGpuTimes(m_frame);
  if (m_counts) RollStats();
  if (m_reportDriver) ReportDriver();
  return present ? S_OK : S_FALSE;  // no presentation request for a render-only frame
}

void DeviceDX12::ReportDriver() {
  DriverFrame& d = m_driverFrame;
  // A kernel call: the budget gauge is refreshed every 64 frames.
  if (m_adapter3 && (d.frames++ & 63) == 0) {
    DXGI_QUERY_VIDEO_MEMORY_INFO info = {};
    if (SUCCEEDED(m_adapter3->QueryVideoMemoryInfo(0, DXGI_MEMORY_SEGMENT_GROUP_LOCAL, &info))) {
      d.memoryUsage = info.CurrentUsage;
      d.memoryBudget = info.Budget;
    }
  }
  LARGE_INTEGER frequency;
  QueryPerformanceFrequency(&frequency);
  RendererDriverFrame out = {};
  out.size = sizeof(out);
  out.gpuUs = d.gpuUs;
  out.fenceWaitUs = float(double(d.fenceWaitTicks) * 1000000.0 / double(frequency.QuadPart));
  out.fenceWaits = d.fenceWaits;
  out.uploads = d.uploads;
  out.uploadBytes = d.uploadBytes;
  out.memoryUsage = d.memoryUsage;
  out.memoryBudget = d.memoryBudget;
  const UINT64 completed = m_fence->GetCompletedValue();
  out.queueDepth = completed == UINT64_MAX || completed >= m_fenceValue ? 0 : unsigned(m_fenceValue - completed);
  m_reportDriver(&out);
  d.fenceWaitTicks = 0;
  d.fenceWaits = d.uploads = 0;
  d.uploadBytes = 0;
}

void DeviceDX12::RollStats() {
  Counts& c = *m_counts;
  ++c.frames;
  const ULONGLONG now = GetTickCount64();
  if (!c.start) c.start = now;
  if (now - c.start < 1000) return;
  const float n = float(c.frames);
  const auto per = [&](UINT64 value) { return float(value) / n; };
  const UINT64* o = c.ops;
  RendererDX12Stats s = {};
  s.frames = n * 1000.0f / float(now - c.start);
  s.draws = per(o[std::size_t(OpType::Draw)] + o[std::size_t(OpType::DrawIndexed)] +
                o[std::size_t(OpType::DrawInstances)]);
  s.pipelines = per(o[std::size_t(OpType::Pipeline)]);
  s.rootBinds = per(o[std::size_t(OpType::BindRoot)]);
  s.tables = per(o[std::size_t(OpType::Table)]);
  s.tablesReused = per(c.tablesReused);
  s.descriptorCopies = per(c.descriptorCopies);
  s.constants = per(o[std::size_t(OpType::Constants)]);
  s.vertexBinds = per(o[std::size_t(OpType::VertexBuffer)] + o[std::size_t(OpType::IndexBuffer)]);
  s.barriers = per(o[std::size_t(OpType::Barrier)]);
  s.copies = per(o[std::size_t(OpType::CopyRegion)] + o[std::size_t(OpType::CopyResource)]);
  const LONG executes = m_executes, signals = m_signals;
  s.executes = float(executes - m_statsExecutes) / n;
  s.signals = float(signals - m_statsSignals) / n;
  m_statsExecutes = executes;
  m_statsSignals = signals;
  s.gpuMs = c.gpuFrames ? float(c.gpuMs / c.gpuFrames) : 0.0f;
  LARGE_INTEGER frequency;
  QueryPerformanceFrequency(&frequency);
  const LONGLONG waited = m_waitTicks;
  s.waitMs = float(double(waited - m_statsWaitTicks) * 1000.0 / double(frequency.QuadPart)) / n;
  s.sortedEntries = per(c.sorted);
  s.sortMs = float(double(c.sortTicks) * 1000.0 / double(frequency.QuadPart)) / n;
  m_statsWaitTicks = waited;
  AcquireSRWLockExclusive(&m_statsLock);
  const bool log = now - m_statsLogged >= 5000;
  m_stats = s;
  ReleaseSRWLockExclusive(&m_statsLock);
  if (log) {
    m_statsLogged = now;
    char gpu[48];
    if (m_gpuTimer) {
      std::snprintf(gpu, sizeof(gpu), "%.3f ms", s.gpuMs);
    } else {
      std::snprintf(gpu, sizeof(gpu), "off (RENDERERDX12_GPUTIME=1)");
    }
    LogDX12("RendererDX12: per frame at %.0f FPS: %.0f draws, %.0f pipelines, %.1f root binds, %.0f tables (%.0f reused), "
            "%.0f descriptor copies, %.0f constants, %.0f vertex/index binds, %.0f barriers, %.1f copies, %.2f executes, "
            "%.2f signals; %.0f sorted entries in %.3f ms; GPU %s; game thread waited %.3f ms; optimized %d, "
            "early submit %d, render thread %d%s",
            s.frames, s.draws, s.pipelines, s.rootBinds, s.tables, s.tablesReused, s.descriptorCopies, s.constants, s.vertexBinds,
            s.barriers, s.copies, s.executes, s.signals, s.sortedEntries, s.sortMs, gpu, s.waitMs, m_optimized ? 1 : 0,
            m_earlySubmit ? 1 : 0,
            m_renderThread ? 1 : 0, m_offscreen ? "; OFFSCREEN: not presented, FPS is rendered frames only" : "");
    if (m_fastReady) {
      LogDX12("RendererDX12: fast per frame: %.0f sprites in %.1f instanced draws", per(c.sprites), per(c.spriteBatches));
    }
  }
  c = Counts();
  c.start = now;
}

// Once a second, on the recording thread after each frame's submit. Only frames whose fence the worker has signalled
// count as completed: the GPU's value is capped at m_submittedFence, so a removed device (UINT64_MAX) or a frame not
// yet on the queue never counts.
void DeviceDX12::RollTelemetry() {
  if (!m_fence) return;
  AcquireSRWLockExclusive(&m_queueLock);
  const UINT64 submitted = m_submittedFence;
  ReleaseSRWLockExclusive(&m_queueLock);
  UINT64 completed = m_fence->GetCompletedValue();
  if (completed == UINT64_MAX) return;
  completed = std::min(completed, submitted);
  while (!m_frameFences.empty() && m_frameFences.front().value <= completed) {
    m_window.completed += m_frameFences.front().renders;
    m_frameFences.erase(m_frameFences.begin());
  }
  TelemetryWindow& w = m_window;
  const ULONGLONG now = GetTickCount64();
  if (!w.start) {
    w.start = now;
    w.executes = m_executes, w.signals = m_signals, w.presents = m_presents;
    w.barrierCalls = m_barrierCalls, w.transitions = m_transitions;
    w.presentTicks = m_presentCpuTicks;
    return;
  }
  if (now - w.start < 1000) return;
  const LONG executes = m_executes, signals = m_signals, presents = m_presents;
  const LONG barrierCalls = m_barrierCalls, transitions = m_transitions;
  const LONGLONG presentTicks = m_presentCpuTicks;
  LARGE_INTEGER frequency;
  QueryPerformanceFrequency(&frequency);
  const double toMs = 1000.0 / double(frequency.QuadPart);
  const float seconds = float(now - w.start) / 1000.0f;
  const float frames = float(std::max(w.submitted, 1u));
  const LONG presented = presents - w.presents;
  RendererDX12Telemetry t = {};
  t.size = sizeof(t);
  t.version = 1;
  t.flags = (m_offscreen ? RendererDX12TelemetryOffscreen : 0) | (m_uncapped ? RendererDX12TelemetryUncapped : 0) |
            (m_swapChainFlags ? RendererDX12TelemetryTearing : 0) | (m_earlySubmit ? RendererDX12TelemetryEarlySubmit : 0) |
            (m_renderThread ? RendererDX12TelemetryRenderThread : 0);
  t.seconds = seconds;
  t.submittedFps = float(w.submitted) / seconds;
  t.completedFps = float(w.completed) / seconds;
  RendererCore_PublishGpuFps(t.completedFps);
  t.presentedFps = float(presented) / seconds;
  // Refresh counters cannot measure how many distinct images reached scanout (tearing or repeats).
  t.displayedFps = 0;
  t.presentCpuMs = presented ? float(double(presentTicks - w.presentTicks) * toMs / presented) : 0.0f;
  t.fenceWaitMs = float(double(w.fenceWaitTicks) * toMs) / frames;
  t.signalsPerFrame = float(signals - w.signals) / frames;
  t.executesPerFrame = float(executes - w.executes) / frames;
  t.barrierCallsPerFrame = float(barrierCalls - w.barrierCalls) / frames;
  t.transitionsPerFrame = float(transitions - w.transitions) / frames;
  t.submittedFence = submitted;
  t.completedFence = completed;
  for (const auto& fence : m_frameFences) t.framesInFlight += fence.renders;
  AcquireSRWLockExclusive(&m_statsLock);
  m_telemetry = t;
  m_telemetryReady = true;
  ReleaseSRWLockExclusive(&m_statsLock);
  w = TelemetryWindow();
  w.start = now;
  w.executes = executes, w.signals = signals, w.presents = presents;
  w.barrierCalls = barrierCalls, w.transitions = transitions;
  w.presentTicks = presentTicks;
}

bool DeviceDX12::Telemetry(RendererDX12Telemetry& out) {
  AcquireSRWLockExclusive(&m_statsLock);
  const bool ready = m_telemetryReady;
  const unsigned bytes = std::min<unsigned>(out.size, sizeof(m_telemetry));
  if (ready) {
    std::memcpy(&out, &m_telemetry, bytes);
    out.size = bytes;
  }
  ReleaseSRWLockExclusive(&m_statsLock);
  return ready;
}

bool DeviceDX12::Stats(RendererDX12Stats& out) {
  if (!m_counts) return false;
  AcquireSRWLockExclusive(&m_statsLock);
  out = m_stats;
  ReleaseSRWLockExclusive(&m_statsLock);
  return true;
}


namespace {
  const char* DredOperation(D3D12_AUTO_BREADCRUMB_OP op) {
    switch (op) {
    case D3D12_AUTO_BREADCRUMB_OP_SETMARKER: return "SetMarker";
    case D3D12_AUTO_BREADCRUMB_OP_BEGINEVENT: return "BeginEvent";
    case D3D12_AUTO_BREADCRUMB_OP_ENDEVENT: return "EndEvent";
    case D3D12_AUTO_BREADCRUMB_OP_DRAWINSTANCED: return "DrawInstanced";
    case D3D12_AUTO_BREADCRUMB_OP_DRAWINDEXEDINSTANCED: return "DrawIndexedInstanced";
    case D3D12_AUTO_BREADCRUMB_OP_COPYBUFFERREGION: return "CopyBufferRegion";
    case D3D12_AUTO_BREADCRUMB_OP_COPYTEXTUREREGION: return "CopyTextureRegion";
    case D3D12_AUTO_BREADCRUMB_OP_COPYRESOURCE: return "CopyResource";
    case D3D12_AUTO_BREADCRUMB_OP_RESOLVESUBRESOURCE: return "ResolveSubresource";
    case D3D12_AUTO_BREADCRUMB_OP_CLEARRENDERTARGETVIEW: return "ClearRenderTargetView";
    case D3D12_AUTO_BREADCRUMB_OP_CLEARDEPTHSTENCILVIEW: return "ClearDepthStencilView";
    case D3D12_AUTO_BREADCRUMB_OP_RESOURCEBARRIER: return "ResourceBarrier";
    case D3D12_AUTO_BREADCRUMB_OP_EXECUTEBUNDLE: return "ExecuteBundle";
    case D3D12_AUTO_BREADCRUMB_OP_PRESENT: return "Present";
    default: return "other";
    }
  }
}

void DeviceDX12::ReportDeviceLost(const char* where, HRESULT result) {
  if (m_lost) {
    return;
  }
  m_lost = true;
  DiagStageDX12("DeviceLost", unsigned(result));
  DiagDeviceLostDX12(m_device.Get(), where, result);
  LogDX12("RendererDX12: the GPU stopped answering while %s (0x%08X: %s); nothing more is drawn, restart the game",
          where, static_cast<unsigned>(result),
          result == DXGI_ERROR_DEVICE_HUNG ? "a command ran too long, the driver was reset" :
          result == DXGI_ERROR_DEVICE_RESET ? "the driver was reset" :
          result == DXGI_ERROR_DEVICE_REMOVED ? "device removed" :
          result == DXGI_ERROR_DRIVER_INTERNAL_ERROR ? "driver internal error" :
          result == DXGI_ERROR_INVALID_CALL ? "an invalid command (bad resource or state)" : "see the code");
  ComPtr<ID3D12DeviceRemovedExtendedData> dred;
  if (FAILED(m_device.As(&dred))) {
    LogDX12("RendererDX12: no DRED data (unsupported by this Windows or driver)");
    return;
  }
  D3D12_DRED_AUTO_BREADCRUMBS_OUTPUT breadcrumbs = {};
  if (SUCCEEDED(dred->GetAutoBreadcrumbsOutput(&breadcrumbs))) {
    // Each command list: the operations it recorded, and how many the GPU finished. The first list not finished
    // holds the command that hung or faulted.
    for (const D3D12_AUTO_BREADCRUMB_NODE* node = breadcrumbs.pHeadAutoBreadcrumbNode; node; node = node->pNext) {
      const UINT done = node->pLastBreadcrumbValue ? *node->pLastBreadcrumbValue : 0;
      if (done >= node->BreadcrumbCount) {
        continue;
      }
      LogDX12("RendererDX12: DRED: a command list stopped after %u of %u operations:", done, node->BreadcrumbCount);
      const UINT first = done > 8 ? done - 8 : 0;
      for (UINT index = first; index < node->BreadcrumbCount && index < done + 4; ++index) {
        LogDX12("RendererDX12: DRED:   %s%u %s", index == done ? "-> " : "   ", index, DredOperation(node->pCommandHistory[index]));
      }
    }
  }
  D3D12_DRED_PAGE_FAULT_OUTPUT fault = {};
  if (SUCCEEDED(dred->GetPageFaultAllocationOutput(&fault)) && fault.PageFaultVA) {
    LogDX12("RendererDX12: DRED: GPU page fault at 0x%llX (%s)", static_cast<unsigned long long>(fault.PageFaultVA),
            fault.pHeadRecentFreedAllocationNode ? "near a resource freed just before" :
            fault.pHeadExistingAllocationNode ? "in a live resource" : "in no known resource");
  }
}

void DeviceDX12::SetRenderTarget(GpuResource* output) {
  auto* target = static_cast<DX12Texture*>(output);
  const std::lock_guard<RenderLock> lock(m_lock);
  if (m_lost) return;
  if (target == &m_scene) {
    target = nullptr;
  }
  if (target != m_target) {
    m_target = target;
    m_targetBound = false;
  }
}

void DeviceDX12::BindTarget() {
  Rebind();
  DX12Texture& target = m_target ? *m_target : SceneTarget();
  if (!m_target) {
    if (m_directFrame) m_directDrawn = true;
    else m_sceneStale = false;  // the scene texture is drawn in this frame again
  }
  Transition(target, D3D12_RESOURCE_STATE_RENDER_TARGET);
  if (m_targetBound) {
    return;
  }

  OpTargets targets;
  targets.rtv = m_rtvHeap->GetCPUDescriptorHandleForHeapStart();
  targets.rtv.ptr += SIZE_T(target.rtv) * m_rtvSize;
  targets.depth = m_target ? FALSE : TRUE;
  targets.dsv = {};
  if (!m_target) {
    Transition(m_depth, D3D12_RESOURCE_STATE_DEPTH_WRITE);
    targets.dsv = m_dsvHeap->GetCPUDescriptorHandleForHeapStart();
  }
  Record(targets);
  Record(OpViewport{OpType::Viewport, target.width, target.height});
  m_targetBound = true;
}

void DeviceDX12::Clear(bool color, bool depth, DWORD argb) {
  if (Defer([this, color, depth, argb] { Clear(color, depth, argb); })) return;
  const std::lock_guard<RenderLock> lock(m_lock);
  if (m_lost) return;
  BindTarget();
  if (color) {
    DX12Texture& target = m_target ? *m_target : SceneTarget();
    OpClearColor op = {OpType::ClearColor,
                       {((argb >> 16) & 0xFF) / 255.0f, ((argb >> 8) & 0xFF) / 255.0f, (argb & 0xFF) / 255.0f, (argb >> 24) / 255.0f},
                       m_rtvHeap->GetCPUDescriptorHandleForHeapStart()};
    op.rtv.ptr += SIZE_T(target.rtv) * m_rtvSize;
    Record(op);
  }
  if (depth && !m_target) {
    Record(OpClearDepth{OpType::ClearDepth, m_dsvHeap->GetCPUDescriptorHandleForHeapStart()});
  }
}

DX12Texture* DeviceDX12::Bound(UINT stage) {
  auto* resource = static_cast<DX12Texture*>(state.textures[stage]);
  return resource && resource->resource ? resource : &m_white;
}

void DeviceDX12::Draw(D3DPRIMITIVETYPE type, UINT primitiveCount, const void* vertices, UINT vertexCount, UINT stride,
                      const std::uint16_t* indices, UINT indexCount, bool lightmapped) {
  RenderDevice::Draw(type, primitiveCount, vertices, vertexCount, stride, indices, indexCount, lightmapped);
}

void DeviceDX12::SubmitDraw(D3D_PRIMITIVE_TOPOLOGY topology, UINT count, const void* vertices, UINT vertexCount, UINT stride,
                            const std::uint16_t* indices, std::uint32_t key, const DrawConstants& constants) {
  DrawRaw(topology, count, vertices, vertexCount, stride, indices, key, constants, Bound(0), Bound(1));
}

void DeviceDX12::DrawRaw(D3D_PRIMITIVE_TOPOLOGY topology, UINT count, const void* vertices, UINT vertexCount, UINT stride,
                         const std::uint16_t* indices, std::uint32_t key, const DrawConstants& constants, DX12Texture* texture0,
                         DX12Texture* texture1) {
  if (Diagnostics()) DiagStageDX12("Runtime:Draw", key, vertexCount);
  if (Diagnostics(DiagResources)) {
    if (texture0) TrackTexture("Resource:Use", *texture0, m_fenceValue + 1);
    if (texture1) TrackTexture("Resource:Use", *texture1, m_fenceValue + 1);
  }
  // Consecutive draws mostly share their pipeline: the last one found is kept instead of hashing the key again.
  ID3D12PipelineState* pipeline;
  if (m_optimized && key == m_lastPipelineKey) {
    pipeline = m_lastPipeline;
  } else {
    pipeline = Pipeline(key);
    if (!pipeline) {
      return;
    }
    m_lastPipelineKey = key;
    m_lastPipeline = pipeline;
  }
  Rebind();

  unsigned filter = 0;
  if (m_magnification && !(key & keyTextureTarget) && texture0->rtv == UINT(-1)) {
    const auto stage = RendererCore_CurrentStage();
    if (stage == RendererStageOpaque || stage == RendererStageGround || stage == RendererStageAuxiliary)
      filter = m_magnification & worldFilter;
    else if (stage == RendererStageSorted || (stage == RendererStageAlpha && (key & keyZEnable))) {
      filter = m_magnification & spriteFilter;
      if (filter && m_spriteScaler != SpriteScaler::Sharp && constants.stage[1][0] <= 1) {
        if (auto* scaled = ScaledSprite(*texture0)) {
          texture1 = scaled;
          filter = 3;
        }
      }
    }
  }
  // Descriptors first: running out flushes, which recycles this frame's upload memory.
  if (m_fastReady) {
    // Use the same immutable texture views as the sprite paths: the two indices go to b1.
    BindFastTable();
    Record(OpTextureIndices{OpType::TextureIndices, texture0->srv, texture1->srv});
  } else if (m_gpuSrvUsed < 2 || m_tableTextures[0] != texture0 || m_tableTextures[1] != texture1) {
    // A pair of textures bound earlier in this frame: its table is still in this slot's part of the heap, unchanged
    // (only appended to), so it is bound again without copying descriptors (a sprite atlas page alternating with the
    // white texture, a model's few textures).
    static_assert(cpuSrvCapacity <= 1u << 14, "two srv indices in the key");
    const std::uint32_t key = texture0->srv << 14 | texture1->srv;
    TableCache& cache = *m_tableCache;
    const UINT slot = (key * 2654435761u) >> 20 & (TableCache::size - 1);
    if (m_optimized && m_tableReuse && cache.stamps[slot] == cache.stamp && cache.keys[slot] == key && m_gpuSrvUsed >= 2) {
      const UINT base = cache.bases[slot];
      m_tableTextures[0] = texture0;
      m_tableTextures[1] = texture1;
      OpTable table;
      table.table = m_gpuSrvHeap->GetGPUDescriptorHandleForHeapStart();
      table.table.ptr += UINT64(base) * m_srvSize;
      Record(table);
      if (m_counts) ++m_counts->tablesReused;
      goto tableBound;
    }
    if (m_gpuSrvUsed + 2 > gpuSrvPerFrame) {
      if (!Flush()) return;
    }
    const UINT base = transientSrvBase + m_frame * gpuSrvPerFrame + m_gpuSrvUsed;
    cache.keys[slot] = key;
    cache.bases[slot] = base;
    cache.stamps[slot] = cache.stamp;
    OpCopyDescriptors copy;
    copy.count = 2;
    copy.step = m_srvSize;
    copy.destination = m_gpuSrvHeap->GetCPUDescriptorHandleForHeapStart();
    copy.destination.ptr += SIZE_T(base) * m_srvSize;
    const D3D12_CPU_DESCRIPTOR_HANDLE sources = m_cpuSrvHeap->GetCPUDescriptorHandleForHeapStart();
    copy.sources[0].ptr = sources.ptr + SIZE_T(texture0->srv) * m_srvSize;
    copy.sources[1].ptr = sources.ptr + SIZE_T(texture1->srv) * m_srvSize;
    Record(copy);
    m_gpuSrvUsed += 2;
    m_tableTextures[0] = texture0;
    m_tableTextures[1] = texture1;
    OpTable table;
    table.table = m_gpuSrvHeap->GetGPUDescriptorHandleForHeapStart();
    table.table.ptr += UINT64(base) * m_srvSize;
    Record(table);
  }
tableBound:

  Transition(*texture0, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
  Transition(*texture1, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
  BindTarget();

  if (pipeline != m_pipeline) {
    Record(OpPipeline{OpType::Pipeline, pipeline});
    m_pipeline = pipeline;
  }
  // Only what changed is recorded: most consecutive draws share their constants, topology and upload page.
  BindConstants(constants, filter);
  if (topology != m_boundTopology) {
    Record(OpTopology{OpType::Topology, topology});
    m_boundTopology = topology;
  }

  // Vertices go at a multiple of the stride in the current upload page, which stays bound as the vertex buffer: the
  // draw picks its vertices by start index instead of rebinding a buffer.
  const UINT vertexBytes = vertexCount * stride;
  const Allocation vertexMemory = Allocate(vertexBytes + stride, 4);
  if (!vertexMemory.cpu) return;
  const UINT64 vertexOffset = (vertexMemory.offset + stride - 1) / stride * stride;
  std::memcpy(vertexMemory.cpu + (vertexOffset - vertexMemory.offset), vertices, vertexBytes);
  const D3D12_GPU_VIRTUAL_ADDRESS pageBase = vertexMemory.gpu - vertexMemory.offset;
  if (pageBase != m_boundVertexBase || stride != m_boundStride) {
    Record(OpVertexBuffer{OpType::VertexBuffer, {pageBase, UINT(PageSize(vertexMemory.buffer)), stride}});
    m_boundVertexBase = pageBase;
    m_boundStride = stride;
  }
  const UINT firstVertex = UINT(vertexOffset / stride);

  if (indices) {
    const UINT indexBytes = count * sizeof(std::uint16_t);
    const Allocation indexMemory = Allocate(indexBytes, 4);
    if (!indexMemory.cpu) return;
    std::memcpy(indexMemory.cpu, indices, indexBytes);
    const D3D12_GPU_VIRTUAL_ADDRESS indexBase = indexMemory.gpu - indexMemory.offset;
    if (indexBase != m_boundIndexBase) {
      Record(OpIndexBuffer{OpType::IndexBuffer, {indexBase, UINT(PageSize(indexMemory.buffer)), DXGI_FORMAT_R16_UINT}});
      m_boundIndexBase = indexBase;
    }
    Record(OpDrawIndexed{OpType::DrawIndexed, count, UINT(indexMemory.offset / sizeof(std::uint16_t)), INT(firstVertex)});
  } else {
    Record(OpDraw{OpType::Draw, count, firstVertex});
  }
}


UINT64 DeviceDX12::PageSize(ID3D12Resource* buffer) const {
  for (const UploadPage& page : m_frames[m_frame].pages) {
    if (page.buffer.Get() == buffer) return page.size;
  }
  return 0;
}

void DeviceDX12::RunWorldCallbacks() {
  const std::lock_guard<RenderLock> lock(m_lock);
  if (m_lost) return;
  if (!HasWorldCallbacksDX12() || !PassNeededDX12(drawing.sequence, 2)) {
    return;
  }
  // The scene is the target: the world was drawn on it, and the interface follows.
  SetRenderTarget(nullptr);
  {
    const DirectScope direct(*this);
    if (m_lost) return;
    RunWorldCallbacksDX12(WorldContext());
  }
  RebindAfterCallback();
}

void DeviceDX12::RunStageCallbacks(unsigned stage) {
  const std::lock_guard<RenderLock> lock(m_lock);
  if (m_lost) return;
  if (!HasStageCallbacksDX12() || !PassNeededDX12(drawing.sequence, stage)) {
    return;
  }
  SetRenderTarget(nullptr);
  {
    const DirectScope direct(*this);
    if (m_lost) return;
    RunStageCallbacksDX12(WorldContext(), stage);
  }
  RebindAfterCallback();
}

D3D12_CPU_DESCRIPTOR_HANDLE DeviceDX12::TextureSrv(GpuResource* texture) {
  auto* resource = static_cast<DX12Texture*>(texture);
  const std::lock_guard<RenderLock> lock(m_lock);
  if (m_lost) return {};
  if (!resource || !resource->resource) resource = &m_white;
  // Sampling the scene: it has to hold this frame.
  if (resource == &m_scene) DemoteDirect();
  Transition(*resource, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
  D3D12_CPU_DESCRIPTOR_HANDLE srv = m_cpuSrvHeap->GetCPUDescriptorHandleForHeapStart();
  srv.ptr += SIZE_T(resource->srv) * m_srvSize;
  return srv;
}

bool DeviceDX12::RunDrawCallbacks(const void* command) {
  const std::lock_guard<RenderLock> lock(m_lock);
  if (m_lost) return false;
  // With the render thread, only the queues of a frame: the published state callbacks read belongs to it.
  if ((m_renderThread && !drawing.active) || !HasDrawCallbacks() || m_target || !DrawWantedDX12(command)) {
    return false;
  }
  // Still bound in the callback's list when the previous command was drawn by a callback and nothing since.
  const bool continued = m_rebind;
  bool drawn;
  {
    const DirectScope direct(*this);
    if (m_lost) return false;
    DX12Texture* texture = Bound(0);
    Transition(*texture, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
    D3D12_CPU_DESCRIPTOR_HANDLE textureSrv = m_cpuSrvHeap->GetCPUDescriptorHandleForHeapStart();
    textureSrv.ptr += SIZE_T(texture->srv) * m_srvSize;
    const DWORD* rs = state.render;
    const RendererDX12Draw draw = {command, texture->resource.Get(), textureSrv, continued, rs[D3DRS_ALPHATESTENABLE], rs[D3DRS_ALPHAFUNC], rs[D3DRS_ALPHAREF]};
    drawn = RunDrawCallbacksDX12(WorldContext(), draw);
  }
  if (drawn) {
    RebindAfterCallback();
  }
  return drawn;
}

RendererDX12WorldContext DeviceDX12::WorldContext() {
  // A callback registered during a direct frame: it gets the scene texture, with what was drawn so far.
  DemoteDirect();
  Transition(m_scene, D3D12_RESOURCE_STATE_RENDER_TARGET);
  D3D12_CPU_DESCRIPTOR_HANDLE rtv = m_rtvHeap->GetCPUDescriptorHandleForHeapStart();
  rtv.ptr += SIZE_T(m_scene.rtv) * m_rtvSize;
  D3D12_CPU_DESCRIPTOR_HANDLE depthSrv = m_cpuSrvHeap->GetCPUDescriptorHandleForHeapStart();
  depthSrv.ptr += SIZE_T(m_depth.srv) * m_srvSize;
  return {m_device.Get(), m_list, m_scene.resource.Get(), rtv, width, height, colorFormat, m_frame, FrameCount,
          m_depth.resource.Get(), m_dsvHeap->GetCPUDescriptorHandleForHeapStart(), depthSrv, &m_depth.state};
}

void DeviceDX12::RebindAfterCallback() {
  m_rebind = true;
}

void DeviceDX12::Rebind() {
  // The game needs its own state again: a callback's list ends here, and the game's next list starts with nothing
  // bound.
  if (m_callbackOpen && !m_direct) {
    CloseCallbackList();
    BeginGameList();
    m_rebind = true;
  }
  if (!m_rebind) {
    return;
  }
  m_rebind = false;
  OpBindRoot root;
  root.heap = m_gpuSrvHeap.Get();
  root.root = m_rootSignature.Get();
  Record(root);
  m_pipeline = nullptr;
  m_tableTextures[0] = m_tableTextures[1] = nullptr;
  m_targetBound = false;
  m_fastBound = false;
  ForgetInputBindings();
}

void DeviceDX12::BindConstants(const DrawConstants& constants, unsigned filter) {
  if (m_constantsBound && filter == m_boundFilter && std::memcmp(&constants, &m_boundConstants, sizeof(DrawConstants)) == 0) return;
  OpConstants op;
  static_assert(sizeof(op.values) == sizeof(DrawConstants));
  std::memcpy(op.values, &constants, sizeof(DrawConstants));
  // address[0] uses bits 0..8. Tag only the recorded copy; preserve the caller's cached state.
  op.values[offsetof(DrawConstants, address) / 4] |= filter << 16;
  m_boundFilter = filter;
  Record(op);
  m_boundConstants = constants;
  m_constantsBound = true;
}

void DeviceDX12::ForgetInputBindings() {
  m_constantsBound = false;
  m_boundTopology = D3D_PRIMITIVE_TOPOLOGY_UNDEFINED;
  m_boundVertexBase = m_boundIndexBase = 0;
  m_boundStride = 0;
}

void DeviceDX12::Blit(GpuResource& input, const RECT& from, const RECT& to) {
  auto& source = static_cast<DX12Texture&>(input);
  DX12Texture* const pointer = &source;
  if (Defer([this, pointer, from, to] { Blit(*pointer, from, to); })) return;
  const std::lock_guard<RenderLock> lock(m_lock);
  if (m_lost) return;
  struct Vertex {
    float x, y, z, rhw;
    DWORD diffuse, specular;
    float u, v;
  };
  const float sw = float(source.width);
  const float sh = float(source.height);
  // D3D9 pixel-edge coordinates: the shader's +0.5 lands these on the rectangle borders.
  const float left = float(to.left) - 0.5f;
  const float top = float(to.top) - 0.5f;
  const float right = float(to.right) - 0.5f;
  const float bottom = float(to.bottom) - 0.5f;
  const Vertex quad[4] = {
      {left, top, 0.0f, 1.0f, 0xFFFFFFFFu, 0, from.left / sw, from.top / sh},
      {right, top, 0.0f, 1.0f, 0xFFFFFFFFu, 0, from.right / sw, from.top / sh},
      {left, bottom, 0.0f, 1.0f, 0xFFFFFFFFu, 0, from.left / sw, from.bottom / sh},
      {right, bottom, 0.0f, 1.0f, 0xFFFFFFFFu, 0, from.right / sw, from.bottom / sh},
  };

  const bool stretched = (from.right - from.left) != (to.right - to.left) || (from.bottom - from.top) != (to.bottom - to.top);
  DrawConstants constants = {};
  constants.targetWidth = float(m_scene.width);
  constants.targetHeight = float(m_scene.height);
  constants.stage[0][0] = D3DTOP_SELECTARG1;
  constants.stage[0][1] = D3DTA_TEXTURE;
  constants.stage[0][2] = D3DTA_DIFFUSE;
  constants.stage[0][3] = D3DTOP_SELECTARG1;
  constants.stage[0][4] = D3DTA_TEXTURE;
  constants.stage[0][5] = D3DTA_DIFFUSE;
  constants.stage[1][0] = D3DTOP_DISABLE;
  constants.stage[1][3] = D3DTOP_DISABLE;
  constants.address[0] = D3DTADDRESS_CLAMP | (stretched ? 0x100u : 0u);
  constants.address[1] = D3DTADDRESS_CLAMP;
  constants.alphaFunction = D3DCMP_ALWAYS;
  constants.textureFactor = 0xFFFFFFFFu;

  DX12Texture* previous = m_target;
  SetRenderTarget(nullptr);
  DrawRaw(D3D_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP, 4, quad, 4, sizeof(Vertex), nullptr, std::uint32_t(D3DCULL_NONE) << keyCullShift, constants,
          &source, &m_white);
  SetRenderTarget(previous);
}

UINT DeviceDX12::AllocateDescriptor(std::vector<UINT>& free, UINT& next, UINT capacity) {
  if (!free.empty()) {
    const UINT index = free.back();
    free.pop_back();
    return index;
  }
  return next < capacity ? next++ : UINT(-1);
}

// Text balloons over characters (a skill name, a chat line) are 32x32 surfaces the game creates and destroys by the
// hundred when a crowd casts at once, each a new texture on the main thread. The pool keeps a reserve of them, made
// a few per frame while the game is calm, so a burst takes ready ones instead of creating a thousand at once.
void DeviceDX12::FillTextureReserve() {
  constexpr std::size_t perFrame = 4;
  // Topped up only while the game is calm: not within a second of a frame that took from the pool or released
  // textures (a burst), when a texture creation would only add to an already long frame.
  const ULONGLONG now = GetTickCount64();
  if (m_reserveTaken) {
    m_reserveTaken = false;
    m_reserveBusyUntil = now + 1000;
    return;
  }
  if (now < m_reserveBusyUntil) return;
  for (std::size_t made = 0; made < perFrame && m_reserveInPool < kReserveCount; ++made) {
    DX12Texture texture;
    if (!CreateTextureResource(kReserveSize, kReserveSize, false, texture)) return;
    m_texturePoolBytes += UINT64(kReserveSize) * kReserveSize * 4;
    ++m_reserveInPool;
    m_texturePool.insert(m_texturePool.begin(), std::move(texture));  // the oldest end: used after the released ones
  }
}

GpuResource* DeviceDX12::AllocateTexture(UINT w, UINT h, bool target) {
  auto texture = std::make_unique<DX12Texture>();
  return CreateTexture(w, h, target, *texture) ? texture.release() : nullptr;
}

bool DeviceDX12::CreateTexture(UINT textureWidth, UINT textureHeight, bool renderTarget, DX12Texture& output) {
  // A failure shows on the render thread: the texture then has no resource and samples white.
  DX12Texture* const pointer = &output;
  if (Defer([this, textureWidth, textureHeight, renderTarget, pointer] { CreateTexture(textureWidth, textureHeight, renderTarget, *pointer); }))
    return true;
  const std::lock_guard<RenderLock> lock(m_lock);
  if (m_lost) return false;
  if (&output != &m_scene) {
    // Newest first: a pooled texture keeps its views; its contents are rewritten before use (Commit, render).
    for (auto it = m_texturePool.rbegin(); it != m_texturePool.rend(); ++it) {
      if (it->width == textureWidth && it->height == textureHeight && (it->rtv != UINT(-1)) == renderTarget) {
        m_texturePoolBytes -= UINT64(it->width) * it->height * 4;
        m_reserveInPool -= IsReserveTexture(*it);
        output = std::move(*it);
        TrackTexture("Resource:Reuse", output, m_fenceValue + 1);
        m_texturePool.erase(std::next(it).base());
        if (m_gpuTimer) ++m_gpuTimer->texturesReused;
        m_reserveTaken = true;
        return true;
      }
    }
  }
  if (m_gpuTimer) {
    ++m_gpuTimer->texturesCreated;
    ++m_gpuTimer->createdSizes[(textureWidth << 16) | textureHeight];
  }
  return CreateTextureResource(textureWidth, textureHeight, renderTarget, output);
}

bool DeviceDX12::CreateTextureResource(UINT textureWidth, UINT textureHeight, bool renderTarget, DX12Texture& output) {
  D3D12_HEAP_PROPERTIES defaultHeap = HeapProperties(D3D12_HEAP_TYPE_DEFAULT);
  D3D12_RESOURCE_DESC desc = TextureDesc(textureWidth, textureHeight, colorFormat,
                                         renderTarget ? D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET : D3D12_RESOURCE_FLAG_NONE);
  // Startup and ClearDepth use opaque black; world fog can still override it. Offscreen targets clear to zero.
  D3D12_CLEAR_VALUE clear = {};
  clear.Format = colorFormat;
  if (&output == &m_scene) clear.Color[3] = 1.0f;
  LARGE_INTEGER createStart = {}, createEnd = {};
  if (m_gpuTimer) QueryPerformanceCounter(&createStart);
  ComPtr<ID3D12Resource> resource;
  if (FAILED(m_device->CreateCommittedResource(&defaultHeap, D3D12_HEAP_FLAG_NONE, &desc, D3D12_RESOURCE_STATE_COMMON,
                                               renderTarget ? &clear : nullptr, IID_PPV_ARGS(&resource)))) {
    return false;
  }
  if (m_gpuTimer) {
    QueryPerformanceCounter(&createEnd);
    LARGE_INTEGER frequency;
    QueryPerformanceFrequency(&frequency);
    m_gpuTimer->createMs += double(createEnd.QuadPart - createStart.QuadPart) * 1000.0 / double(frequency.QuadPart);
  }

  const UINT srv = AllocateDescriptor(m_freeSrv, m_nextSrv, cpuSrvCapacity);
  if (srv == UINT(-1)) {
    return false;
  }
  UINT rtv = UINT(-1);
  if (renderTarget) {
    rtv = AllocateDescriptor(m_freeRtv, m_nextRtv, rtvCapacity);
    if (rtv == UINT(-1)) {
      m_freeSrv.push_back(srv);
      return false;
    }
    D3D12_CPU_DESCRIPTOR_HANDLE handle = m_rtvHeap->GetCPUDescriptorHandleForHeapStart();
    handle.ptr += SIZE_T(rtv) * m_rtvSize;
    m_device->CreateRenderTargetView(resource.Get(), nullptr, handle);
  }
  CreateSrv(resource.Get(), nullptr, srv);

  output.resource = std::move(resource);
  output.state = D3D12_RESOURCE_STATE_COMMON;
  output.width = textureWidth;
  output.height = textureHeight;
  output.srv = srv;
  output.rtv = rtv;
  NameObject(output.resource.Get(), &output == &m_scene ? L"Scene" : L"Texture", srv, textureWidth, textureHeight);
  if (Diagnostics(DiagResources)) {
    TrackTexture("Resource:Create", output, m_fenceValue + 1);
    const UINT id = UINT(uintptr_t(output.resource.Get()));
    DiagStageDX12("Resource:Width/Height", id, (UINT64(textureWidth) << 32) | textureHeight);
    DiagStageDX12("Resource:BGRA8Bytes", id, m_device->GetResourceAllocationInfo(0, 1, &desc).SizeInBytes);
  }
  return true;
}

void DeviceDX12::ReleaseTexture(DX12Texture& texture) {
  const std::lock_guard<RenderLock> lock(m_lock);
  InvalidateScale(texture);
  if (&texture == m_target) {
    SetRenderTarget(nullptr);
  }
  if (m_tableTextures[0] == &texture || m_tableTextures[1] == &texture) {
    m_tableTextures[0] = m_tableTextures[1] = nullptr;
  }
  if (&texture == &m_scene) {
    // The scene keeps no pooled views: it is only released to be recreated at another size.
    FreeTextureDescriptors(texture);
    texture.srv = texture.rtv = UINT(-1);
  }
  if (texture.resource) {
    if (m_gpuTimer) ++m_gpuTimer->texturesReleased;
    TrackTexture("Resource:Retire", texture, m_fenceValue + 1);
    // Kept with its views until the GPU is done with this frame, then pooled (BeginRecording).
    m_frames[m_frame].retired.push_back(std::move(texture));
  } else {
    FreeTextureDescriptors(texture);
  }
  texture = DX12Texture();
}

void DeviceDX12::RetireTexture(const void* owner, GpuResource* input) {
  auto* texture = static_cast<DX12Texture*>(input);
  const auto retire = [this, owner, texture] {
    ReleaseTexture(*texture);
    if (owner) {
      const auto found = m_textureMap.find(owner);
      if (found != m_textureMap.end() && found->second == texture) m_textureMap.erase(found);
    }
    delete texture;
  };
  if (!DeferAfter(retire)) retire();
}

void DeviceDX12::MapTexture(const void* owner, GpuResource* texture) {
  if (!Defer([this, owner, texture] { m_textureMap[owner] = texture; })) m_textureMap[owner] = texture;
}

GpuResource* DeviceDX12::ResolveTexture(const void* owner) {
  if (!owner) return nullptr;
  if (!m_renderThread) return static_cast<PluginTexture*>(static_cast<CTexture*>(const_cast<void*>(owner)))->Resource();
  const auto found = m_textureMap.find(owner);
  return found != m_textureMap.end() ? found->second : nullptr;
}

void DeviceDX12::StartRenderThread() {
  if (m_renderThread) return;
  m_renderStop = false;
  m_renderThread = CreateThread(nullptr, 0, &RenderThreadMain, this, 0, &m_renderThreadId);
  if (!m_renderThread) LogDX12("RendererDX12: the render thread could not start; frames are drawn on the game's thread");
}

DWORD WINAPI DeviceDX12::RenderThreadMain(void* self) {
  static_cast<DeviceDX12*>(self)->RenderLoop();
  return 0;
}

void DeviceDX12::RenderLoop() {
  DiagStageDX12("RenderThread");
  for (;;) {
    AcquireSRWLockExclusive(&m_packetLock);
    while (!m_inFlight && !m_renderStop) SleepConditionVariableSRW(&m_packetWake, &m_packetLock, INFINITE, 0);
    if (!m_inFlight) {
      ReleaseSRWLockExclusive(&m_packetLock);
      return;
    }
    Packet& packet = m_packets[m_packetHead];
    ReleaseSRWLockExclusive(&m_packetLock);
    DiagnosticWork packetWork("Work:RenderPacket");
    for (auto& op : packet.ops) op();
    for (auto& op : packet.after) op();
    // Destroyed here (captures released on the render thread, as before); the vectors keep their capacity.
    packet.ops.clear();
    packet.after.clear();
    AcquireSRWLockExclusive(&m_packetLock);
    m_packetHead ^= 1;
    --m_inFlight;
    ReleaseSRWLockExclusive(&m_packetLock);
    WakeAllConditionVariable(&m_packetDone);
  }
}

void DeviceDX12::StopRenderThread() {
  if (!m_renderThread) return;
  SubmitPacket();
  AcquireSRWLockExclusive(&m_packetLock);
  m_renderStop = true;
  ReleaseSRWLockExclusive(&m_packetLock);
  WakeAllConditionVariable(&m_packetWake);
  DiagnosticWork work("Work:RenderJoin", 0);
  WaitForSingleObject(m_renderThread, INFINITE);
  CloseHandle(m_renderThread);
  m_renderThread = nullptr;
  m_renderThreadId = 0;
  AcquireSRWLockExclusive(&m_packetLock);
  for (const HANDLE event : m_syncEvents) CloseHandle(event);
  m_syncEvents.clear();
  ReleaseSRWLockExclusive(&m_packetLock);
}

bool DeviceDX12::Defer(std::function<void()> op) {
  if (!Deferring()) return false;
  AcquireSRWLockExclusive(&m_buildLock);
  m_building.ops.push_back(std::move(op));
  // A map load uploads hundreds of textures between two frames: they go on without waiting for the next Present.
  const bool full = m_building.ops.size() >= 4096;
  ReleaseSRWLockExclusive(&m_buildLock);
  if (full) SubmitPacket();
  return true;
}

bool DeviceDX12::DeferAfter(std::function<void()> op) {
  if (!Deferring()) return false;
  AcquireSRWLockExclusive(&m_buildLock);
  m_building.after.push_back(std::move(op));
  ReleaseSRWLockExclusive(&m_buildLock);
  return true;
}

void DeviceDX12::FrameDrawn(unsigned sequence) {
  AcquireSRWLockExclusive(&m_packetLock);
  m_drawnFrames = sequence + 1;
  ReleaseSRWLockExclusive(&m_packetLock);
  WakeAllConditionVariable(&m_packetDone);
}

void DeviceDX12::WaitDrawn(unsigned frames) {
  DiagnosticWork work("Work:WaitDrawn");
  if (!m_renderThread) return;
  AcquireSRWLockExclusive(&m_packetLock);
  const bool waiting = m_drawnFrames < frames;
  ReleaseSRWLockExclusive(&m_packetLock);
  if (!waiting) return;
  // Don't wait for a whole packet (including Present) just to wait for Draw.
  // If both slots are busy, a pending draw still needs submitting when space opens.
  AcquireSRWLockShared(&m_buildLock);
  const bool pending = !m_building.ops.empty() || !m_building.after.empty();
  ReleaseSRWLockShared(&m_buildLock);
  if (pending) SubmitPacket();
  LARGE_INTEGER start, end;
  QueryPerformanceCounter(&start);
  AcquireSRWLockExclusive(&m_packetLock);
  while (m_drawnFrames < frames && !m_renderStop) SleepConditionVariableSRW(&m_packetDone, &m_packetLock, INFINITE, 0);
  ReleaseSRWLockExclusive(&m_packetLock);
  QueryPerformanceCounter(&end);
  InterlockedExchangeAdd64(&m_waitTicks, end.QuadPart - start.QuadPart);
}

void DeviceDX12::SubmitPacket() {
  DiagnosticWork work("Work:SubmitPacket");
  if (!m_renderThread) return;
  // Packets are handed over in the order they were taken: both under m_packetLock.
  AcquireSRWLockExclusive(&m_packetLock);
  if (m_inFlight >= 2 && !m_renderStop) {
    LARGE_INTEGER start, end;
    QueryPerformanceCounter(&start);
    while (m_inFlight >= 2 && !m_renderStop) SleepConditionVariableSRW(&m_packetDone, &m_packetLock, INFINITE, 0);
    QueryPerformanceCounter(&end);
    InterlockedExchangeAdd64(&m_waitTicks, end.QuadPart - start.QuadPart);
  }
  if (m_renderStop) {
    ReleaseSRWLockExclusive(&m_packetLock);
    return;
  }
  AcquireSRWLockExclusive(&m_buildLock);
  const bool empty = m_building.ops.empty() && m_building.after.empty();
  if (!empty) {
    Packet& tail = m_packets[m_packetHead ^ m_inFlight];
    tail.ops.swap(m_building.ops);
    tail.after.swap(m_building.after);
    ++m_inFlight;
  }
  ReleaseSRWLockExclusive(&m_buildLock);
  ReleaseSRWLockExclusive(&m_packetLock);
  if (!empty) WakeConditionVariable(&m_packetWake);
}

void DeviceDX12::SyncCall(const std::function<void()>& call) {
  if (!Deferring()) {
    call();
    return;
  }
  // Auto-reset: the single wait consumes the single SetEvent, so the event goes back to the pool unsignalled.
  HANDLE done = nullptr;
  AcquireSRWLockExclusive(&m_packetLock);
  if (!m_syncEvents.empty()) {
    done = m_syncEvents.back();
    m_syncEvents.pop_back();
  }
  ReleaseSRWLockExclusive(&m_packetLock);
  if (!done) done = CreateEventA(nullptr, FALSE, FALSE, nullptr);
  if (!done) {
    LogDX12("RendererDX12: SyncCall could not create an event (%lu)", GetLastError());
    return;
  }
  Defer([&call, done] {
    call();
    SetEvent(done);
  });
  SubmitPacket();
  DiagnosticWork work("Work:DeferredWait", 0);
  WaitForSingleObject(done, INFINITE);
  AcquireSRWLockExclusive(&m_packetLock);
  m_syncEvents.push_back(done);
  ReleaseSRWLockExclusive(&m_packetLock);
}

void DeviceDX12::DropRetired(Frame& frame) {
  for (const DX12Texture& texture : frame.retired) FreeTextureDescriptors(texture);
  frame.retired.clear();
}

void DeviceDX12::FreeTextureDescriptors(const DX12Texture& texture) {
  TrackTexture("Resource:FreeDescriptors", texture, m_fenceValue);
  // Only textures no recorded or in-flight frame samples get here (retired ones after their frame's fence, pooled ones,
  // or with the GPU idle), so the persistent shader-visible copy at the index may be overwritten by its next owner.
  if (texture.srv != UINT(-1)) m_freeSrv.push_back(texture.srv);
  if (texture.rtv != UINT(-1)) m_freeRtv.push_back(texture.rtv);
}

void DeviceDX12::CreateSrv(ID3D12Resource* resource, const D3D12_SHADER_RESOURCE_VIEW_DESC* desc, UINT srv) {
  D3D12_CPU_DESCRIPTOR_HANDLE handle = m_cpuSrvHeap->GetCPUDescriptorHandleForHeapStart();
  handle.ptr += SIZE_T(srv) * m_srvSize;
  m_device->CreateShaderResourceView(resource, desc, handle);
  // The persistent mirror (transientSrvBase): written directly, the index is not in use by any frame (see above).
  handle = m_gpuSrvHeap->GetCPUDescriptorHandleForHeapStart();
  handle.ptr += SIZE_T(srv) * m_srvSize;
  m_device->CreateShaderResourceView(resource, desc, handle);
}

// A glyph tile includes its background and outlines: no assumptions about language, GDI
// shaping or color keys. GPU copies stay ordered on the same direct queue as the draws.
bool DeviceDX12::CopyGlyphTile(DX12Texture& texture, const std::uint32_t* pixels, UINT pitch, UINT& index) {
  if (m_glyphUnavailable) return false;
  if (!m_glyphSlots) {
    if (!CreateTextureResource(1024, 1024, false, m_glyphAtlas)) {
      m_glyphUnavailable = true;
      return false;
    }
    m_glyphSlots = std::make_unique<GlyphSlot[]>(1024);
  }
  // Sparse fingerprint selects a slot only. The byte comparison decides identity.
  unsigned hash = 2166136261u;
  for (UINT row = 0; row < 32; ++row) {
    const auto* line = pixels + row * pitch;
    for (UINT col = row % 3; col < 32; col += 3) hash = (hash ^ line[col]) * 16777619u;
  }
  index = (hash ^ (hash >> 12)) & 1023;
  GlyphSlot& slot = m_glyphSlots[index];
  bool hit = slot.occupied;
  for (UINT row = 0; hit && row < 32; ++row)
    hit = std::memcmp(slot.pixels + row * 32, pixels + row * pitch, 32 * sizeof(*pixels)) == 0;
  if (!hit) {
    for (UINT row = 0; row < 32; ++row)
      std::memcpy(slot.pixels + row * 32, pixels + row * pitch, 32 * sizeof(*pixels));
    slot.occupied = false;
    return false;
  }
  Transition(m_glyphAtlas, D3D12_RESOURCE_STATE_COPY_SOURCE);
  Transition(texture, D3D12_RESOURCE_STATE_COPY_DEST);
  const UINT left = (index % 32) * 32, top = (index / 32) * 32;
  OpCopyRegion op = {};
  op.type = OpType::CopyRegion;
  op.destination.pResource = texture.resource.Get();
  op.source.pResource = m_glyphAtlas.resource.Get();
  op.hasBox = TRUE;
  op.box = {left, top, 0, left + 32, top + 32, 1};
  Record(op);
  return true;
}

void DeviceDX12::RememberGlyphTile(DX12Texture& texture, UINT index) {
  Transition(texture, D3D12_RESOURCE_STATE_COPY_SOURCE);
  Transition(m_glyphAtlas, D3D12_RESOURCE_STATE_COPY_DEST);
  OpCopyRegion op = {};
  op.type = OpType::CopyRegion;
  op.x = (index % 32) * 32;
  op.y = (index / 32) * 32;
  op.destination.pResource = m_glyphAtlas.resource.Get();
  op.source.pResource = texture.resource.Get();
  Record(op);
  m_glyphSlots[index].occupied = true;
}

void DeviceDX12::UploadTexture(GpuResource& output, const std::uint32_t* pixels, UINT pitchPixels, UINT x, UINT y, UINT copyWidth, UINT copyHeight) {
  if (Diagnostics()) DiagStageDX12("Runtime:Upload", UINT(uintptr_t(&output)), (UINT64(copyWidth) << 32) | copyHeight);
  auto& texture = static_cast<DX12Texture&>(output);
  if (Deferring()) {
    if (copyWidth == 0 || copyHeight == 0) return;
    // The pixels are the caller's: copied now, uploaded in order on the render thread.
    std::vector<std::uint32_t> copy(SIZE_T(copyWidth) * copyHeight);
    for (UINT row = 0; row < copyHeight; ++row) {
      std::memcpy(copy.data() + SIZE_T(row) * copyWidth, pixels + SIZE_T(row) * pitchPixels, copyWidth * 4);
    }
    DX12Texture* const pointer = &texture;
    Defer([this, pointer, copy = std::move(copy), x, y, copyWidth, copyHeight] {
      UploadTexture(*pointer, copy.data(), copyWidth, x, y, copyWidth, copyHeight);
    });
    return;
  }
  const std::lock_guard<RenderLock> lock(m_lock);
  if (m_lost) return;
  if (!texture.resource || copyWidth == 0 || copyHeight == 0) {
    return;
  }
  InvalidateScale(texture);
  UINT glyph = UINT(-1);
  if (fastEnabled && m_optimized && x == 0 && y == 0 && copyWidth == 32 && copyHeight == 32 &&
      IsReserveTexture(texture) && CopyGlyphTile(texture, pixels, pitchPixels, glyph)) return;
  const UINT rowPitch = (copyWidth * 4 + D3D12_TEXTURE_DATA_PITCH_ALIGNMENT - 1) & ~(D3D12_TEXTURE_DATA_PITCH_ALIGNMENT - 1);
  const Allocation memory = Allocate(UINT64(rowPitch) * copyHeight, D3D12_TEXTURE_DATA_PLACEMENT_ALIGNMENT);
  if (!memory.cpu) return;
  for (UINT row = 0; row < copyHeight; ++row) {
    std::memcpy(memory.cpu + SIZE_T(row) * rowPitch, pixels + SIZE_T(row) * pitchPixels, copyWidth * 4);
  }

  OpCopyRegion op = {};
  op.type = OpType::CopyRegion;
  op.x = x;
  op.y = y;
  op.destination.pResource = texture.resource.Get();
  op.destination.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
  op.source.pResource = memory.buffer;
  op.source.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
  op.source.PlacedFootprint.Offset = memory.offset;
  op.source.PlacedFootprint.Footprint = {colorFormat, copyWidth, copyHeight, 1, rowPitch};
  Transition(texture, D3D12_RESOURCE_STATE_COPY_DEST);
  Record(op);
  ++m_driverFrame.uploads;
  m_driverFrame.uploadBytes += UINT64(copyWidth) * copyHeight * 4;
  if (glyph != UINT(-1)) RememberGlyphTile(texture, glyph);
}

void DeviceDX12::CopyTexture(DX12Texture& destination, DX12Texture& source) {
  DX12Texture* const to = &destination;
  DX12Texture* const from = &source;
  if (Defer([this, to, from] { CopyTexture(*to, *from); })) return;
  const std::lock_guard<RenderLock> lock(m_lock);
  if (m_lost) return;
  if (!destination.resource || !source.resource || &destination == &source) {
    return;
  }
  // The scene texture read, or written in part: it has to hold this frame first. Overwritten whole: no copy needed.
  if (&source == &m_scene || &destination == &m_scene) {
    DemoteDirect(&source == &m_scene || destination.width > source.width || destination.height > source.height);
  }
  Transition(source, D3D12_RESOURCE_STATE_COPY_SOURCE);
  InvalidateScale(destination);
  Transition(destination, D3D12_RESOURCE_STATE_COPY_DEST);
  if (destination.width == source.width && destination.height == source.height) {
    Record(OpCopyResource{OpType::CopyResource, destination.resource.Get(), source.resource.Get()});
    return;
  }
  OpCopyRegion op = {};
  op.type = OpType::CopyRegion;
  op.destination.pResource = destination.resource.Get();
  op.destination.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
  op.source.pResource = source.resource.Get();
  op.source.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
  op.hasBox = TRUE;
  op.box = {0, 0, 0, std::min(destination.width, source.width), std::min(destination.height, source.height), 1};
  Record(op);
}

std::vector<std::uint32_t> DeviceDX12::ReadScene() {
  if (Deferring()) {
    std::vector<std::uint32_t> pixels;
    SyncCall([&] { pixels = ReadScene(); });
    return pixels;
  }
  const std::lock_guard<RenderLock> lock(m_lock);
  if (m_lost) return {};
  const UINT rowPitch = (width * 4 + D3D12_TEXTURE_DATA_PITCH_ALIGNMENT - 1) & ~(D3D12_TEXTURE_DATA_PITCH_ALIGNMENT - 1);
  D3D12_HEAP_PROPERTIES readbackHeap = HeapProperties(D3D12_HEAP_TYPE_READBACK);
  D3D12_RESOURCE_DESC desc = BufferDesc(UINT64(rowPitch) * height);
  ComPtr<ID3D12Resource> readback;
  if (FAILED(m_device->CreateCommittedResource(&readbackHeap, D3D12_HEAP_FLAG_NONE, &desc, D3D12_RESOURCE_STATE_COPY_DEST, nullptr,
                                               IID_PPV_ARGS(&readback)))) {
    return {};
  }

  OpCopyRegion op = {};
  op.type = OpType::CopyRegion;
  op.destination.pResource = readback.Get();
  op.destination.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
  op.destination.PlacedFootprint.Footprint = {colorFormat, width, height, 1, rowPitch};
  // A direct frame moves to the scene texture, with what it drew so far; the next frames stay there (screenshots and
  // locks come in runs). Nothing drawn yet after a direct frame: its back buffer is discarded, the scene texture
  // holds the last frame drawn there.
  DemoteDirect();
  // The last frame went straight to a back buffer the swap chain has discarded since, and this one drew nothing yet:
  // no copy of it exists. Nothing is returned rather than an older frame; the hold keeps the next frames readable.
  if (m_sceneStale) return {};
  op.source.pResource = m_scene.resource.Get();
  op.source.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
  Transition(m_scene, D3D12_RESOURCE_STATE_COPY_SOURCE);
  Record(op);
  if (!Flush()) return {};

  std::vector<std::uint32_t> pixels(SIZE_T(width) * height);
  const D3D12_RANGE range = {0, SIZE_T(desc.Width)};
  void* mapped = nullptr;
  if (SUCCEEDED(readback->Map(0, &range, &mapped))) {
    const std::uint8_t* rows = static_cast<const std::uint8_t*>(mapped);
    for (UINT row = 0; row < height; ++row) {
      std::memcpy(&pixels[SIZE_T(row) * width], rows + SIZE_T(row) * rowPitch, SIZE_T(width) * 4);
    }
    const D3D12_RANGE written = {0, 0};
    readback->Unmap(0, &written);
  }
  return pixels;
}

void DeviceDX12::WriteScene(const std::uint32_t* pixels) {
  if (Deferring()) {
    SyncCall([&] { WriteScene(pixels); });
    return;
  }
  const std::lock_guard<RenderLock> lock(m_lock);
  if (m_lost) return;
  // Overwritten whole: nothing of a direct frame to keep, but the frame goes on in the scene texture.
  DemoteDirect(false);
  m_sceneStale = false;
  UploadTexture(m_scene, pixels, width, 0, 0, width, height);
}

// ---------------------------------------------------------------------------------------------------------------------
#include "SpriteScaling.inc"

// FastDraw

ID3D12PipelineState* DeviceDX12::FastPipeline(std::uint32_t key, PsoCacheDX12::Kind kind) {
  auto& cache = kind == PsoCacheDX12::Kind::Billboard ? m_billboardPipelines : m_spritePipelines;
  const auto found = cache.find(key);
  if (found != cache.end()) return found->second.Get();
  ComPtr<ID3D12PipelineState> pipeline = m_psoCache.Take(kind, key);
  if (!pipeline) pipeline = BuildPipeline(kind, key);
  ID3D12PipelineState* result = pipeline.Get();
  cache.emplace(key, std::move(pipeline));
  return result;
}

void DeviceDX12::BindFastTable() {
  if (m_fastBound) return;
  OpTable table;
  table.index = 3;
  table.table = m_gpuSrvHeap->GetGPUDescriptorHandleForHeapStart();
  Record(table);
  m_fastBound = true;
}

UINT DeviceDX12::FrameSlot(const DX12Texture& texture) {
  return texture.srv;
}

bool DeviceDX12::Sprites(const SpriteQuad* quads, UINT count, std::uint32_t key, const DrawConstants& constants) {
  return SubmitSprites(quads, count, key, constants, false);
}

template <class Sprite>
bool DeviceDX12::SubmitSprites(const Sprite* quads, UINT count, std::uint32_t key, const DrawConstants& constants,
                               bool paired) {
  const std::lock_guard<RenderLock> lock(m_lock);
  if (!m_fastReady || m_lost || !quads || count == 0 || m_target) return false;
  if (Diagnostics()) DiagStageDX12("Runtime:Sprites", key, count);
  // Both layouts' pipelines are resolved before anything is recorded, so a failure still falls back to plain draws.
  ID3D12PipelineState* const billboardPipeline = FastPipeline(key, PsoCacheDX12::Kind::Billboard);
  ID3D12PipelineState* const spritePipeline = FastPipeline(key, PsoCacheDX12::Kind::Sprite);
  ID3D12PipelineState* const billboardTranslucent = paired ? FastPipeline(key & ~keyZWrite, PsoCacheDX12::Kind::Billboard) : nullptr;
  ID3D12PipelineState* const spriteTranslucent = paired ? FastPipeline(key & ~keyZWrite, PsoCacheDX12::Kind::Sprite) : nullptr;
  if (!billboardPipeline || !spritePipeline || (paired && (!billboardTranslucent || !spriteTranslucent))) return false;
  Rebind();
  // Sized for full sprites, so a batch that turns out not to be all billboards is rewritten in place.
  const Allocation memory = Allocate(UINT64(count) * kSpriteStride, 16);
  if (!memory.cpu) return false;
  const UINT white = FrameSlot(m_white);
  const bool scale = m_spriteScaler != SpriteScaler::Sharp && constants.stage[1][0] <= 1 && !(key & keyTextureTarget);
  // Sorted actors repeat a sprite page: its state and slot are looked up once per run of one texture.
  const GpuResource* lastTexture = nullptr;
  UINT lastSlot = white, secondSlot = white;
  const auto slotOf = [&](GpuResource* resource) {
    if (resource == lastTexture) return lastSlot;
    lastTexture = resource;
    auto* texture = static_cast<DX12Texture*>(resource);
    if (!texture || !texture->resource) texture = &m_white;
    Transition(*texture, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
    lastSlot = texture == &m_white ? white : FrameSlot(*texture);
    if (scale) {
      auto* page = ScaledSprite(*texture);
      secondSlot = page ? FrameSlot(*page) : lastSlot;
    }
    return lastSlot;
  };
  // Sprites read in place lie scattered over the frame's pools: each is tested and written in one pass over its
  // vertices, with the vertices a few sprites ahead already on their way into the cache.
  constexpr UINT kAhead = 8;
  bool compact = true;
  auto* billboards = reinterpret_cast<BillboardInstance*>(memory.cpu);
  for (UINT i = 0; i < count; ++i) {
    if (i + kAhead < count) _mm_prefetch(reinterpret_cast<const char*>(SpriteVertices(quads[i + kAhead])), _MM_HINT_T0);
    const SpriteQuad::Vertex* const vertices = SpriteVertices(quads[i]);
    if (!Billboard(vertices)) {
      compact = false;
      break;
    }
    const BillboardInstance item{vertices[0], vertices[3], slotOf(SpriteTexture(quads[i])), secondSlot};
    std::memcpy(billboards + i, &item, sizeof(item));
  }
  if (!compact) {
    auto* instances = reinterpret_cast<SpriteInstance*>(memory.cpu);
    for (UINT i = 0; i < count; ++i) {
      if (i + kAhead < count) _mm_prefetch(reinterpret_cast<const char*>(SpriteVertices(quads[i + kAhead])), _MM_HINT_T0);
      auto& instance = instances[i];
      std::memcpy(instance.vertices, SpriteVertices(quads[i]), sizeof(instance.vertices));
      instance.textures[0] = slotOf(SpriteTexture(quads[i]));
      instance.textures[1] = secondSlot;
    }
  }
  const UINT stride = compact ? sizeof(BillboardInstance) : kSpriteStride;
  ID3D12PipelineState* const pipeline = compact ? billboardPipeline : spritePipeline;
  ID3D12PipelineState* const translucent = compact ? billboardTranslucent : spriteTranslucent;
  // The target may have changed state through a texture transition (the scene sampled by nothing here): bound again.
  BindFastTable();
  BindTarget();
  if (pipeline != m_pipeline) {
    Record(OpPipeline{OpType::Pipeline, pipeline});
    m_pipeline = pipeline;
  }
  const unsigned filter = scale ? 3u : (key & keyTextureTarget) ? 0u : (m_magnification & spriteFilter);
  BindConstants(constants, filter);
  if (m_boundTopology != D3D_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP) {
    Record(OpTopology{OpType::Topology, D3D_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP});
    m_boundTopology = D3D_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP;
  }
  Record(OpVertexBuffer{OpType::VertexBuffer, {memory.gpu, count * stride, stride}});
  m_boundVertexBase = 0;  // not an upload page base: the next legacy draw binds its page again
  m_boundStride = 0;
  Record(OpDrawInstances{OpType::DrawInstances, 4, count, 0});
  if (paired) {
    // All depth writers must precede all translucent sprites. Keep the instance buffer bound.
    if (translucent != m_pipeline) {
      Record(OpPipeline{OpType::Pipeline, translucent});
      m_pipeline = translucent;
    }
    DrawConstants alpha = constants;
    alpha.alphaFunction = D3DCMP_LESS;
    BindConstants(alpha, filter);
    Record(OpDrawInstances{OpType::DrawInstances, 4, count, 0});
  }
  if (m_counts) {
    m_counts->sprites += count * (paired ? 2 : 1);
    m_counts->spriteBatches += paired ? 2 : 1;
  }
  return true;
}
template bool DeviceDX12::SubmitSprites(const SpriteQuad*, UINT, std::uint32_t, const DrawConstants&, bool);
template bool DeviceDX12::SubmitSprites(const SpriteSource*, UINT, std::uint32_t, const DrawConstants&, bool);
