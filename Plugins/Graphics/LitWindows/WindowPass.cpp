#include "WindowPass.h"

#include "WindowLights.h"
#include "WindowMask.h"
#include "RoPlugin.h"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <unordered_map>

namespace litwindows {
  namespace {
    using namespace reshade::api;

    const char kSource[] = R"(
// k[0]: projection scale and centre in pixels (including the game's half pixel).
// k[1]: inverse target size, depth offset and scale. k[2].x selects the rectangle to draw.
uniform float4 k[3];
texture MaskTexture { Format = RGBA8; };
texture DepthTexture { Format = R32F; };
texture PlaneTexture { Format = RGBA32F; };
texture HistoryTexture { Format = R32F; };
sampler GlassMask { Texture = MaskTexture; AddressU = WRAP; AddressV = WRAP; MinFilter = LINEAR; MagFilter = LINEAR; MipFilter = POINT; };
sampler Depth { Texture = DepthTexture; AddressU = CLAMP; AddressV = CLAMP; MinFilter = POINT; MagFilter = POINT; MipFilter = POINT; };
sampler Planes { Texture = PlaneTexture; AddressU = CLAMP; AddressV = CLAMP; MinFilter = POINT; MagFilter = POINT; MipFilter = POINT; };
sampler History { Texture = HistoryTexture; AddressU = CLAMP; AddressV = CLAMP; MinFilter = POINT; MagFilter = POINT; MipFilter = POINT; };

float DepthAt(float2 uv) { return tex2Dlod(Depth, float4(uv, 0.0, 0.0)).r; }
float Decode(float z) { return k[1].z / max(1.0 - z / k[1].w, 0.000001); }
float2 Project(float3 p) { return (p.xy * k[0].xy / p.z + k[0].zw) * k[1].xy; }

struct PaneOut { float4 position : SV_Position; float3 uvz : TEXCOORD0; float4 lamp : TEXCOORD1; };
PaneOut VSPane(float3 p : TEXCOORD0, float2 uv : TEXCOORD1, float4 lamp : TEXCOORD2) {
  // Bias Z only, never shift the painted bars. Keep w = view z for perspective-correct UVs and pane depth.
  float2 screen = (p.xy * k[0].xy + p.z * k[0].zw) * k[1].xy;
  float depth = k[1].w * (1.0 - k[1].z / max(0.001, p.z - 0.05));
  PaneOut o;
  o.position = float4((2.0 * screen - p.z) * float2(1.0, -1.0), depth * p.z, p.z);
  o.uvz = float3(uv, p.z);
  o.lamp = lamp;
  return o;
}
float4 PSGlass(PaneOut i) : SV_Target {
  float4 mask = tex2D(GlassMask, i.uvz.xy);
  return float4(saturate(4.0 * mask.r * i.lamp.rgb), 0.65 * mask.a * i.lamp.a);
}
// The grade runs after sprites. Record only the visible pane and its depth so it can reject any newer occluder.
float4 PSKeep(PaneOut i) : SV_Target {
  float a = tex2D(GlassMask, i.uvz.xy).a * i.lamp.a;
  float2 uv = (i.position.xy + RENDERLAYER_PIXEL_OFFSET) * k[1].xy;
  if (a <= 0.0 || Decode(DepthAt(uv)) < i.uvz.z - 0.05) discard;
  return float4(0.85 * a, i.uvz.z, 0.0, 1.0);
}
float4 PSFirefly(PaneOut i) : SV_Target {
  float2 uv = (i.position.xy + RENDERLAYER_PIXEL_OFFSET) * k[1].xy;
  if (Decode(DepthAt(uv)) < i.uvz.z) discard;
  float r2 = dot(i.uvz.xy, i.uvz.xy);
  float3 tint = lerp(float3(0.68, 0.94, 0.22), float3(1.0, 0.81, 0.24), i.lamp.y);
  float3 core = lerp(tint, float3(1.0, 1.0, 0.74), 0.38) * exp(-44.0 * r2);
  float halo = (0.21 * exp(-10.0 * r2) + 0.075 * exp(-3.5 * r2)) * saturate(1.0 - r2);
  return float4((core + tint * halo) * i.lamp.x, 1.0);
}
technique Glass {
  pass {
    VertexShader = VSPane; PixelShader = PSGlass;
    BlendEnable = true; SrcBlend = ONE; DestBlend = INVSRCALPHA; RenderTargetWriteMask = 7;
  }
  pass { VertexShader = VSPane; PixelShader = PSKeep; }
  pass {
    VertexShader = VSPane; PixelShader = PSFirefly;
    BlendEnable = true; SrcBlend = INVDESTCOLOR; DestBlend = ONE; RenderTargetWriteMask = 7;
  }
}

// One vertex list serves the pools, visibility measurements and halos. The latter two draw all lamps at once.
struct LightOut {
  float4 position : SV_Position;
  float4 origin : TEXCOORD0; // view space, size
  float4 t : TEXCOORD1;      // tangent, level
  float4 b : TEXCOORD2;      // up, warmth
  float4 n : TEXCOORD3;      // normal, history u
  float4 data : TEXCOORD4;   // signed corner, reach, easing
  float2 span : TEXCOORD5;   // pane width and height in world units
};
LightOut VSLight(float2 corner : TEXCOORD0, float4 origin : TEXCOORD1, float4 t : TEXCOORD2,
                 float4 b : TEXCOORD3, float4 n : TEXCOORD4, float4 extra : TEXCOORD5) {
  float2 xy = corner;
  if (k[2].x == 0.0) {
    // Bound a view-space box by the more extreme projection of its near and far corners.
    float r = extra.x;
    float2 edge = origin.xy * k[0].xy + corner * abs(k[0].xy) * r;
    float2 extent = max(corner * edge / max(k[1].z, origin.z - r), corner * edge / max(k[1].z, origin.z + r));
    xy = ((k[0].zw + corner * extent) * k[1].xy * 2.0 - 1.0) * float2(1.0, -1.0);
  } else if (k[2].x == 2.0) {
    xy.x = n.w * 2.0 - 1.0 + corner.x / 144.0;
  } else if (k[2].x >= 3.0) {
    float3 pane = origin.xyz - n.xyz;
    float2 radius = 1.6 * origin.w * abs(k[0].xy) * k[1].xy / pane.z;
    xy = (Project(pane) + corner * radius) * 2.0 - 1.0;
    xy.y = -xy.y;
  }
  LightOut o;
  o.position = float4(xy, 0.0, 1.0);
  o.origin = origin; o.t = t; o.b = b; o.n = n; o.data = float4(corner, extra.xy);
  o.span = max(extra.zw, 0.15 * origin.w);
  return o;
}
float3 LightColor(LightOut i) { return i.t.w * float3(1.0, 0.78 + 0.06 * i.b.w, 0.30 + 0.08 * i.b.w); }
float3 ViewPoint(float2 pixel, float z) { return float3((pixel - k[0].zw) / k[0].xy, 1.0) * Decode(z); }
float3 Derivative(float3 p, float2 pixel, float2 delta) {
  float3 a = p - ViewPoint(pixel - delta, DepthAt((pixel - delta) * k[1].xy));
  float3 b = ViewPoint(pixel + delta, DepthAt((pixel + delta) * k[1].xy)) - p;
  return abs(a.z) < abs(b.z) ? a : b;
}
float Unblocked(float2 uv, float3 l) {
  float4 plane = tex2Dlod(Planes, float4(uv, 0.0, 0.0));
  return dot(plane.xyz, l) - plane.w < 0.1 ? 1.0 : 0.0;
}
float Reached(float3 l, float size) {
  float d = length(l);
  float2 uv = 0.5 + 0.5 * l.xy / max(d + l.z, 0.001);
  // Filter the comparisons, not the planes. A separate texture per tile clamps even outer taps to this lamp.
  float2 texel = uv * 64.0 - 0.5;
  float2 f = frac(texel);
  float2 base = (floor(texel) + 0.5) / 64.0;
  float2 stepUV = float2(1.0 / 64.0, 0.0);
  float a = lerp(Unblocked(base, l), Unblocked(base + stepUV.xy, l), f.x);
  float b = lerp(Unblocked(base + stepUV.yx, l), Unblocked(base + stepUV.xx, l), f.x);
  float2 spread = float2(0.9, 0.43589) * min(0.06, 0.075 * size / max(d, 0.001));
  float2 across = float2(-spread.y, spread.x);
  float ring = Unblocked(uv + spread, l) + Unblocked(uv - spread, l) + Unblocked(uv + across, l) + Unblocked(uv - across, l);
  return 0.5 * lerp(a, b, f.y) + 0.125 * ring;
}
float4 PSPool(LightOut i) : SV_Target {
  float2 pixel = i.position.xy + RENDERLAYER_PIXEL_OFFSET;
  float z = DepthAt(pixel * k[1].xy);
  float3 p = ViewPoint(pixel, z);
  float3 v = p - i.origin.xyz;
  float d2 = dot(v, v), reach = i.data.z;
  if (z >= 1.0 || d2 >= reach * reach) discard;
  float3 dx = Derivative(p, pixel, float2(1.0, 0.0));
  float3 dy = Derivative(p, pixel, float2(0.0, 1.0));
  float3 normal = cross(dx, dy);
  normal *= (dot(normal, p) > 0.0 ? -1.0 : 1.0) * rsqrt(max(dot(normal, normal), 1e-20));
  float d = sqrt(max(d2, 0.000001));
  float fall = 1.0 - d / reach;
  fall *= fall * (0.5 + 0.5 / (1.0 + d2 / (0.15 * reach * reach)));
  float3 local = float3(dot(v, i.t.xyz), dot(v, i.b.xyz), dot(v, i.n.xyz));
  float3 facing = float3(dot(normal, i.t.xyz), dot(normal, i.b.xyz), dot(normal, i.n.xyz));
  float cone = saturate(1.4 * local.z / d + 0.05);
  // A finite opening throws a widening fan down the street. Keep diffuse bounce outside
  // the fan, but let the same occlusion tile shadow both components.
  float forward = max(local.z, 0.0);
  float2 aperture = (local.xy + float2(0.0, 0.43 * forward)) / (0.55 * i.span + float2(0.48, 0.82) * forward);
  float2 edge = 1.0 - smoothstep(float2(0.62, 0.62), float2(1.52, 1.52), abs(aperture));
  float pool = fall * cone * saturate(-dot(normal, v) / d) * (0.58 + 0.66 * edge.x * edge.y);
  if (pool > 0.0) pool *= Reached(local + 0.3 * facing, i.origin.w);
  // The wall itself is one unit behind the origin. Restrict its glow to the flush facade, below the sill.
  float2 wall = (local.xy + float2(0.0, 0.48 * i.span.y)) / (0.76 * i.span + 0.29 * i.origin.w);
  float glow = exp(-2.8 * dot(wall, wall)) * saturate(1.0 - abs(local.z + 1.0)) * smoothstep(0.90, 0.99, facing.z);
  // Accumulate incident light, not already tone-mapped stone. Red-weighted depth lets the final
  // pass reject a foreground sprite even where several lights overlap.
  float3 energy = LightColor(i) * (1.6 * pool + 0.42 * glow);
  return float4(energy * float3(1.0, 0.77, 0.56), energy.r * p.z / 1024.0);
}

float Visible(float3 p) {
  float2 uv = Project(p);
  if (p.z <= 0.0 || min(uv.x, uv.y) < 0.0 || max(uv.x, uv.y) >= 1.0) return 0.0;
  return smoothstep(-3.0, 0.0, Decode(DepthAt(uv)) - p.z);
}
float WindowSeen(LightOut i) {
  float3 pane = i.origin.xyz - i.n.xyz;
  float3 t = i.t.xyz * (0.4 * i.span.x), b = i.b.xyz * (0.4 * i.span.y);
  float ring = Visible(pane + t * 0.5) + Visible(pane - t * 0.5) + Visible(pane + b * 0.5) + Visible(pane - b * 0.5);
  for (int j = 0; j < 7; ++j) {
    float angle = j * (6.2831853 / 7.0);
    ring += Visible(pane + cos(angle) * t + sin(angle) * b);
  }
  return 0.2 * Visible(pane) + (0.8 / 11.0) * ring;
}
float Prior(float u) { return tex2Dlod(History, float4(u, 0.5, 0.0, 0.0)).r; }
float4 PSCopy(LightOut i) : SV_Target { return float4(Prior(i.data.x * 0.5 + 0.5), 0.0, 0.0, 1.0); }
float4 PSSeen(LightOut i) : SV_Target {
  return float4(lerp(Prior(i.n.w), WindowSeen(i), i.data.w), 0.0, 0.0, 1.0);
}
float4 Halo(LightOut i, float visibility) {
  float r2 = dot(i.data.xy, i.data.xy);
  float3 pane = i.origin.xyz - i.n.xyz;
  float2 uv = (i.position.xy + RENDERLAYER_PIXEL_OFFSET) * k[1].xy;
  float gap = Decode(DepthAt(uv)) - pane.z;
  // Fade on intervening geometry, allowing for the depth slope across an oblique pane.
  float slope = dot(abs(float2(i.t.z, i.b.z)), i.span) * 0.5;
  float air = smoothstep(-0.55 * i.origin.w, 0.0, gap + slope);
  float glow = (0.14 * exp(-7.0 * r2) + 0.068 * exp(-2.2 * r2)) * saturate(1.0 - r2);
  return float4(saturate(LightColor(i) * (glow * visibility * air)), 1.0);
}
float4 PSHalo(LightOut i) : SV_Target { return Halo(i, Prior(i.n.w)); }
float4 PSDirect(LightOut i) : SV_Target { return Halo(i, WindowSeen(i)); }
technique Lights {
  pass {
    VertexShader = VSLight; PixelShader = PSPool;
    BlendEnable = true; SrcBlend = ONE; DestBlend = ONE; SrcBlendAlpha = ONE; DestBlendAlpha = ONE;
  }
  pass { VertexShader = VSLight; PixelShader = PSCopy; }
  pass { VertexShader = VSLight; PixelShader = PSSeen; }
  pass {
    VertexShader = VSLight; PixelShader = PSHalo;
    BlendEnable = true; SrcBlend = INVDESTCOLOR; DestBlend = ONE; RenderTargetWriteMask = 7;
  }
  pass {
    VertexShader = VSLight; PixelShader = PSDirect;
    BlendEnable = true; SrcBlend = INVDESTCOLOR; DestBlend = ONE; RenderTargetWriteMask = 7;
  }
}
)";

