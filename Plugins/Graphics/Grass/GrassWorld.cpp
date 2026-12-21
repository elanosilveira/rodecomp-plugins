// The world blades. Each kept chunk (GrassMap.cpp) keeps one BladeVertex per tuft on the CPU and is uploaded once per
// device until the game side lets go of it:
//   - Where RENDERLAYER_INSTANCING is 1 (Direct3D 12, Vulkan, OpenGL): an InstanceVertex per tuft (root, look, and a
//     persistent slot in TuftCache). One POINTLIST prep pass (GrassPrep) computes the tuft's shared ground colour,
//     meadow clump harmony, rolling wind gust, and trample once per tuft into an RGBA32F cache target; the Core pass
//     (GrassWorld pass 0) draws nearest-first with depth-write across the whole field for Early-Z culling (22 curved
//     vertices near, 16 LOD vertices past kEdgeReach), and the Edge pass (pass 1) blends only near tufts.
//   - On Direct3D 9 (no SV_VertexID / instancing): expands each tuft to kTuftVertices (36) BladeVertex corners on
//     upload and draws with RenderLayer_DrawBuffer.
// Distance: full density and opacity across the configured reach (Thin is handled by the chunk draw count on the CPU),
// fading smoothly only over the last 5% of reach.
#include "Grass.h"

#include "RoPlugin.h"

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstring>
#include <string>
#include <unordered_map>
#include <vector>

namespace grass {
  namespace {
    using namespace reshade::api;