    struct PaneVertex {
      Vertex vertex;
      float r, g, b, on;
    };
    struct LightVertex {
      float x, y;
      Vec origin;
      float size;
      Vec t;
      float level;
      Vec b;
      float warmth;
      Vec n;
      float historyU;
      float reach, ease, width, height;
    };
    const input_element kPaneInputs[] = {
      {0, "TEXCOORD", 0, format::r32g32b32_float, 0, offsetof(PaneVertex, vertex)},
      {1, "TEXCOORD", 1, format::r32g32_float, 0, offsetof(Vertex, u)},
      {2, "TEXCOORD", 2, format::r32g32b32a32_float, 0, offsetof(PaneVertex, r)},
    };
    const input_element kLightInputs[] = {
      {0, "TEXCOORD", 0, format::r32g32_float, 0, offsetof(LightVertex, x)},
      {1, "TEXCOORD", 1, format::r32g32b32a32_float, 0, offsetof(LightVertex, origin)},
      {2, "TEXCOORD", 2, format::r32g32b32a32_float, 0, offsetof(LightVertex, t)},
      {3, "TEXCOORD", 3, format::r32g32b32a32_float, 0, offsetof(LightVertex, b)},
      {4, "TEXCOORD", 4, format::r32g32b32a32_float, 0, offsetof(LightVertex, n)},
      {5, "TEXCOORD", 5, format::r32g32b32a32_float, 0, offsetof(LightVertex, reach)},
    };
    enum GlassPass : unsigned { kGlass, kKeep, kFlies };
    enum LightPass : unsigned { kPool, kCopy, kSeen, kHalo, kDirect };

    struct Program {
      RenderLayerProgram* program = nullptr;
      int offset = -1, mask = -1, depth = -1, planes = -1, history = -1;
      std::vector<unsigned char> uniforms;
      resource_view views[4] = {};
    };
    struct Texture {
      resource image = {};
      resource_view view = {};
    };
    struct Tile {
      Texture planes;
      unsigned revision = 0, lastSeen = 0;
    };
    struct MaskBatch {
      Texture mask;
      std::vector<PaneVertex> vertices;
    };
    struct State {
      device* owner = nullptr;
      Program glass, lights;
      std::unordered_map<const char*, MaskBatch> masks;
      Tile tiles[kSlots];
      std::vector<LightVertex> halos;
      std::vector<PaneVertex> flies;
      RenderLayerTarget* history[2] = {};
      RenderLayerTarget* keep = nullptr;
      RenderLayerTarget* irradiance = nullptr;
      unsigned poolWidth = 0, poolHeight = 0;
      bool poolReady = false;
      unsigned width = 0, height = 0, publishedIndex = 0;
      bool failed = false, historyReady = false, keepReady = false, uploadFailed = false;
    } g_state;

    bool Compile(const RenderLayerFrame& frame, Program& p, const char* technique, const input_element* inputs, unsigned count) {
      std::string errors;
      p.program = RenderLayer_CreateProgram(frame.device, frame.format, kSource, inputs, count, errors, technique);
      if (!p.program) {
        g_host->Log("%s: window shader %s failed: %s", kName, technique, errors.c_str());
        return false;
      }
      p.offset = RenderLayer_Uniform(p.program, "k");
      p.mask = RenderLayer_Texture(p.program, "MaskTexture");
      p.depth = RenderLayer_Texture(p.program, "DepthTexture");
      p.planes = RenderLayer_Texture(p.program, "PlaneTexture");
      p.history = RenderLayer_Texture(p.program, "HistoryTexture");
      p.uniforms.resize(RenderLayer_UniformSize(p.program));
      if (p.offset >= 0 && p.mask >= 0 && p.depth >= 0 && p.planes >= 0 && p.history >= 0) return true;
      g_host->Log("%s: window shader %s has missing bindings", kName, technique);
      return false;
    }