    const char kSource[] = R"(
uniform float4 Vx;      // world -> view: the rows of the game's view matrix
uniform float4 Vy;
uniform float4 Vz;
uniform float4 Vt;
uniform float4 Proj;    // f0, f1, cx, cy: view x, y per z -> game pixels; the screen's centre
uniform float4 Decode;  // near z, far scale; target pixels per game pixel across, down
uniform float4 WindPix; // wind x/z, inverse target dimensions
uniform float4 Blade;   // tallest tuft, single segment, diagnostic view, unused
uniform float4 Misc;    // time, steps (1: the grid holds some), flowers' palette, the pass's reach from the target
uniform float4 Shadow;  // RGB attenuation and inverse shadow map size
uniform float4 LightU;
uniform float4 LightV;
// Pack light depth in the view rows' unused w components to fit DX12's root signature.
#define LightZ float4(Vx.w, Vy.w, Vz.w, Vt.w)
uniform float4 Steps;   // the steps' grid: its corner (x, z), one over a texel's side, texels a side
uniform float4 Field;   // the camera's target (x, z), the tufts' reach, core-to-blend start (world units)
uniform float4 Cache;   // tuft cache: width, height, 1 / width, 1 / height

texture ShadowTexture { Format = R32F; };
sampler ShadowMask { Texture = ShadowTexture; AddressU = CLAMP; AddressV = CLAMP; MinFilter = POINT; MagFilter = POINT; MipFilter = POINT; };
texture StepsTexture { Format = RGBA8; };
sampler StepsGrid { Texture = StepsTexture; AddressU = CLAMP; AddressV = CLAMP; MinFilter = POINT; MagFilter = POINT; MipFilter = POINT; };
texture CardTexture { Format = RGBA8; };
sampler Card { Texture = CardTexture; AddressU = CLAMP; AddressV = CLAMP; MinFilter = LINEAR; MagFilter = LINEAR; MipFilter = POINT; };
#if RENDERLAYER_INSTANCING
texture TuftTexture { Format = RGBA32F; };
sampler TuftCache { Texture = TuftTexture; AddressU = CLAMP; AddressV = CLAMP; MinFilter = POINT; MagFilter = POINT; MipFilter = POINT; };
#endif

float4 Fetch(sampler s, float2 p, float2 inv) { return tex2Dlod(s, float4((p + 0.5) * inv, 0.0, 0.0)); }

float hash12(float2 p) {
  float3 q = frac(float3(p.xyx) * 0.1031);
  q += dot(q, q.yzx + 33.33);
  return frac((q.x + q.y) * q.z);
}

float valueNoise(float2 p) {
  float2 i = floor(p);
  float2 f = frac(p);
  float2 u = f * f * (3.0 - 2.0 * f);
  return lerp(lerp(hash12(i), hash12(i + float2(1.0, 0.0)), u.x),
              lerp(hash12(i + float2(0.0, 1.0)), hash12(i + float2(1.0, 1.0)), u.x), u.y);
}

float4 trampleAt(float2 xz) {
  float2 g = (xz - Steps.xy) * Steps.z - 0.5;
  float last = Steps.w - 1.0;
  float2 i = floor(g);
  float2 f = g - i;
  float2 a = clamp(i, 0.0, last), b = clamp(i + 1.0, 0.0, last);
  float2 inv = float2(1.0, 1.0) / Steps.w;
  float4 t00 = Fetch(StepsGrid, float2(a.x, a.y), inv), t10 = Fetch(StepsGrid, float2(b.x, a.y), inv);
  float4 t01 = Fetch(StepsGrid, float2(a.x, b.y), inv), t11 = Fetch(StepsGrid, float2(b.x, b.y), inv);
  return (lerp(lerp(t00, t10, f.x), lerp(t01, t11, f.x), f.y) * 255.0 - 128.0) / 127.0;
}

float3 flowerColour(float pick, int palette) {
  float3 a = float3(1.00, 0.90, 0.36), b = float3(0.99, 0.98, 0.96), c = float3(0.82, 0.70, 0.99);  // meadow gold, daisy white, fairy lavender
  if (palette == 1) { a = float3(0.96, 0.38, 0.28); b = float3(1.00, 0.70, 0.32); c = float3(1.00, 0.92, 0.50); }
  else if (palette == 2) { a = float3(1.00, 0.78, 0.88); b = float3(1.00, 0.95, 0.97); c = float3(0.95, 0.58, 0.78); }
  else if (palette == 3) { a = float3(0.98, 0.36, 0.62); b = float3(1.00, 0.68, 0.25); c = float3(1.00, 0.95, 0.42); }
  return pick < 0.35 ? a : pick < 0.72 ? b : c;
}

float3 toView(float3 w) { return w.x * Vx.xyz + w.y * Vy.xyz + w.z * Vz.xyz + Vt.xyz; }

// Project the displaced vertex, keeping the small ground-contact bias only at the base.
float4 clipOf(float3 v, float upOf) {
  float x = 2.0 * Decode.z * WindPix.z * (Proj.z * v.z + Proj.x * v.x) - v.z;
  float y = v.z - 2.0 * Decode.w * WindPix.w * (Proj.w * v.z + Proj.y * v.y);
  float z = v.z - (upOf == 0.0 ? 0.05 : 0.0);
  return float4(x, y, Decode.y * (1.0 - Decode.x / z) * v.z, v.z);
}

struct BladeOut {
  float4 position : SV_Position;
  float3 colour : TEXCOORD0;
  float2 uv : TEXCOORD1;
  float4 head : TEXCOORD2;  // a flower's colour; a: 1 on a tuft's flowered card
  float fade : TEXCOORD3;
  float far : TEXCOORD4;  // blend into full-card coverage past kCoreFull
  float tip : TEXCOORD5;  // 0 at root, 1 at tip for sunlit tip sheen
  float3 light : TEXCOORD6;
};

float3 groundColor(float4 look, float2 xz) {
  float rgb = floor(look.r * 255.0 + 0.5) * 256.0 + floor(look.b * 255.0 + 0.5);
  float3 rc = floor(frac(rgb / float3(32768.0, 1024.0, 32.0)) * 32.0) / 31.0;
  // Natural lush emerald & fresh spring meadow balance (cool down excess yellow from RO ground).
  float clumpHue = valueNoise(xz * 0.11 + 5.7);
  float patchHue = hash12(floor(xz * 0.15) + 21.1);
  float3 meadowTint = lerp(float3(0.84, 1.03, 0.90), float3(0.96, 1.06, 0.86), clumpHue);
  return rc * meadowTint * (0.94 + 0.12 * patchHue);
}

float2 sharedWindLean(float2 xz, float2 hold, out float gust) {
  float t = Misc.x;
  float2 wind = WindPix.xy + float2(0.05, 0.04);
  float2 way = normalize(wind);
  float wave = dot(xz, way) * 0.08 - t * 1.45 + 1.8 * sin(dot(xz, float2(-way.y, way.x)) * 0.045 + t * 0.22);
  float rolling = valueNoise(xz * 0.055 - way * (t * 0.35));
  gust = 0.5 + 0.5 * sin(wave) * (0.65 + 0.35 * rolling);
  return wind * (0.14 + 0.34 * gust) + hold * 0.72;
}

BladeOut buildCorner(float3 root, float4 look, float3 v, float dist, int card, float upOf, float sideOf, float3 rc, float hBase, float2 baseLean, float2 slope) {
  BladeOut o;
  o.position = float4(0.0, 0.0, -1.0, 1.0);  // none: outside the clip volume
  o.colour = float3(0.0, 0.0, 0.0);
  o.uv = float2(0.0, 0.0);
  o.head = float4(0.0, 0.0, 0.0, 0.0);
  o.fade = 0.0;
  o.far = 0.0;
  o.tip = 0.0;
  o.light = float3(0.0, 0.0, 0.0);
  // Full density and opacity across the configured reach; fade only the outer 5% band.
  float coming = 1.0 - smoothstep(Field.z * 0.95, Field.z, dist);
  if (coming <= 0.01) return o;
  // Seed from the actual Poisson root, not a shared ground cell. Keep the same
  // orientation through wind, camera motion and segment-count changes.
  float2 id = root.xz * 1.73;
  float2 seed = id + float2(card * 3.7, card * 1.3);
  float own = hash12(seed + 2.9);
  float h = hBase * (0.88 + 0.30 * own);
  if (h < 0.05) return o;
  float shape = hash12(seed + 3.3);
  float turnBy = hash12(id + 7.3) * 6.2831853 + card * 1.0471976 + (shape - 0.5) * 0.48;
  float2 along = float2(cos(turnBy), sin(turnBy));
  float wide = 1.65 + 0.86 * shape;
  float flare = upOf == 0.45 ? 1.04 + 0.18 * own : lerp(1.0, 0.75 + 0.35 * shape, upOf);
  float curve = upOf * upOf;
  float t = Misc.x;
  float2 flutter = float2(sin(t * 1.35 + own * 6.2832), cos(t * 1.15 + own * 4.4)) * 0.035;
  float2 outward = float2(-along.y, along.x) * ((own - 0.32) * 0.40 + 0.20);
  // h is already at least 0.05, so the normalized bend gives the same
  // droop without dividing by the squared height at every vertex.
  float2 bend = (baseLean + outward) * curve + flutter * upOf;
  float2 lean = h * bend;
  float droop = min(0.38, 0.45 * dot(bend, bend));
  // Anchor the entire base to the triangle, then relax the tilt toward the
  // tips. Growing along the face normal would point blades at the camera.
  float2 offset = along * (wide * 0.5 * flare * sideOf);
  float3 p = root + float3(offset.x, dot(offset, slope) * (1.0 - upOf), offset.y);
  p += float3(lean.x, -h * (upOf - 0.35 * droop * curve), lean.y);
  float variant = floor(hash12(id + float2(card * 5.1, 9.9)) * 4.0);
  float u = sideOf < 0.0 ? 0.0 : 1.0;
  if (hash12(id + float2(card * 2.3, 4.1)) < 0.5) u = 1.0 - u;
  o.uv = float2((variant + u) * 0.25, 1.0 - upOf);
  o.colour = rc * (0.94 + 0.12 * own) * lerp(0.92, 1.13, upOf);
  if (look.r > 0.5 && card == 0)
    o.head = float4(flowerColour(hash12(id + 17.9), int(Misc.z + 0.5)) * (0.90 + 0.45 * rc.g), 1.0);
  o.fade = coming * saturate((v.z - Decode.x - 1.0) / 2.5);
  o.far = smoothstep(Field.w, Field.w * 1.5, dist);
  o.tip = upOf;
  float4 viewPos = float4(toView(p), 1.0);
  o.position = clipOf(viewPos.xyz, upOf);
  if (Blade.z > 0.5) {
    o.colour = float3(0.2, 0.85, 0.95);
    if (Blade.z == 1.0) {
      float4 center = clipOf(v, 0.0);
      center.xy += float2(sideOf, upOf * 2.0 - 1.0) * WindPix.zw * center.w * 3.0;
      o.position = center;
    } else if (Blade.z == 2.0 || Blade.z == 3.0) {
      float value = Blade.z == 2.0 ? floor((look.a * 255.0 + 0.5) / 64.0) / 3.0 : look.g;
      o.colour = lerp(float3(1.0, 0.1, 0.0), float3(0.0, 0.9, 1.0), value);
    }
  }
  o.light = float3(dot(LightU, viewPos), dot(LightV, viewPos), dot(LightZ, viewPos));
  return o;
}

void unpackCorner(int corner, bool singleSeg, out int card, out float upOf, out float sideOf) {
#if RENDERLAYER_INSTANCING
  // Right, left at each height preserves the list's diagonal. Repeat the last and first
  // vertices across card boundaries so the connecting triangles have zero area.
  int stride = singleSeg ? 6 : 8;
  card = (corner + 1) / stride;
  int k = clamp(corner - card * stride, 0, stride - 3);
  sideOf = (k % 2 == 0) ? 1.0 : -1.0;
  upOf = k < 2 ? 0.0 : (singleSeg || k >= 4 ? 1.0 : 0.45);
#else
  card = corner / 12;
  int seg = (corner - card * 12) / 6;
  int k = corner % 6;
  sideOf = (k == 0 || k == 3 || k == 5) ? -1.0 : 1.0;
  float segTop = (k == 2 || k == 4 || k == 5) ? 1.0 : 0.0;
  upOf = seg == 0 ? segTop * 0.45 : lerp(0.45, 1.0, segTop);
#endif
}

)" R"(
#if RENDERLAYER_INSTANCING
struct PrepOut {
  float4 position : SV_Position;
  float4 data : TEXCOORD0;  // x: packed rc.rgb (8-bit each in exact 24-bit int float), y: trodden hBase, zw: shared wind+trample lean
};

// One point per tuft: decodes terrain colour and evaluates trample and wind once per tuft, and
// stores them at `slot` in TuftCache.
PrepOut VSPrep(float3 root : TEXCOORD0, float4 look : TEXCOORD1, float slot : TEXCOORD2) {
  PrepOut o;
  o.position = float4(0.0, 0.0, -1.0, 1.0);
  o.data = float4(0.0, 0.0, 0.0, 0.0);
  float3 v = toView(root);
  if (v.z < Decode.x + 1.0) return o;
  float dist = length(root.xz - Field.xy);
  if (dist > Field.z) return o;
  float3 rc = groundColor(look, root.xz);
  float hBase = look.g * Blade.x * 0.92;
  float2 hold = float2(0.0, 0.0);
  if (Misc.y > 0.5) {
    float4 t = trampleAt(root.xz);
    hold = t.xy * 1.8;
    hBase *= saturate(t.z);  // soles flatten cleanly so round ground shadows never Z-fight
  }
  float gust = 0.0;
  float2 baseLean = sharedWindLean(root.xz, hold, gust);
  rc *= (0.97 + 0.06 * gust);
  float3 rgb = floor(saturate(rc) * 255.0 + 0.5);
  float rgbPack = rgb.r + rgb.g * 256.0 + rgb.b * 65536.0;
  float py = floor(slot * Cache.z);
  float px = slot - py * Cache.x;
  o.position = float4((px + 0.5) * Cache.z * 2.0 - 1.0, 1.0 - (py + 0.5) * Cache.w * 2.0, 0.0, 1.0);
  o.data = float4(rgbPack, hBase, baseLean.x, baseLean.y);
  return o;
}

float4 PSPrep(PrepOut i) : SV_Target { return i.data; }

float4 readCache(float slot, out float3 rc) {
  float py = floor(slot * Cache.z);
  float px = slot - py * Cache.x;
#if RENDERLAYER_GATHER
  float4 cached = tex2Dfetch(TuftCache, int2(px, py));
#else
  float4 cached = tex2Dlod(TuftCache, float4((px + 0.5) * Cache.z, (py + 0.5) * Cache.w, 0.0, 0.0));
#endif
  float rgbPack = cached.x;
  float b = floor(rgbPack * (1.0 / 65536.0));
  float rem = rgbPack - b * 65536.0;
  float g = floor(rem * (1.0 / 256.0));
  float r = rem - g * 256.0;
  rc = float3(r, g, b) * (1.0 / 255.0);
  return cached;
}

// Instanced tuft corner: reads cached per-tuft colour, height and lean from TuftCache (one tex2Dlod).
BladeOut VSBlade(float3 root : TEXCOORD0, float4 look : TEXCOORD1, float slot : TEXCOORD2, float4 grade : TEXCOORD3, uint corner : SV_VertexID) {
  BladeOut o;
  o.position = float4(0.0, 0.0, -1.0, 1.0);
  o.colour = float3(0.0, 0.0, 0.0);
  o.uv = float2(0.0, 0.0);
  o.head = float4(0.0, 0.0, 0.0, 0.0);
  o.fade = 0.0;
  o.far = 0.0;
  o.tip = 0.0;
  o.light = float3(0.0, 0.0, 0.0);
  float3 v = toView(root);
  if (v.z < Decode.x + 1.0) return o;
  float dist = length(root.xz - Field.xy);
  if (dist > Field.z || dist > Misc.w) return o;
  float3 rc;
  float4 cached = readCache(slot, rc);
  if (cached.y < 0.042) return o; // all cards below buildCorner's minimum
  int card;
  float upOf, sideOf;
  unpackCorner(int(corner), Blade.y > 0.5, card, upOf, sideOf);
  return buildCorner(root, look, v, dist, card, upOf, sideOf, rc, cached.y, cached.zw, (grade.bg * 255.0 - 128.0) / 127.0);
}
#else
// Direct3D 9 fallback: expanded vertices carry the corner index in look.a.
BladeOut VSBlade(float3 root : TEXCOORD0, float4 look : TEXCOORD1, float4 grade : TEXCOORD2) {
  BladeOut o;
  o.position = float4(0.0, 0.0, -1.0, 1.0);
  o.colour = float3(0.0, 0.0, 0.0);
  o.uv = float2(0.0, 0.0);
  o.head = float4(0.0, 0.0, 0.0, 0.0);
  o.fade = 0.0;
  o.far = 0.0;
  o.tip = 0.0;
  o.light = float3(0.0, 0.0, 0.0);
  float3 v = toView(root);
  if (v.z < Decode.x + 1.0) return o;
  float dist = length(root.xz - Field.xy);
  if (dist > Field.z || dist > Misc.w) return o;
  float3 rc = groundColor(look, root.xz);
  float hBase = look.g * Blade.x * 0.92;
  float2 hold = float2(0.0, 0.0);
  if (Misc.y > 0.5) {
    float4 t = trampleAt(root.xz);
    hold = t.xy * 1.8;
    hBase *= saturate(t.z);
  }
  float gust = 0.0;
  float2 baseLean = sharedWindLean(root.xz, hold, gust);
  rc *= (0.97 + 0.06 * gust);
  int card;
  float upOf, sideOf;
  unpackCorner(int(look.a * 255.0 + 0.5) % 64, false, card, upOf, sideOf);
  return buildCorner(root, look, v, dist, card, upOf, sideOf, rc, hBase, baseLean, (grade.bg * 255.0 - 128.0) / 127.0);
}
#endif

// Compute card alpha & quad derivative BEFORE any discard so 2x2 pixel-quad derivatives remain uniform everywhere.
float4 shadeCardAlpha(float2 uv, float fade, out float a, out float fw) {
  float4 card = tex2Dlod(Card, float4(uv, 0.0, 0.0));
  float2 texels = fwidth(uv) * float2(512.0, 128.0);
  a = lerp(card.a, card.b, saturate(max(texels.x, texels.y) - 1.0)) * fade;
  fw = fwidth(a);
  return card;
}

// Filter depth comparisons, not depths. The receiver follows each blade's bend and height.
float bladeShadow(float3 light) {
  if (Shadow.w <= 0.0 || any(light.xy < 0.0) || any(light.xy >= 1.0)) return 0.0;
  float2 texel = light.xy / Shadow.w - 0.5;
  float2 f = frac(texel);
  float2 uv = (floor(texel) + 0.5) * Shadow.w;
#if RENDERLAYER_GATHER
  float4 depth = tex2DgatherR(ShadowMask, uv + 0.5 * Shadow.w).wzxy;
#else
  float4 depth = float4(tex2Dlod(ShadowMask, float4(uv, 0, 0)).r,
                        tex2Dlod(ShadowMask, float4(uv + float2(Shadow.w, 0), 0, 0)).r,
                        tex2Dlod(ShadowMask, float4(uv + float2(0, Shadow.w), 0, 0)).r,
                        tex2Dlod(ShadowMask, float4(uv + Shadow.ww, 0, 0)).r);
#endif
  float4 shaded = 1.0 - step(light.zzzz, depth);
  return lerp(lerp(shaded.x, shaded.y, f.x), lerp(shaded.z, shaded.w, f.x), f.y);
}

float3 shadeCardColor(float4 card, float3 colour, float4 head, float tip, float3 light) {
  float3 c = colour * (0.72 + 0.50 * card.g);
  c = lerp(c, c * float3(0.97, 1.10, 0.90), saturate(tip * card.g * 0.45));
  if (head.a > 0.0 && card.r > 0.35) c = lerp(c, head.rgb, saturate((card.r - 0.35) * 2.5));
  return c * (1.0 - Shadow.rgb * bladeShadow(light));
}

float4 PSCore(BladeOut i) : SV_Target {
  if (Blade.z == 1.0) return float4(i.colour, 1.0);
  float a, fw;
  float4 card = shadeCardAlpha(i.uv, i.fade, a, fw);
  float cut = lerp(0.46, 0.24, i.far);
  if (a < cut) discard;
  if (Blade.z > 0.5) return float4(i.colour, 1.0);
  return float4(shadeCardColor(card, i.colour, i.head, i.tip, i.light), 1.0);
}

// Velvety analytic edges on near tufts alone; past kEdgeReach, PSCore's Early-Z blurred cards already cover cleanly.
float4 PSEdge(BladeOut i) : SV_Target {
  float a, fw;
  float4 card = shadeCardAlpha(i.uv, i.fade, a, fw);
  // The edge pass stops before the far blend starts.
  float edge = saturate((a - 0.46) / max(fw * 1.2, 0.032) + 0.5);
  if (edge < 0.01) discard;
  return float4(shadeCardColor(card, i.colour, i.head, i.tip, i.light), edge);
}

#if RENDERLAYER_INSTANCING
technique GrassPrep {
  pass { VertexShader = VSPrep; PixelShader = PSPrep; PrimitiveTopology = POINTLIST; RenderTargetWriteMask = 15; }
}
#endif

#if RENDERLAYER_INSTANCING
#define GRASS_TOPOLOGY TRIANGLESTRIP
#else
#define GRASS_TOPOLOGY TRIANGLELIST
#endif
technique GrassWorld {
  pass { VertexShader = VSBlade; PixelShader = PSCore; PrimitiveTopology = GRASS_TOPOLOGY; RenderTargetWriteMask = 7; }
  pass { VertexShader = VSBlade; PixelShader = PSEdge; PrimitiveTopology = GRASS_TOPOLOGY; BlendEnable = true; SrcBlend = SRCALPHA; DestBlend = INVSRCALPHA; RenderTargetWriteMask = 7; }
}

)";