    bool Prepare(const RenderLayerFrame& frame, const WindowView& view) {
      auto& s = g_state;
      if (s.owner != frame.device) {
        ReleaseWindows(s.owner);
        s.owner = frame.device;
      }
      if (s.failed) return false;
      if (!s.glass.program) {
        if (!Compile(frame, s.glass, "Glass", kPaneInputs, std::size(kPaneInputs)) ||
            !Compile(frame, s.lights, "Lights", kLightInputs, std::size(kLightInputs))) {
          s.failed = true;
          return false;
        }
        for (auto& target : s.history) {
          target = RenderLayer_CreateTarget(s.owner, kSlots, 1, format::r32_float, false);
          if (!target) {
            RenderLayer_DestroyTarget(s.owner, s.history[0]);
            s.history[0] = nullptr;
            g_host->Log("%s: window visibility targets unavailable; halos use current depth without easing", kName);
            break;
          }
        }
        g_host->Log("%s: window glass, light pools and halos ready", kName);
      }
      const float camera[8] = {view.scaleX * view.numerator, view.scaleY * view.numerator, view.centerX + 0.5f, view.centerY + 0.5f,
                               1.0f / frame.width, 1.0f / frame.height, view.offset, 1.0067114f * view.numerator};
      for (Program* p : {&s.glass, &s.lights}) std::memcpy(p->uniforms.data() + p->offset, camera, sizeof(camera));
      return true;
    }

    void Destroy(device* d, Texture& texture) {
      if (texture.view != 0) d->destroy_resource_view(texture.view);
      if (texture.image != 0) d->destroy_resource(texture.image);
      texture = {};
    }

    bool Upload(const RenderLayerFrame& frame, Texture& texture, unsigned width, unsigned height, format fmt,
                const void* pixels, unsigned pitch) {
      if (texture.image == 0) {
        const resource_desc desc(width, height, 1, 1, fmt, 1, memory_heap::default_, resource_usage::copy_dest | resource_usage::shader_resource);
        if (!frame.device->create_resource(desc, nullptr, resource_usage::shader_resource, &texture.image) ||
            !frame.device->create_resource_view(texture.image, resource_usage::shader_resource, resource_view_desc(fmt), &texture.view)) {
          Destroy(frame.device, texture);
          return false;
        }
      }
      return RenderLayer_UpdateTexture(frame, texture.image, pixels, pitch, pitch * height);
    }

    // RenderLayer updates whole textures, so each atlas slot has a separate GPU texture.
    resource_view Planes(const RenderLayerFrame& frame, const Window& w, const PlaneTile& planes) {
      Tile& tile = g_state.tiles[w.slot];
      if (tile.planes.view == 0 || tile.revision != w.mapRevision) {
        if (!Upload(frame, tile.planes, kTile, kTile, format::r32g32b32a32_float, planes.data(), kTilePitch * sizeof(float))) {
          if (!g_state.uploadFailed) g_host->Log("%s: window occlusion texture upload failed; affected pools skipped", kName);
          g_state.uploadFailed = true;
          return {0};
        }
        tile.revision = w.mapRevision;
      }
      return tile.planes.view;
    }

    Vec Rotate(const float* m, Vec v) {
      return {v.x * m[0] + v.y * m[3] + v.z * m[6], v.x * m[1] + v.y * m[4] + v.z * m[7], v.x * m[2] + v.y * m[5] + v.z * m[8]};
    }
    Vec Point(const float* m, Vec v) {
      return Rotate(m, v) + Vec{m[9], m[10], m[11]};
    }