    struct InstanceVertex {
      float x, y, z;
      std::uint32_t look;
      float slot;
      std::uint32_t slope;
    };

    const input_element kPrepInputs[] = {
      {0, "TEXCOORD", 0, format::r32g32b32_float, 0, offsetof(InstanceVertex, x), sizeof(InstanceVertex), 0},
      {1, "TEXCOORD", 1, format::b8g8r8a8_unorm, 0, offsetof(InstanceVertex, look), sizeof(InstanceVertex), 0},
      {2, "TEXCOORD", 2, format::r32_float, 0, offsetof(InstanceVertex, slot), sizeof(InstanceVertex), 0},
    };

    const input_element kInstanceInputs[] = {
      {0, "TEXCOORD", 0, format::r32g32b32_float, 0, offsetof(InstanceVertex, x), sizeof(InstanceVertex), 1},
      {1, "TEXCOORD", 1, format::b8g8r8a8_unorm, 0, offsetof(InstanceVertex, look), sizeof(InstanceVertex), 1},
      {2, "TEXCOORD", 2, format::r32_float, 0, offsetof(InstanceVertex, slot), sizeof(InstanceVertex), 1},
      {3, "TEXCOORD", 3, format::b8g8r8a8_unorm, 0, offsetof(InstanceVertex, slope), sizeof(InstanceVertex), 1},
    };