    void AddGlass(const RenderLayerFrame& frame, const WindowView& view, const Window& w) {
      const float level = 0.28f * w.level;
      for (const Piece& piece : *w.pieces) {
        if (piece.vertices.size() < 3) continue;
        const WindowMask& mask = *piece.mask;
        auto [it, added] = g_state.masks.try_emplace(mask.name);
        auto& batch = it->second;
        if (added) {
          if (!Upload(frame, batch.mask, mask.size, mask.size, format::r8g8b8a8_unorm, mask.pixels.data(), mask.size * 4)) {
            Destroy(frame.device, batch.mask);
            g_host->Log("%s: window glass mask unavailable: %s", kName, mask.name);
          }
        }
        if (batch.mask.view == 0) continue;
        const auto vertex = [&](const Vertex& v) -> PaneVertex {
          return {{Point(view.view, v.p), v.u, v.v}, level, level * (0.62f + 0.1f * w.warmth), level * (0.22f + 0.1f * w.warmth), w.on};
        };
        const PaneVertex first = vertex(piece.vertices.front());
        PaneVertex previous = vertex(piece.vertices[1]);
        for (size_t j = 2; j < piece.vertices.size(); ++j) {
          batch.vertices.push_back(first);
          batch.vertices.push_back(previous);
          previous = vertex(piece.vertices[j]);
          batch.vertices.push_back(previous);
        }
      }
    }

    bool GlassBatches(const RenderLayerFrame& frame, GlassPass pass) {
      auto& p = g_state.glass;
      bool bound = false;
      for (const auto& entry : g_state.masks) {
        const auto& batch = entry.second;
        if (batch.vertices.empty()) continue;
        p.views[p.mask] = batch.mask.view;
        if (bound) {
          RenderLayer_BindTextures(p.program, frame, pass, p.views);
        } else if (pass == kGlass) {
          if (!RenderLayer_BindPassDepth(p.program, frame, pass, p.uniforms.data(), p.views)) return false;
        } else {
          RenderLayer_BindPassTo(p.program, frame, pass, g_state.keep, p.uniforms.data(), p.views);
        }
        bound = true;
        if (!RenderLayer_Draw(frame, batch.vertices.data(), static_cast<unsigned>(batch.vertices.size()), sizeof(PaneVertex))) return false;
      }
      return bound;
    }

    void KeepGlass(const RenderLayerFrame& frame, resource_view depth) {
      auto& s = g_state;
      if (s.width != frame.width || s.height != frame.height) {
        RenderLayer_DestroyTarget(s.owner, s.keep);
        s.width = frame.width;
        s.height = frame.height;
        s.keep = RenderLayer_CreateTarget(s.owner, s.width, s.height, format::r32g32_float, false);
        if (!s.keep) g_host->Log("%s: window glass target unavailable; panes use the world's night grade", kName);
      }
      if (!s.keep) return;
      constexpr float black[4] = {};
      RenderLayer_ClearTarget(frame, s.keep, black, 1.0f);
      s.glass.views[s.glass.depth] = depth;
      s.keepReady = GlassBatches(frame, kKeep);
    }

    void BindLight(const RenderLayerFrame& frame, LightPass pass, RenderLayerTarget* target = nullptr) {
      Program& p = g_state.lights;
      const float mode = static_cast<float>(pass);
      std::memcpy(p.uniforms.data() + p.offset + 8 * sizeof(float), &mode, sizeof(mode));
      if (target) RenderLayer_BindPassTo(p.program, frame, pass, target, p.uniforms.data(), p.views);
      else RenderLayer_BindPass(p.program, frame, pass, p.uniforms.data(), p.views);
    }

    // Sample by identity and time rather than frame order. A camera move or an atlas slot
    // reassignment must not reseed a swarm. Each successive waypoint is independent.
    float FlightNoise(unsigned seed, unsigned tick) {
      return Random(seed, tick, 7);
    }

    float Drift(unsigned seed, double time) {
      const double whole = std::floor(time);
      const unsigned tick = static_cast<unsigned>(whole);
      const float t = static_cast<float>(time - whole);
      const float a = FlightNoise(seed, tick);
      return a + (FlightNoise(seed, tick + 1) - a) * (t * t * (3.f - 2.f * t));
    }