    const input_element kExpandedInputs[] = {
      {0, "TEXCOORD", 0, format::r32g32b32_float, 0, offsetof(BladeVertex, x), sizeof(BladeVertex), 0},
      {1, "TEXCOORD", 1, format::b8g8r8a8_unorm, 0, offsetof(BladeVertex, look), sizeof(BladeVertex), 0},
      {2, "TEXCOORD", 2, format::b8g8r8a8_unorm, 0, offsetof(BladeVertex, slope), sizeof(BladeVertex), 0},
    };

    enum Row { kVx, kVy, kVz, kVt, kProj, kDecode, kWindPix, kBlade, kMisc, kShadow, kSteps, kField, kCache, kLightU, kLightV, kRows };
    const char* const kRowNames[kRows] = {"Vx", "Vy", "Vz", "Vt", "Proj", "Decode", "WindPix", "Blade", "Misc", "Shadow", "Steps", "Field", "Cache", "LightU", "LightV"};
    enum Tex { kStepsTex, kCardTex, kTuftTex, kShadowTex, kTextures };
    const char* const kTextureNames[kTextures] = {"StepsTexture", "CardTexture", "TuftTexture", "ShadowTexture"};

    constexpr unsigned kFullStrip = 3 * 6 + 4, kLodStrip = 3 * 4 + 4;
    constexpr unsigned kUploadsPerFrame = 24;
    constexpr float kCoreFull = 55.0f;           // core-to-blend transition start (does not thin or fade tufts)
    static_assert(kEdgeReach <= kCoreFull);
    constexpr unsigned kCacheWidth = 1024;       // exact power of 2 for error-free float row/col decoding
    constexpr unsigned kCacheRowBlock = 64;
    constexpr unsigned kCacheInitialRows = 256;  // 262,144 tufts (4 MiB RGBA32F)

    // Four silhouettes side by side, supersampled at twice the output resolution.
    // G the blade's shade (softly lifted at the root, warm and bright at tips); R dainty 4-petal wildflower heads;
    // B blurred coverage for minified distance; A crisp feathery coverage.
    constexpr int kCardHeight = 128, kCardWidth = 4 * kCardHeight;

    std::vector<std::uint8_t> MakeCard() {
      constexpr int W = kCardWidth * 2, H = kCardHeight * 2, kVariant = H, kUnder = 26, kCanopy = 46, kBlades = kUnder + kCanopy, kHeads = 7;
      constexpr float kMargin = 10.0f;
      std::vector<float> cover(static_cast<size_t>(W) * H, 0.0f), shade(cover.size(), 0.0f), head(cover.size(), 0.0f);
      struct Blade {
        float root, lean, bend, top, half, tone, taper;
      };
      // Rounded, windswept, fine upright and spreading. Keep a dense lower layer
      // under each canopy so a change of profile doesn't open holes at the roots.
      struct Profile { float crown, sweep, spread, width, taper; };
      constexpr Profile profiles[] = {
        {0.22f, 0.00f, 0.12f, 1.05f, 0.80f}, {0.08f, 0.13f, 0.00f, 1.00f, 0.95f},
        {0.04f, 0.00f, -0.12f, 0.85f, 0.70f}, {0.30f, 0.00f, 0.32f, 1.18f, 1.05f}
      };
      for (int v = 0; v < kCardWidth / kCardHeight; ++v) {
        const auto& profile = profiles[v];
        std::uint32_t state = 0x9e3779b9u + static_cast<std::uint32_t>(v) * 7919u;
        const auto next = [&state] {
          state = state * 1664525u + 1013904223u;
          return static_cast<float>(state >> 8) / 16777216.0f;
        };
        Blade blades[kBlades];
        for (int idx = 0; idx < kBlades; ++idx) {
          Blade& b = blades[idx];
          const bool under = idx < kUnder;
          b.root = kMargin + 7.0f + (kVariant - 2.0f * kMargin - 14.0f) * next();
          b.top = under ? (0.34f + 0.30f * next()) : (0.03f + 0.36f * next() * next());
          b.lean = (next() - 0.5f) * (under ? 0.24f : 0.32f) * kVariant;
          b.bend = (next() - 0.5f) * (under ? 0.14f : 0.22f) * kVariant;
          b.half = under ? (2.3f + 1.6f * next()) : (1.5f + 1.3f * next());
          b.tone = (under ? 0.84f : 0.88f) + 0.24f * next();
          b.taper = 0.82f;
          if (!under) {
            const float side = b.root / kVariant - 0.5f;
            b.top += profile.crown * 4.0f * side * side;
            b.bend += (profile.sweep + profile.spread * side) * kVariant;
            b.half *= profile.width;
            b.taper = profile.taper + 0.30f * (next() - 0.5f);
          }
          const float tip = b.root + b.lean + b.bend;
          if (tip < kMargin + 2.0f) b.lean += kMargin + 2.0f - tip;
          if (tip > kVariant - kMargin - 2.0f) b.lean -= tip - (kVariant - kMargin - 2.0f);
        }
        int order[kBlades];
        for (int k = 0; k < kBlades; ++k) order[k] = k;
        std::sort(order, order + kBlades, [&](int a, int b) { return blades[a].top < blades[b].top; });
        const int x0 = v * kVariant;
        for (const Blade& b : blades)
          for (int y = 0; y < H; ++y) {
            const float fy = (y + 0.5f) / H;  // 0 the top, 1 the bottom
            if (fy < b.top) continue;
            const float f = (1.0f - fy) / (1.0f - b.top);  // 0 at root, 1 at tip
            const float middle = b.root + b.lean * f + b.bend * f * f;
            const float half = b.half * std::pow(1.0f - f, b.taper) + 0.28f;
            const int xa = std::max(0, static_cast<int>(std::floor(middle - half - 1.0f)));
            const int xb = std::min(kVariant - 1, static_cast<int>(std::ceil(middle + half + 1.0f)));
            for (int x = xa; x <= xb; ++x) {
              const float a = std::clamp(0.5f - (std::fabs(x + 0.5f - middle) - half), 0.0f, 1.0f);
              if (a <= 0.0f) continue;
              const size_t i = static_cast<size_t>(y) * W + x0 + x;
              const float s = std::min(1.0f, b.tone * (0.64f + 0.52f * std::pow(f, 0.72f)));
              shade[i] = shade[i] * (1.0f - a) + s * a;
              head[i] *= 1.0f - a;
              cover[i] += a * (1.0f - cover[i]);
            }
          }
        // Dainty 4-petal wildflower blossoms perched on the tallest blades.
        for (int h = 0; h < kHeads; ++h) {
          const Blade& b = blades[order[h]];
          const float cx = b.root + b.lean + b.bend, cy = b.top * H + 3.0f;
          const float pr = 2.8f, offset = 2.5f;
          const float baseAngle = next() * 1.57f;
          for (int p = 0; p < 5; ++p) {
            const float ang = baseAngle + p * 1.2566f;
            const float px = p == 4 ? cx : cx + std::cos(ang) * offset;
            const float py = p == 4 ? cy : cy + std::sin(ang) * offset;
            const float r = p == 4 ? 2.1f : pr;
            for (int y = static_cast<int>(py - r - 1); y <= static_cast<int>(py + r + 1); ++y)
              for (int x = static_cast<int>(px - r - 1); x <= static_cast<int>(px + r + 1); ++x) {
                if (y < 0 || y >= H || x < 0 || x >= kVariant) continue;
                const float a = std::clamp(r + 0.5f - std::hypot(x + 0.5f - px, y + 0.5f - py), 0.0f, 1.0f);
                if (a <= 0.0f) continue;
                const size_t i = static_cast<size_t>(y) * W + x0 + x;
                head[i] = head[i] * (1.0f - a) + a;
                shade[i] = shade[i] * (1.0f - a) + a;
                cover[i] += a * (1.0f - cover[i]);
              }
          }
        }
      }
      // Averaged down by coverage to the texture's size.
      std::vector<std::uint8_t> rgba(static_cast<size_t>(kCardWidth) * kCardHeight * 4, 0);
      for (int y = 0; y < kCardHeight; ++y)
        for (int x = 0; x < kCardWidth; ++x) {
          float sa = 0.0f, sr = 0.0f, sg = 0.0f;
          for (int d = 0; d < 4; ++d) {
            const size_t i = static_cast<size_t>(y * 2 + d / 2) * W + x * 2 + d % 2;
            sa += cover[i];
            sr += head[i] * cover[i];
            sg += shade[i];
          }
          std::uint8_t* out = &rgba[(static_cast<size_t>(y) * kCardWidth + x) * 4];
          if (sa > 0.0f) {
            out[0] = static_cast<std::uint8_t>(std::lround(std::clamp(sr / sa, 0.0f, 1.0f) * 255.0f));
            out[1] = static_cast<std::uint8_t>(std::lround(std::clamp(sg / sa, 0.0f, 1.0f) * 255.0f));
          }
          out[3] = static_cast<std::uint8_t>(std::lround(std::clamp(sa / 4.0f, 0.0f, 1.0f) * 255.0f));
        }
      // Dilate covered neighbours' shade and head outward so bilinear filtering never bleeds dark fringes.
      for (int ring = 0; ring < 8; ++ring) {
        const std::vector<std::uint8_t> before = rgba;
        for (int y = 0; y < kCardHeight; ++y)
          for (int x = 0; x < kCardWidth; ++x) {
            std::uint8_t* out = &rgba[(static_cast<size_t>(y) * kCardWidth + x) * 4];
            if (out[3] > 0 || out[2] == 255) continue;
            int sumR = 0, sumG = 0, count = 0;
            for (int dy = -1; dy <= 1; ++dy)
              for (int dx = -1; dx <= 1; ++dx) {
                const int nx = x + dx, ny = y + dy;
                if ((dx == 0 && dy == 0) || nx < 0 || ny < 0 || nx >= kCardWidth || ny >= kCardHeight) continue;
                const std::uint8_t* n = &before[(static_cast<size_t>(ny) * kCardWidth + nx) * 4];
                if (n[3] == 0 && n[2] != 255) continue;
                sumR += n[0];
                sumG += n[1];
                ++count;
              }
            if (!count) continue;
            out[0] = static_cast<std::uint8_t>((sumR + count / 2) / count);
            out[1] = static_cast<std::uint8_t>((sumG + count / 2) / count);
            out[2] = 255;
          }
      }
      // B: the coverage blurred over 9 x 9 texels, for the minified cards at distance.
      std::vector<float> rows(static_cast<size_t>(kCardWidth) * kCardHeight, 0.0f);
      for (int y = 0; y < kCardHeight; ++y)
        for (int x = 0; x < kCardWidth; ++x) {
          float sum = 0.0f;
          for (int d = -4; d <= 4; ++d) sum += rgba[(static_cast<size_t>(y) * kCardWidth + std::clamp(x + d, 0, kCardWidth - 1)) * 4 + 3];
          rows[static_cast<size_t>(y) * kCardWidth + x] = sum / 9.0f;
        }
      for (int y = 0; y < kCardHeight; ++y)
        for (int x = 0; x < kCardWidth; ++x) {
          float sum = 0.0f;
          for (int d = -4; d <= 4; ++d) sum += rows[static_cast<size_t>(std::clamp(y + d, 0, kCardHeight - 1)) * kCardWidth + x];
          rgba[(static_cast<size_t>(y) * kCardWidth + x) * 4 + 2] = static_cast<std::uint8_t>(std::lround(sum / 9.0f));
        }
      return rgba;
    }

    struct Texture {
      resource res = {};
      resource_view view = {};
    };

    struct ChunkEntry {
      RenderLayerBuffer* buffer = nullptr;
      std::uint32_t slotBase = 0;
      std::uint32_t slotCount = 0;
      unsigned residentRevision = 0;
    };