    void AddFlies(const WindowView& view, const Window& w, Vec origin, Vec tangent, Vec up, Vec normal) {
      const float size = std::clamp(w.size, 6.f, 30.f);
      const float pixels = std::fabs(view.scaleY * view.numerator) / origin.z;
      const float alpha = w.on * std::clamp((size * pixels - 12.f) / 22.f, 0.f, 1.f);
      if (alpha <= 0.f) return;
      const float baseRadius = std::clamp(1.55f * pixels, 4.f, 7.5f) * view.flySize / pixels;
      for (int i = 0; i < view.flies; ++i) {
        const unsigned seed = w.swarmSeed + (i + 1) * 0x85ebca6bu;
        const double clock = view.flightTime * (.26 + .22 * FlightNoise(seed, 0)) + FlightNoise(seed, 1);
        const double cycle = std::floor(clock);
        const unsigned flash = static_cast<unsigned>(cycle);
        const float phase = static_cast<float>(clock - cycle);
        // Some panes have no activity for a while; individual insects skip flashes too.
        if (FlightNoise(w.swarmSeed, flash / 3) < .20f || FlightNoise(seed ^ 0xa59436d1u, flash) < .22f) continue;
        const float duration = .32f + .32f * FlightNoise(seed ^ 0x43f63bcdu, flash);
        if (phase >= duration) continue;
        const float peak = duration * (.3f + .25f * FlightNoise(seed, 2));
        const float fade = std::min(phase / peak, (duration - phase) / (duration - peak));
        const float pulse = fade * fade * (3.f - 2.f * fade);
        const double time = view.flightTime * (.38 + .47 * FlightNoise(seed, 3)) + 11.0 * FlightNoise(seed, 4);
        const float x = .86f * (Drift(seed ^ 0x137ba253u, time) - .5f);
        const float y = .68f * (Drift(seed ^ 0xfaca214bu, time * 1.17 + .37) - .44f);
        const float z = .10f + .29f * Drift(seed ^ 0x62e2ac19u, time * .81);
        const Vec center = origin + (tangent * x + up * y + normal * z) * size;
        if (center.z <= view.offset) continue;
        const float tint = FlightNoise(seed, 5);
        const float radius = baseRadius * (.78f + .22f * tint);
        const float intensity = alpha * pulse * (.58f + .27f * tint);
        const auto vertex = [&](float u, float v) -> PaneVertex {
          return {{center + Vec{u * radius, v * radius, 0}, u, v}, intensity, tint, 0, 0};
        };
        const auto tl = vertex(-1, -1), tr = vertex(1, -1), bl = vertex(-1, 1), br = vertex(1, 1);
        g_state.flies.insert(g_state.flies.end(), {tl, tr, bl, bl, tr, br});
      }
    }