    struct SlotSpan {
      std::uint32_t base = 0;
      std::uint32_t count = 0;
    };

    struct ProgramState {
      RenderLayerProgram* program = nullptr;
      int rows[kRows] = {};
      int textures[kTextures] = {};
      std::vector<unsigned char> uniforms;
    };

    struct State {
      device* owner = nullptr;
      bool failed = false, logged = false, instanced = false;
      ProgramState draw, prep;
      Texture steps, card;
      RenderLayerTarget* cache = nullptr;
      std::vector<RenderLayerTarget*> retiredCaches;  // kept until device release so in-flight frames never read freed targets
      unsigned cacheHeight = 0;
      std::uint32_t nextSlot = 0;
      std::vector<SlotSpan> freeSlots;
      unsigned stepsRevision = 0;  // the steps' grid in `steps` (0: none uploaded)
      std::unordered_map<std::uint64_t, ChunkEntry> buffers;  // by chunk serial
      std::vector<InstanceVertex> scratchInstances;
      std::vector<BladeVertex> scratchExpanded;
      std::vector<RenderLayerBuffer*> byChunk;  // borrowed, indexed by published resident list
      unsigned residentSeen = 0;
    } g_state;

    void Destroy(Texture& t) {
      if (t.view != 0) g_state.owner->destroy_resource_view(t.view);
      if (t.res != 0) g_state.owner->destroy_resource(t.res);
      t = {};
    }

    void Reflect(ProgramState& p) {
      for (int i = 0; i < kRows; ++i) p.rows[i] = RenderLayer_Uniform(p.program, kRowNames[i]);
      for (int i = 0; i < kTextures; ++i) p.textures[i] = RenderLayer_Texture(p.program, kTextureNames[i]);
      p.uniforms.assign(RenderLayer_UniformSize(p.program), 0);
    }

    void Set(ProgramState& p, Row row, float x, float y, float z, float w) {
      if (p.rows[row] < 0) return;
      const float values[4] = {x, y, z, w};
      std::memcpy(p.uniforms.data() + p.rows[row], values, sizeof(values));
    }

    bool Create(device* device, unsigned width, unsigned height, format f, Texture& out) {
      const resource_desc desc(width, height, 1, 1, f, 1, memory_heap::default_, resource_usage::copy_dest | resource_usage::shader_resource);
      return device->create_resource(desc, nullptr, resource_usage::shader_resource, &out.res) &&
             device->create_resource_view(out.res, resource_usage::shader_resource, resource_view_desc(format_to_default_typed(f)), &out.view);
    }

    void Fail(device* device, const char* why) {
      g_host->Log("%s: grass disabled on this device (%s)", kName, why);
      ReleaseGrassWorld(g_state.owner);
      g_state.owner = device;
      g_state.failed = true;
    }

    std::uint32_t AllocSlots(std::uint32_t count) {
      for (size_t i = 0; i < g_state.freeSlots.size(); ++i) {
        SlotSpan& s = g_state.freeSlots[i];
        if (s.count < count) continue;
        const std::uint32_t base = s.base;
        s.base += count;
        s.count -= count;
        if (!s.count) g_state.freeSlots.erase(g_state.freeSlots.begin() + static_cast<std::ptrdiff_t>(i));
        return base;
      }
      const std::uint32_t base = g_state.nextSlot;
      g_state.nextSlot += count;
      return base;
    }

    void FreeSlots(std::uint32_t base, std::uint32_t count) {
      if (!count) return;
      auto& list = g_state.freeSlots;
      auto it = std::lower_bound(list.begin(), list.end(), base, [](const SlotSpan& s, std::uint32_t b) { return s.base < b; });
      if (it != list.begin() && std::prev(it)->base + std::prev(it)->count == base) {
        --it;
        it->count += count;
      } else {
        it = list.insert(it, {base, count});
      }
      auto next = std::next(it);
      if (next != list.end() && it->base + it->count == next->base) {
        it->count += next->count;
        list.erase(next);
      }
      if (!list.empty() && list.back().base + list.back().count == g_state.nextSlot) {
        g_state.nextSlot = list.back().base;
        list.pop_back();
      }
    }

    bool EnsureCache(device* device, std::uint32_t neededSlots) {
      const unsigned minRows = (neededSlots + kCacheWidth - 1) / kCacheWidth;
      unsigned rows = std::max(kCacheInitialRows, ((minRows + kCacheRowBlock - 1) / kCacheRowBlock) * kCacheRowBlock);
      if (g_state.cache && rows <= g_state.cacheHeight) return true;
      if (g_state.cache) {
        rows = std::max(rows, g_state.cacheHeight * 2);
        g_state.retiredCaches.push_back(g_state.cache);
        g_state.cache = nullptr;
        g_state.cacheHeight = 0;
      }
      RenderLayerTarget* target = RenderLayer_CreateTarget(device, kCacheWidth, rows, format::r32g32b32a32_float, false);
      if (!target) return false;
      g_state.cache = target;
      g_state.cacheHeight = rows;
      return true;
    }

    bool Prepare(const RenderLayerFrame& frame) {
      if (g_state.owner != frame.device) {
        ReleaseGrassWorld(g_state.owner);
        g_state.owner = frame.device;
      }
      if (g_state.failed) return false;
      if (!g_state.draw.program) {
        const device_api api = frame.device->get_api();
        g_state.instanced = api == device_api::d3d12 || api == device_api::vulkan || api == device_api::opengl;
        std::string errors;
        if (g_state.instanced) {
          g_state.prep.program = RenderLayer_CreateProgram(frame.device, frame.format, kSource, kPrepInputs, 3, errors, "GrassPrep");
          if (!g_state.prep.program) {
            g_host->Log("%s: world blades' prep shader: %s", kName, errors.c_str());
            Fail(frame.device, "its prep shader could not be built");
            return false;
          }
          Reflect(g_state.prep);
          g_state.draw.program = RenderLayer_CreateProgram(frame.device, frame.format, kSource, kInstanceInputs, 4, errors, "GrassWorld");
        } else {
          g_state.draw.program = RenderLayer_CreateProgram(frame.device, frame.format, kSource, kExpandedInputs, 3, errors, "GrassWorld");
        }
        if (!g_state.draw.program) {
          g_host->Log("%s: world blades' shader: %s", kName, errors.c_str());
          Fail(frame.device, "its shader could not be built");
          return false;
        }
        Reflect(g_state.draw);
        if (!Create(frame.device, TrampleGrid::kSide, TrampleGrid::kSide, format::r8g8b8a8_unorm, g_state.steps) ||
            !Create(frame.device, kCardWidth, kCardHeight, format::r8g8b8a8_unorm, g_state.card)) {
          Fail(frame.device, "its textures could not be created");
          return false;
        }
        if (g_state.instanced && !EnsureCache(frame.device, kCacheWidth * kCacheInitialRows)) {
          Fail(frame.device, "its tuft cache could not be created");
          return false;
        }
        const std::vector<std::uint8_t> card = MakeCard();
        if (!RenderLayer_UpdateTexture(frame, g_state.card.res, card.data(), kCardWidth * 4, kCardWidth * kCardHeight * 4)) {
          Fail(frame.device, "its cards' picture could not be uploaded");
          return false;
        }
      }
      return true;
    }

    // The buffers of the chunks no longer kept go. Emptying one first hands its GPU buffer to RenderLayer, which
    // destroys it once the frames that may still draw from it are done (Direct3D 12).
    void Sync(const RenderLayerFrame& frame, const std::vector<std::shared_ptr<const GrassChunk>>& resident, unsigned revision) {
      if (g_state.residentSeen != revision) {
        g_state.residentSeen = revision;
        g_state.byChunk.assign(resident.size(), nullptr);
        for (size_t i = 0; i < resident.size(); ++i) {
          const auto found = g_state.buffers.find(resident[i]->serial);
          if (found == g_state.buffers.end()) continue;
          found->second.residentRevision = revision;
          g_state.byChunk[i] = found->second.buffer;
        }
        for (auto it = g_state.buffers.begin(); it != g_state.buffers.end();) {
          if (it->second.residentRevision == revision) {
            ++it;
            continue;
          }
          if (g_state.instanced) FreeSlots(it->second.slotBase, it->second.slotCount);
          RenderLayer_UploadBuffer(frame, it->second.buffer, nullptr, 0);
          RenderLayer_DestroyBuffer(g_state.owner, it->second.buffer);
          it = g_state.buffers.erase(it);
        }
      }
    }

    void BindCardTextures(ProgramState& p, const RenderLayerFrame& frame, resource_view* textures, const RenderLayerShadowMap& map) {
      if (p.textures[kCardTex] >= 0) textures[p.textures[kCardTex]] = g_state.card.view;
      if (p.textures[kShadowTex] < 0) return;
      const auto mask = RenderLayer_GetShadowMask(frame);
      if (map.texture == 0 || mask.texture == 0) {
        Set(p, kShadow, 0, 0, 0, 0);
        return;
      }
      textures[p.textures[kShadowTex]] = map.texture;
      const auto desc = frame.device->get_resource_desc(frame.device->get_resource_from_view(map.texture));
      Set(p, kShadow, mask.attenuation[0], mask.attenuation[1], mask.attenuation[2], 1.0f / desc.texture.width);
      Set(p, kLightU, map.mapU[0], map.mapU[1], map.mapU[2], map.mapU[3]);
      Set(p, kLightV, map.mapV[0], map.mapV[1], map.mapV[2], map.mapV[3]);
    }