    void DrawHalos(const RenderLayerFrame& frame) {
      auto& s = g_state;
      if (s.halos.empty()) return;
      auto& p = s.lights;
      const unsigned count = static_cast<unsigned>(s.halos.size());
      if (s.history[0]) {
        if (!s.historyReady) {
          constexpr float black[4] = {};
          RenderLayer_ClearTarget(frame, s.history[0], black, 1.0f);
        }
        p.views[p.history] = RenderLayer_TargetTexture(frame, s.history[0]);
        // Copy by drawing, not StretchRect (unavailable inside a Direct3D 9 scene), then overwrite active slots.
        BindLight(frame, kCopy, s.history[1]);
        if (!RenderLayer_Draw(frame, s.halos.data(), 6, sizeof(LightVertex))) return;
        BindLight(frame, kSeen, s.history[1]);
        if (!RenderLayer_Draw(frame, s.halos.data(), count, sizeof(LightVertex))) return;
        std::swap(s.history[0], s.history[1]);
        s.historyReady = true;
        p.views[p.history] = RenderLayer_TargetTexture(frame, s.history[0]);
      }
      BindLight(frame, s.historyReady ? kHalo : kDirect);
      RenderLayer_Draw(frame, s.halos.data(), count, sizeof(LightVertex));
    }
  }

  void DrawWindows(const RenderLayerFrame& frame, const WindowFrame& windows) {
    auto& s = g_state;
    s.flies.clear();
    s.keepReady = false;
    s.poolReady = false;
    const auto& view = windows.camera;
    if (windows.visible.empty() || !Prepare(frame, view)) return;
    s.publishedIndex = frame.publishedIndex;
    auto& p = s.lights;
    p.views[p.depth] = RenderLayer_ReadDepth(frame);
    if (p.views[p.depth] == 0) return;
    RenderLayer_MarkGpu(frame, "before window lights");
    if (frame.width != s.poolWidth || frame.height != s.poolHeight) {
      RenderLayer_DestroyTarget(s.owner, s.irradiance);
      s.poolWidth = frame.width;
      s.poolHeight = frame.height;
      s.irradiance = RenderLayer_CreateTarget(s.owner, frame.width, frame.height, format::r16g16b16a16_float, false);
      if (!s.irradiance) g_host->Log("%s: window light buffer unavailable; keeping glass and halos", kName);
    }
    s.halos.clear();
    for (auto& entry : s.masks) entry.second.vertices.clear();
    const float ease = 1.0f - std::exp(-windows.dt / 0.15f);
    bool poolBound = false;
    for (const Window& w : windows.visible) {
      Tile& tile = s.tiles[w.slot];
      const bool fresh = w.fresh || !s.historyReady || tile.lastSeen + 1 != windows.drawStep;
      const Vec origin = Point(view.view, w.origin), normal = Rotate(view.view, w.n);
      const Vec pane = origin - normal;
      const float reach = std::clamp(5.0f * w.size, 45.0f, 75.0f);
      LightVertex quad[6];
      constexpr float corners[6][2] = {{-1, -1}, {1, -1}, {-1, 1}, {-1, 1}, {1, -1}, {1, 1}};
      const Vec tangent = Rotate(view.view, w.t), up = Rotate(view.view, w.b);
      for (unsigned j = 0; j < 6; ++j) {
        quad[j] = {corners[j][0], corners[j][1], origin, w.size, tangent, w.level, up, w.warmth, normal,
                   (w.slot + 0.5f) / kSlots, reach, fresh ? 1.0f : ease, w.width, w.height};
      }
      if (s.irradiance && origin.z + reach > view.offset && w.level > 0.0f) {
        p.views[p.planes] = Planes(frame, w, *windows.atlas[w.slot].planes);
        if (p.views[p.planes] != 0) {
          if (poolBound) RenderLayer_BindTextures(p.program, frame, kPool, p.views);
          else {
            constexpr float black[4] = {};
            RenderLayer_ClearTarget(frame, s.irradiance, black, 1.0f);
            BindLight(frame, kPool, s.irradiance);
          }
          poolBound = true;
          RenderLayer_Draw(frame, quad, 6, sizeof(LightVertex));
        }
      }
      if (w.on > 0.0f) AddGlass(frame, view, w);
      if (pane.z > view.offset && Dot(pane, normal) < 0.0f) {
        s.halos.insert(s.halos.end(), quad, quad + 6);
        if (view.flies && origin.z > view.offset) AddFlies(view, w, origin, tangent, up, normal);
        tile.lastSeen = windows.drawStep;
      }
    }
    s.poolReady = poolBound;
    // The glass needs the world's depth test; switch it back to readable before the keep and halo passes.
    if (GlassBatches(frame, kGlass)) {
      p.views[p.depth] = RenderLayer_ReadDepth(frame);
      KeepGlass(frame, p.views[p.depth]);
    }
    DrawHalos(frame);
    RenderLayer_MarkGpu(frame, "window lights");
  }

  // GraphicsCore's world pass runs first. Add the glow after night grading and before the interface.
  void DrawFireflies(const RenderLayerFrame& frame, void*) {
    auto& s = g_state;
    if (s.publishedIndex != frame.publishedIndex || s.flies.empty() || s.owner != frame.device) return;
    auto& glass = s.glass;
    glass.views[glass.depth] = RenderLayer_ReadDepth(frame);
    if (glass.views[glass.depth] != 0) {
      RenderLayer_MarkGpu(frame, "before fireflies");
      RenderLayer_BindPass(glass.program, frame, kFlies, glass.uniforms.data(), glass.views);
      RenderLayer_Draw(frame, s.flies.data(), static_cast<unsigned>(s.flies.size()), sizeof(PaneVertex));
      RenderLayer_MarkGpu(frame, "fireflies");
    }
    s.flies.clear();
  }

  enhanced::WindowTargets Targets(const RenderLayerFrame& frame) {
    const auto& s = g_state;
    if (s.publishedIndex != frame.publishedIndex || s.owner != frame.device) return {};
    return {s.keepReady && s.width == frame.width && s.height == frame.height ? s.keep : nullptr,
            s.poolReady && s.poolWidth == frame.width && s.poolHeight == frame.height ? s.irradiance : nullptr};
  }

  void ReleaseWindows(device* d) {
    if (!d || d != g_state.owner) return;
    for (auto& entry : g_state.masks) Destroy(d, entry.second.mask);
    for (auto& tile : g_state.tiles) Destroy(d, tile.planes);
    RenderLayer_DestroyTarget(d, g_state.keep);
    RenderLayer_DestroyTarget(d, g_state.irradiance);
    for (auto* target : g_state.history) RenderLayer_DestroyTarget(d, target);
    RenderLayer_DestroyProgram(g_state.glass.program);
    RenderLayer_DestroyProgram(g_state.lights.program);
    g_state = {};
  }

  void PrepareWindows() {
    RenderLayer_PrepareProgram(kSource, "Glass");
    RenderLayer_PrepareProgram(kSource, "Lights");
  }
}