    void FillSharedUniforms(ProgramState& p, const GrassFrame& in, int w, int h, float kx, float ky, bool held, const RenderLayerShadowMap& map = {}) {
      const float* v = in.fromWorld;
      Set(p, kVx, v[0], v[1], v[2], map.mapZ[0]);
      Set(p, kVy, v[3], v[4], v[5], map.mapZ[1]);
      Set(p, kVz, v[6], v[7], v[8], map.mapZ[2]);
      Set(p, kVt, v[9], v[10], v[11], map.mapZ[3] - map.bias);
      Set(p, kProj, in.f0, in.f1, in.cx, in.cy);
      Set(p, kDecode, in.nearZ, in.farScale, kx, ky);
      Set(p, kWindPix, in.wind[0], in.wind[1], 1.0f / w, 1.0f / h);
      Set(p, kBlade, kTallest, 0.0f, float(in.diagnostic), 0.0f);
      Set(p, kField, in.target[0], in.target[1], in.reach, kCoreFull);
      Set(p, kMisc, in.time, held ? 1.0f : 0.0f, static_cast<float>(in.palette), 1e9f);
      Set(p, kSteps, in.trample.originX, in.trample.originZ, 1.0f / in.trample.cell, static_cast<float>(TrampleGrid::kSide));
      if (g_state.instanced && g_state.cacheHeight) {
        Set(p, kCache, static_cast<float>(kCacheWidth), static_cast<float>(g_state.cacheHeight), 1.0f / kCacheWidth, 1.0f / g_state.cacheHeight);
      }
    }

  }

  void DrawGrassWorld(const RenderLayerFrame& frame, const GrassFrame& in) {
    const int w = static_cast<int>(frame.width), h = static_cast<int>(frame.height);
    if (w <= 0 || h <= 0 || in.gameWidth <= 0 || in.gameHeight <= 0 || !in.resident) return;
    const float kx = static_cast<float>(w) / in.gameWidth, ky = static_cast<float>(h) / in.gameHeight;
    if (!Prepare(frame)) return;
    const auto& resident = *in.resident;
    Sync(frame, resident, in.residentRevision);
    if (in.draws.empty()) return;

    RenderLayer_MarkGpu(frame, "before grass");
    // Upload newly visible chunks (bounded per frame).
    unsigned uploads = 0;
    bool any = false;
    for (const ChunkDraw& d : in.draws) {
      const GrassChunk& chunk = *resident[d.chunk];
      if (chunk.vertices.empty()) continue;
      if (g_state.byChunk[d.chunk]) {
        any = true;
        continue;
      }
      if (uploads == kUploadsPerFrame) continue;
      ++uploads;
      ChunkEntry entry;
      entry.buffer = RenderLayer_CreateBuffer(frame.device);
      bool ok = false;
      if (g_state.instanced) {
        const auto count = static_cast<std::uint32_t>(chunk.vertices.size());
        entry.slotBase = AllocSlots(count);
        entry.slotCount = count;
        if (!EnsureCache(frame.device, g_state.nextSlot)) {
          FreeSlots(entry.slotBase, entry.slotCount);
          RenderLayer_DestroyBuffer(frame.device, entry.buffer);
          Fail(frame.device, "its tuft cache could not be grown");
          return;
        }
        auto& packed = g_state.scratchInstances;
        packed.resize(count);
        for (std::uint32_t i = 0; i < count; ++i) {
          const BladeVertex& src = chunk.vertices[i];
          packed[i] = {src.x, src.y, src.z, src.look, static_cast<float>(entry.slotBase + i), src.slope};
        }
        ok = RenderLayer_UploadBuffer(frame, entry.buffer, packed.data(), packed.size() * sizeof(InstanceVertex));
        if (!ok) FreeSlots(entry.slotBase, entry.slotCount);
      } else {
        auto& expanded = g_state.scratchExpanded;
        expanded.resize(chunk.vertices.size() * kTuftVertices);
        size_t out = 0;
        for (const BladeVertex& src : chunk.vertices) {
          for (std::uint32_t c = 0; c < kTuftVertices; ++c) expanded[out++] = {src.x, src.y, src.z, src.look | (c << 24), src.slope};
        }
        ok = RenderLayer_UploadBuffer(frame, entry.buffer, expanded.data(), expanded.size() * sizeof(BladeVertex));
      }
      if (!ok) {
        RenderLayer_DestroyBuffer(frame.device, entry.buffer);
        Fail(frame.device, "a chunk's blades could not be uploaded");
        return;
      }
      g_state.buffers.emplace(chunk.serial, entry);
      g_state.byChunk[d.chunk] = entry.buffer;
      any = true;
    }
    if (!any) return;

    const bool held = in.trample.texels != nullptr;
    if (held && in.trample.revision != g_state.stepsRevision) {
      RenderLayer_UpdateTexture(frame, g_state.steps.res, in.trample.texels->data(), TrampleGrid::kSide * 4, TrampleGrid::kSide * TrampleGrid::kSide * 4);
      g_state.stepsRevision = in.trample.revision;
    }

    std::uint64_t vertices = 0;
    std::uint64_t tuftsDrawn = 0;

    const auto shadowMap = RenderLayer_GetShadowMap(frame);
    if (g_state.instanced) {
      // Pass 0 (offscreen point cache): prepare each visible tuft once into TuftCache.
      FillSharedUniforms(g_state.prep, in, w, h, kx, ky, held);
      resource_view prepTextures[kTextures] = {};
      if (g_state.prep.textures[kStepsTex] >= 0) prepTextures[g_state.prep.textures[kStepsTex]] = g_state.steps.view;
      RenderLayer_BindPassTo(g_state.prep.program, frame, 0, g_state.cache, g_state.prep.uniforms.data(), prepTextures);
      bool nearTufts = false, farTufts = false;
      for (const ChunkDraw& d : in.draws) {
        const unsigned tufts = d.tufts;
        auto* buffer = g_state.byChunk[d.chunk];
        if (!buffer) continue;
        if (d.distant) farTufts = true;
        else nearTufts = true;
        RenderLayer_DrawBuffer(frame, buffer, sizeof(InstanceVertex), 0, tufts);
      }

      RenderLayer_MarkGpu(frame, "grass prep");
      // Transition TuftCache to shader_resource once for both world passes.
      const resource_view cacheView = RenderLayer_TargetTexture(frame, g_state.cache);
      FillSharedUniforms(g_state.draw, in, w, h, kx, ky, held, shadowMap);
      resource_view drawTextures[kTextures] = {};
      BindCardTextures(g_state.draw, frame, drawTextures, shadowMap);
      if (g_state.draw.textures[kTuftTex] >= 0) drawTextures[g_state.draw.textures[kTuftTex]] = cacheView;

      // Pass 0 (PSCore, DepthWrite ON): draw nearest-first across the whole reach so Early-Z culls background tufts.
      // Draw near LOD0 (22 curved vertices) first, then far LOD1 (16 vertices).
      const size_t n = in.draws.size();
      for (unsigned lod = 0; lod < 2; ++lod) {
        if (!(lod ? farTufts : nearTufts)) continue;
        Set(g_state.draw, kBlade, kTallest, lod ? 1.0f : 0.0f, float(in.diagnostic), 0.0f);
        Set(g_state.draw, kMisc, in.time, held ? 1.0f : 0.0f, static_cast<float>(in.palette), 1e9f);
        if (in.diagnostic == 5 || in.diagnostic == 1) {
          RenderLayer_BindPass(g_state.draw.program, frame, 0, g_state.draw.uniforms.data(), drawTextures);
        } else if (!RenderLayer_BindPassDepthWrite(g_state.draw.program, frame, 0, g_state.draw.uniforms.data(), drawTextures)) {
          Fail(frame.device, "the world's depth cannot be tested");
          return;
        }
        const unsigned vpi = lod ? kLodStrip : kFullStrip;
        for (size_t idx = 0; idx < n; ++idx) {
          const ChunkDraw& d = in.draws[n - 1 - idx];
          const unsigned tufts = d.tufts;
          if (d.distant != (lod != 0)) continue;
          auto* buffer = g_state.byChunk[d.chunk];
          if (!buffer) continue;
          RenderLayer_DrawInstances(frame, buffer, sizeof(InstanceVertex), vpi, tufts);
          vertices += static_cast<std::uint64_t>(tufts) * vpi;
          tuftsDrawn += tufts;
        }
      }

      if (nearTufts && !in.diagnostic) {
        RenderLayer_MarkGpu(frame, "grass core");
        // Pass 1 (PSEdge, BlendEnable ON): draw near tufts alone (<= kEdgeReach) back-to-front for velvety blade tips.
        Set(g_state.draw, kBlade, kTallest, 0.0f, 0.0f, 0.0f);
        Set(g_state.draw, kMisc, in.time, held ? 1.0f : 0.0f, static_cast<float>(in.palette), kEdgeReach);
        if (!RenderLayer_BindPassDepth(g_state.draw.program, frame, 1, g_state.draw.uniforms.data(), drawTextures)) {
          Fail(frame.device, "the world's depth cannot be tested");
          return;
        }
        for (const ChunkDraw& d : in.draws) {
          const unsigned tufts = d.tufts;
          if (d.distant) continue;
          auto* buffer = g_state.byChunk[d.chunk];
          if (!buffer) continue;
          RenderLayer_DrawInstances(frame, buffer, sizeof(InstanceVertex), kFullStrip, tufts);
        }
      }
    } else {
      FillSharedUniforms(g_state.draw, in, w, h, kx, ky, held, shadowMap);
      resource_view drawTextures[kTextures] = {};
      if (g_state.draw.textures[kStepsTex] >= 0) drawTextures[g_state.draw.textures[kStepsTex]] = g_state.steps.view;
      BindCardTextures(g_state.draw, frame, drawTextures, shadowMap);
      for (unsigned pass = 0; pass < 2; ++pass) {
        Set(g_state.draw, kMisc, in.time, held ? 1.0f : 0.0f, static_cast<float>(in.palette), pass == 0 ? 1e9f : kEdgeReach);
        if (pass && in.diagnostic) break;
        if (in.diagnostic == 5 || in.diagnostic == 1) {
          RenderLayer_BindPass(g_state.draw.program, frame, 0, g_state.draw.uniforms.data(), drawTextures);
        } else if (!(pass == 0 ? RenderLayer_BindPassDepthWrite(g_state.draw.program, frame, 0, g_state.draw.uniforms.data(), drawTextures)
                               : RenderLayer_BindPassDepth(g_state.draw.program, frame, 1, g_state.draw.uniforms.data(), drawTextures))) {
          Fail(frame.device, "the world's depth cannot be tested");
          return;
        }
        const size_t n = in.draws.size();
        for (size_t idx = 0; idx < n; ++idx) {
          const ChunkDraw& d = pass == 0 ? in.draws[n - 1 - idx] : in.draws[idx];
          if (pass == 1 && d.distant) continue;
          auto* buffer = g_state.byChunk[d.chunk];
          if (!buffer) continue;
          RenderLayer_DrawBuffer(frame, buffer, sizeof(BladeVertex), 0, (d.tufts * kTuftVertices));
          if (pass == 0) {
            vertices += (d.tufts * kTuftVertices);
            tuftsDrawn += d.tufts;
          }
        }
      }
    }

    RenderLayer_MarkGpu(frame, "grass");
    if (!g_state.logged) {
      g_state.logged = true;
      g_host->Log("%s: drawing world tufts (%s), %zu chunks kept, %zu in view, %llu tufts (%llu vertices)", kName,
                  g_state.instanced ? "instanced + cache" : "expanded", resident.size(), in.draws.size(),
                  static_cast<unsigned long long>(tuftsDrawn), static_cast<unsigned long long>(vertices));
    }
  }

  void PrepareGrassWorld() {
    RenderLayer_PrepareProgram(kSource, "GrassPrep");
    RenderLayer_PrepareProgram(kSource, "GrassWorld");
  }

  void ReleaseGrassWorld(device* device) {
    if (!device || device != g_state.owner) return;
    for (auto& entry : g_state.buffers) RenderLayer_DestroyBuffer(device, entry.second.buffer);
    for (RenderLayerTarget* retired : g_state.retiredCaches) RenderLayer_DestroyTarget(device, retired);
    if (g_state.cache) RenderLayer_DestroyTarget(device, g_state.cache);
    Destroy(g_state.steps);
    Destroy(g_state.card);
    RenderLayer_DestroyProgram(g_state.prep.program);
    RenderLayer_DestroyProgram(g_state.draw.program);
    g_state = {};
  }
}
