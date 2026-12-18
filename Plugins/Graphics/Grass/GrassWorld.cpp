// The world blades. Each kept chunk (GrassMap.cpp) keeps one BladeVertex per tuft on the CPU and is uploaded once per
// device until the game side lets go of it:
//   - Where RENDERLAYER_INSTANCING is 1 (Direct3D 12, Vulkan, OpenGL): an InstanceVertex per tuft (root, look, and a
//     persistent slot in TuftCache). One POINTLIST prep pass (GrassPrep) computes the tuft's shared 5-tap ground colour,
//     trample and wind/trample lean once per tuft into an RGBA32F cache target; the Core and Edge passes (GrassWorld)
//     then draw 18 corners per tuft via RenderLayer_DrawInstances (SV_VertexID = 0..17), reading the cached tuft data
//     once per vertex instead of re-fetching SceneColor and StepsGrid 36 times per tuft. Core draws front-to-back for
//     early-Z; Edge draws back-to-front for blending.
//   - On Direct3D 9 (no SV_VertexID / instancing): expands each tuft to kTuftVertices (18) BladeVertex corners on
//     upload and draws with RenderLayer_DrawBuffer using the vertex samplers directly.
// Distance: full density and opacity across the configured reach (Thin is handled by the chunk draw count on the CPU),
// fading smoothly only over the last 5% of reach. The 80..120 core-to-blend transition (o.far) is preserved from 3.0.3.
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
uniform float4 Rx;      // view -> world: the view's x axis in the world
uniform float4 Ry;      // its y axis
uniform float4 Proj;    // f0, f1, cx, cy: view x, y per z -> game pixels; the screen's centre
uniform float4 Decode;  // near z, far scale; target pixels per game pixel across, down
uniform float4 Pix;     // width, height, 1 / width, 1 / height
uniform float4 Blade;   // tallest tuft (world units), unused, unused, unused
uniform float4 Misc;    // time, steps (1: the grid holds some), flowers' palette, the pass's reach from the target
uniform float4 Wind;    // the wind's way times its strength (x, z)
uniform float4 Steps;   // the steps' grid: its corner (x, z), one over a texel's side, texels a side
uniform float4 Field;   // the camera's target (x, z), the tufts' reach, core-to-blend start (world units)
uniform float4 Cache;   // tuft cache: width, height, 1 / width, 1 / height

texture ColorTexture { Format = RGBA8; };
texture StepsTexture { Format = RGBA8; };
sampler SceneColor { Texture = ColorTexture; AddressU = CLAMP; AddressV = CLAMP; MinFilter = LINEAR; MagFilter = LINEAR; MipFilter = POINT; };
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
  float3 a = float3(0.98, 0.86, 0.25), b = float3(0.97, 0.96, 0.92), c = float3(0.72, 0.58, 0.92);  // a meadow
  if (palette == 1) { a = float3(0.92, 0.28, 0.18); b = float3(0.98, 0.62, 0.20); c = float3(0.98, 0.88, 0.40); }
  else if (palette == 2) { a = float3(0.98, 0.72, 0.82); b = float3(0.99, 0.93, 0.95); c = float3(0.90, 0.50, 0.70); }
  else if (palette == 3) { a = float3(0.95, 0.25, 0.55); b = float3(0.99, 0.60, 0.15); c = float3(0.98, 0.92, 0.30); }
  return pick < 0.4 ? a : pick < 0.75 ? b : c;
}

float3 toView(float3 w) { return w.x * Vx.xyz + w.y * Vy.xyz + w.z * Vz.xyz + Vt.xyz; }

// The game's projection in clip space: x, y through its pixels (scaled to the target's), depth as its renderer
// writes it, pulled half a unit nearer so the blades' feet are not lost in the ground's own depth.
float4 clipOf(float3 w) {
  float3 v = toView(w);
  float x = 2.0 * Decode.z * Pix.z * (Proj.z * v.z + Proj.x * v.x) - v.z;
  float y = v.z - 2.0 * Decode.w * Pix.w * (Proj.w * v.z + Proj.y * v.y);
  float zb = max(v.z - 0.5, 0.001);
  return float4(x, y, Decode.y * (1.0 - Decode.x / zb) * v.z, v.z);
}

struct BladeOut {
  float4 position : SV_Position;
  float3 colour : TEXCOORD0;
  float2 uv : TEXCOORD1;
  float4 head : TEXCOORD2;  // a flower's colour; a: 1 on a tuft's flowered card
  float fade : TEXCOORD3;
  float far : TEXCOORD4;  // blend into full-card coverage past kCoreFull
};

float3 sampleGroundColor(float3 root) {
  // Filter the projected patch continuously as the camera turns. Its colour must never control
  // height or visibility: a shadow or a single brown texel would shrink the entire tuft.
  float3 rc = float3(0.0, 0.0, 0.0);
  [unroll] for (int n = 0; n < 5; ++n) {
    float2 off = n == 0 ? float2(0.0, 0.0) : n == 1 ? float2(1.2, 0.0) : n == 2 ? float2(-1.2, 0.0) : n == 3 ? float2(0.0, 1.2) : float2(0.0, -1.2);
    float3 tv = toView(root + float3(off.x, 0.0, off.y));
    float2 px = float2((Proj.z + Proj.x * tv.x / tv.z) * Decode.z, (Proj.w + Proj.y * tv.y / tv.z) * Decode.w);
    rc += tex2Dlod(SceneColor, float4(px * Pix.zw, 0.0, 0.0)).rgb;
  }
  return rc * 0.2;
}

float2 sharedWindLean(float2 xz, float2 hold) {
  float t = Misc.x;
  float2 wind = Wind.xy + float2(0.05, 0.04);
  float2 way = normalize(wind);
  float wave = dot(xz, way) * 0.09 - t * 1.4 + 1.7 * sin(dot(xz, float2(-way.y, way.x)) * 0.05 + t * 0.2);
  return wind * (0.15 + 0.30 * (0.5 + 0.5 * sin(wave))) + hold * 1.2;
}

BladeOut buildCorner(float3 root, float4 look, float3 v, float dist, int card, int k, float3 rc, float hBase, float2 baseLean) {
  BladeOut o;
  o.position = float4(0.0, 0.0, -1.0, 1.0);  // none: outside the clip volume
  o.colour = float3(0.0, 0.0, 0.0);
  o.uv = float2(0.0, 0.0);
  o.head = float4(0.0, 0.0, 0.0, 0.0);
  o.fade = 0.0;
  o.far = 0.0;
  // Full density and opacity across the configured reach; fade only the outer 5% band.
  float coming = 1.0 - smoothstep(Field.z * 0.95, Field.z, dist);
  if (coming <= 0.01) return o;
  float sideOf = (k == 0 || k == 3 || k == 5) ? -1.0 : 1.0;
  float upOf = (k == 2 || k == 4 || k == 5) ? 1.0 : 0.0;
  float2 id = floor(root.xz / 0.8);
  float own = hash12(id + float2(card * 3.7, card * 1.3) + 2.9);
  float h = hBase * (0.85 + 0.3 * own);
  if (h < 0.05) return o;
  float turnBy = hash12(id + 7.3) * 3.14159 + card * 1.0471976;
  float2 along = float2(cos(turnBy), sin(turnBy));
  float wide = (1.3 + 0.6 * hash12(id + 3.3));
  // its top edge leans: the shared wind wave and steps' push, plus a flutter and lean of its own
  float t = Misc.x;
  float2 lean = baseLean * h;
  lean += float2(sin(t * 1.3 + own * 6.2832), cos(t * 1.1 + own * 4.4)) * (0.03 * h);
  lean += float2(-along.y, along.x) * ((own - 0.5) * 0.35 * h);
  float droop = min(0.4, 0.5 * dot(lean, lean) / max(h * h, 1e-4));  // the further it leans the lower its top
  float3 p = root + float3(along.x, 0.0, along.y) * (wide * 0.5 * sideOf);
  p += float3(lean.x, -h * (1.0 - droop), lean.y) * upOf;
  // the picture: one of its two variants side by side, flipped or not
  float variant = hash12(id + float2(card * 5.1, 9.9)) < 0.5 ? 0.0 : 0.5;
  float u = sideOf < 0.0 ? 0.0 : 1.0;
  if (hash12(id + float2(card * 2.3, 4.1)) < 0.5) u = 1.0 - u;
  o.uv = float2(variant + u * 0.5, 1.0 - upOf);
  float hue = hash12(floor(root.xz * 0.15) + 21.1);  // the field's patches of hue
  o.colour = rc * (0.95 + 0.10 * own) * (0.9 + 0.2 * hue) * (0.94 + 0.10 * upOf);
  if (look.r > 0.5 && card == 0)
    o.head = float4(flowerColour(hash12(id + 17.9), int(Misc.z + 0.5)) * (0.75 + 0.4 * rc.g), 1.0);
  o.fade = coming * saturate((v.z - Decode.x - 1.0) / 2.5);
  o.far = smoothstep(Field.w, Field.w * 1.5, dist);
  o.position = clipOf(p);
  return o;
}

#if RENDERLAYER_INSTANCING
struct PrepOut {
  float4 position : SV_Position;
  float4 data : TEXCOORD0;  // x: packed rc.rgb (8-bit each in exact 24-bit int float), y: trodden hBase, zw: shared wind+trample lean
};

// One point per tuft: projects the root, reads the 5-tap ground colour, trample grid and wind wave once per tuft, and
// stores them at `slot` in TuftCache.
PrepOut VSPrep(float3 root : TEXCOORD0, float4 look : TEXCOORD1, float slot : TEXCOORD2) {
  PrepOut o;
  o.position = float4(0.0, 0.0, -1.0, 1.0);
  o.data = float4(0.0, 0.0, 0.0, 0.0);
  float3 v = toView(root);
  if (v.z < Decode.x + 1.0) return o;
  float dist = length(root.xz - Field.xy);
  if (dist > Field.z) return o;
  float3 rc = sampleGroundColor(root);
  float3 rgb = floor(saturate(rc) * 255.0 + 0.5);
  float rgbPack = rgb.r + rgb.g * 256.0 + rgb.b * 65536.0;
  float hBase = look.g * Blade.x * 0.8;
  float2 hold = float2(0.0, 0.0);
  if (Misc.y > 0.5) {
    float4 t = trampleAt(root.xz);
    hold = t.xy * 2.0;
    hBase *= 0.4 + 0.6 * saturate(t.z);
  }
  float2 baseLean = sharedWindLean(root.xz, hold);
  float py = floor(slot * Cache.z);
  float px = slot - py * Cache.x;
  o.position = float4((px + 0.5) * Cache.z * 2.0 - 1.0, 1.0 - (py + 0.5) * Cache.w * 2.0, 0.0, 1.0);
  o.data = float4(rgbPack, hBase, baseLean.x, baseLean.y);
  return o;
}

float4 PSPrep(PrepOut i) : SV_Target { return i.data; }

// Instanced tuft corner: reads cached per-tuft colour, height and lean from TuftCache (one tex2Dlod).
BladeOut VSBlade(float3 root : TEXCOORD0, float4 look : TEXCOORD1, float slot : TEXCOORD2, uint corner : SV_VertexID) {
  BladeOut o;
  o.position = float4(0.0, 0.0, -1.0, 1.0);
  o.colour = float3(0.0, 0.0, 0.0);
  o.uv = float2(0.0, 0.0);
  o.head = float4(0.0, 0.0, 0.0, 0.0);
  o.fade = 0.0;
  o.far = 0.0;
  float3 v = toView(root);
  if (v.z < Decode.x + 1.0) return o;
  float dist = length(root.xz - Field.xy);
  if (dist > Field.z || dist > Misc.w) return o;
  float py = floor(slot * Cache.z);
  float px = slot - py * Cache.x;
  float4 cached = tex2Dlod(TuftCache, float4((px + 0.5) * Cache.z, (py + 0.5) * Cache.w, 0.0, 0.0));
  float rgbPack = cached.x;
  float b = floor(rgbPack * (1.0 / 65536.0));
  float rem = rgbPack - b * 65536.0;
  float g = floor(rem * (1.0 / 256.0));
  float r = rem - g * 256.0;
  float3 rc = float3(r, g, b) * (1.0 / 255.0);
  int card = int(corner / 6u);
  int k = int(corner - uint(card) * 6u);
  return buildCorner(root, look, v, dist, card, k, rc, cached.y, cached.zw);
}
#else
// Direct3D 9 fallback: expanded vertices carry the corner index in look.a.
BladeOut VSBlade(float3 root : TEXCOORD0, float4 look : TEXCOORD1) {
  BladeOut o;
  o.position = float4(0.0, 0.0, -1.0, 1.0);
  o.colour = float3(0.0, 0.0, 0.0);
  o.uv = float2(0.0, 0.0);
  o.head = float4(0.0, 0.0, 0.0, 0.0);
  o.fade = 0.0;
  o.far = 0.0;
  float3 v = toView(root);
  if (v.z < Decode.x + 1.0) return o;
  float dist = length(root.xz - Field.xy);
  if (dist > Field.z || dist > Misc.w) return o;
  float3 rc = sampleGroundColor(root);
  float hBase = look.g * Blade.x * 0.8;
  float2 hold = float2(0.0, 0.0);
  if (Misc.y > 0.5) {
    float4 t = trampleAt(root.xz);
    hold = t.xy * 2.0;
    hBase *= 0.4 + 0.6 * saturate(t.z);
  }
  float2 baseLean = sharedWindLean(root.xz, hold);
  int corner = int(look.a * 255.0 + 0.5);
  int card = corner / 6, k = corner - card * 6;
  return buildCorner(root, look, v, dist, card, k, rc, hBase, baseLean);
}
#endif

// The blades' cores (coverage half and more) opaque, alpha-tested, depth written: whichever tuft is nearest shows,
// whatever order the chunks and tufts are drawn in. Then their soft edges alone, blended and depth-tested against the
// cores - a far tuft's edge never laid over a near tuft's core.
float4 bladeColour(BladeOut i, out float a) {
  float4 card = tex2D(Card, i.uv);
  // minified, the thin blades' coverage from its blurred copy (B): no sparkle of single texels
  float2 texels = fwidth(i.uv) * float2(256.0, 128.0);
  a = lerp(card.a, card.b, saturate(max(texels.x, texels.y) - 1.0)) * i.fade;
  if (a < 0.02) discard;
  float3 c = i.colour * (0.6 + 0.75 * card.g);  // the ground's colour at mid-blade: darker roots, lighter tips
  if (i.head.a > 0.0 && card.r > 0.5) c = i.head.rgb;
  return float4(c, a);
}

float4 PSCore(BladeOut i) : SV_Target {
  float a;
  float4 c = bladeColour(i, a);
  if (c.a < 0.5) discard;
  return float4(c.rgb, 1.0);
}

// No multisampling on the target: the edges' coverage analytic - the blade's coverage sharpened to about one pixel
// across its half-coverage line (fwidth), so an edge is neither a hard step that crawls as the camera moves nor a
// blur. Drawn over the cores too (their depth equal: tested less or equal), where it is 1.
float4 PSEdge(BladeOut i) : SV_Target {
  float a;
  float4 c = bladeColour(i, a);
  // past the cores' reach the minified cards are blended alone, by their blurred coverage
  float edge = lerp(saturate((c.a - 0.5) / max(fwidth(c.a), 1e-3) + 0.5), c.a, i.far);
  if (edge < 0.01) discard;
  return float4(c.rgb, edge);
}

#if RENDERLAYER_INSTANCING
technique GrassPrep {
  pass { VertexShader = VSPrep; PixelShader = PSPrep; PrimitiveTopology = POINTLIST; RenderTargetWriteMask = 15; }
}
#endif

technique GrassWorld {
  pass { VertexShader = VSBlade; PixelShader = PSCore; PrimitiveTopology = TRIANGLELIST; RenderTargetWriteMask = 7; }
  pass { VertexShader = VSBlade; PixelShader = PSEdge; PrimitiveTopology = TRIANGLELIST; BlendEnable = true; SrcBlend = SRCALPHA; DestBlend = INVSRCALPHA; RenderTargetWriteMask = 7; }
}
)";

    struct InstanceVertex {
      float x, y, z;
      std::uint32_t look;
      float slot;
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
    };

    const input_element kExpandedInputs[] = {
      {0, "TEXCOORD", 0, format::r32g32b32_float, 0, offsetof(BladeVertex, x), sizeof(BladeVertex), 0},
      {1, "TEXCOORD", 1, format::b8g8r8a8_unorm, 0, offsetof(BladeVertex, look), sizeof(BladeVertex), 0},
    };

    enum Row { kVx, kVy, kVz, kVt, kRx, kRy, kProj, kDecode, kPix, kBlade, kMisc, kWind, kSteps, kField, kCache, kRows };
    const char* const kRowNames[kRows] = {"Vx", "Vy", "Vz", "Vt", "Rx", "Ry", "Proj", "Decode", "Pix", "Blade", "Misc", "Wind", "Steps", "Field", "Cache"};
    enum Tex { kColor, kStepsTex, kCardTex, kTuftTex, kTextures };
    const char* const kTextureNames[kTextures] = {"ColorTexture", "StepsTexture", "CardTexture", "TuftTexture"};

    constexpr unsigned kUploadsPerFrame = 6;
    constexpr float kCoreFull = 80.0f;           // 3.0.3 core-to-blend transition start (does not thin or fade tufts)
    constexpr float kCoreReach = 1.5f * kCoreFull;
    constexpr unsigned kCacheWidth = 1024;       // exact power of 2 for error-free float row/col decoding
    constexpr unsigned kCacheRowBlock = 64;
    constexpr unsigned kCacheInitialRows = 256;  // 262,144 tufts (4 MiB RGBA32F)

    // The cards' picture: two variants side by side, each ~38 thin blades drawn at twice the size and averaged down
    // (the one level RenderLayer textures have): G the blade's shade, dark at its root and light to its tip; R a
    // flower's head at the tips of the three tallest; A coverage.
    constexpr int kCardWidth = 256, kCardHeight = 128;

    std::vector<std::uint8_t> MakeCard() {
      constexpr int W = kCardWidth * 2, H = kCardHeight * 2, kVariant = H, kBlades = 38, kHeads = 3;
      constexpr float kMargin = 12.0f;
      std::vector<float> cover(static_cast<size_t>(W) * H, 0.0f), shade(cover.size(), 0.0f), head(cover.size(), 0.0f);
      struct Blade {
        float root, lean, bend, top, half, tone;
      };
      for (int v = 0; v < 2; ++v) {
        std::uint32_t state = 0x9e3779b9u + static_cast<std::uint32_t>(v) * 7919u;
        const auto next = [&state] {
          state = state * 1664525u + 1013904223u;
          return static_cast<float>(state >> 8) / 16777216.0f;
        };
        Blade blades[kBlades];
        for (Blade& b : blades) {
          b.root = kMargin + 8.0f + (kVariant - 2.0f * kMargin - 16.0f) * next();
          b.top = 0.03f + 0.42f * next() * next();  // its tip from the top, a share of the height
          b.lean = (next() - 0.5f) * 0.34f * kVariant;
          b.bend = (next() - 0.5f) * 0.10f * kVariant;
          b.half = 2.4f + 2.2f * next();  // half its width at the root, pixels
          b.tone = 0.80f + 0.30f * next();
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
            const float f = (1.0f - fy) / (1.0f - b.top);  // 0 at its root, 1 at its tip
            const float middle = b.root + b.lean * f + b.bend * f * f;
            const float half = b.half * (1.0f - f) + 0.35f;
            const int xa = std::max(0, static_cast<int>(std::floor(middle - half - 1.0f)));
            const int xb = std::min(kVariant - 1, static_cast<int>(std::ceil(middle + half + 1.0f)));
            for (int x = xa; x <= xb; ++x) {
              const float a = std::clamp(0.5f - (std::fabs(x + 0.5f - middle) - half), 0.0f, 1.0f);
              if (a <= 0.0f) continue;
              const size_t i = static_cast<size_t>(y) * W + x0 + x;
              const float s = std::min(1.0f, b.tone * (0.45f + 0.75f * std::pow(f, 0.8f)));
              shade[i] = shade[i] * (1.0f - a) + s * a;  // a later blade over an earlier one
              head[i] *= 1.0f - a;
              cover[i] += a * (1.0f - cover[i]);
            }
          }
        for (int h = 0; h < kHeads; ++h) {  // a round head at each of the three tallest tips
          const Blade& b = blades[order[h]];
          const float cx = b.root + b.lean + b.bend, cy = b.top * H + 2.5f, r = 3.2f;
          for (int y = static_cast<int>(cy - r - 1); y <= static_cast<int>(cy + r + 1); ++y)
            for (int x = static_cast<int>(cx - r - 1); x <= static_cast<int>(cx + r + 1); ++x) {
              if (y < 0 || y >= H || x < 0 || x >= kVariant) continue;
              const float a = std::clamp(r + 0.5f - std::hypot(x + 0.5f - cx, y + 0.5f - cy), 0.0f, 1.0f);
              if (a <= 0.0f) continue;
              const size_t i = static_cast<size_t>(y) * W + x0 + x;
              head[i] = head[i] * (1.0f - a) + a;
              shade[i] = shade[i] * (1.0f - a) + a;
              cover[i] += a * (1.0f - cover[i]);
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
            // Blade compositing already premultiplied shade by coverage. Weighting it again
            // darkens thin edges, which also seed the colour of neighbouring empty texels.
            sg += shade[i];
          }
          std::uint8_t* out = &rgba[(static_cast<size_t>(y) * kCardWidth + x) * 4];
          if (sa > 0.0f) {
            out[0] = static_cast<std::uint8_t>(std::lround(std::clamp(sr / sa, 0.0f, 1.0f) * 255.0f));
            out[1] = static_cast<std::uint8_t>(std::lround(std::clamp(sg / sa, 0.0f, 1.0f) * 255.0f));
          }
          out[3] = static_cast<std::uint8_t>(std::lround(std::clamp(sa / 4.0f, 0.0f, 1.0f) * 255.0f));
        }
      // The empty texels take their covered neighbours' shade (and head), a ring at a time: filtered between a blade
      // and an empty texel, the shade was the empty one's black, and the edges blended in dark - black dots all along
      // the blades.
      for (int ring = 0; ring < 8; ++ring) {
        const std::vector<std::uint8_t> before = rgba;
        for (int y = 0; y < kCardHeight; ++y)
          for (int x = 0; x < kCardWidth; ++x) {
            std::uint8_t* out = &rgba[(static_cast<size_t>(y) * kCardWidth + x) * 4];
            if (out[3] > 0 || out[2] == 255) continue;  // covered, or filled already (B, not yet used, marks it)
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
      // B: the coverage blurred over 9 x 9 texels, for the minified cards.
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
      Texture color, steps, card;
      RenderLayerTarget* cache = nullptr;
      std::vector<RenderLayerTarget*> retiredCaches;  // kept until device release so in-flight frames never read freed targets
      unsigned cacheHeight = 0;
      std::uint32_t nextSlot = 0;
      std::vector<SlotSpan> freeSlots;
      unsigned stepsRevision = 0;  // the steps' grid in `steps` (0: none uploaded)
      format colorFormat = format::unknown;
      unsigned width = 0, height = 0;
      std::unordered_map<std::uint64_t, ChunkEntry> buffers;  // by chunk serial
      std::vector<InstanceVertex> scratchInstances;
      std::vector<BladeVertex> scratchExpanded;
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
      g_host->Log("%s: world blades unavailable on this device (%s); drawing the screen grass instead", kName, why);
      ReleaseGrassWorld(g_state.owner);
      g_state.owner = device;
      g_state.failed = true;
      g_worldFailed = true;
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
          g_state.draw.program = RenderLayer_CreateProgram(frame.device, frame.format, kSource, kInstanceInputs, 3, errors, "GrassWorld");
        } else {
          g_state.draw.program = RenderLayer_CreateProgram(frame.device, frame.format, kSource, kExpandedInputs, 2, errors, "GrassWorld");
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
      if (g_state.width != frame.width || g_state.height != frame.height || g_state.colorFormat != frame.format) {
        Destroy(g_state.color);
        if (!Create(frame.device, frame.width, frame.height, frame.format, g_state.color)) {
          Fail(frame.device, "the picture's copy could not be created");
          return false;
        }
        g_state.width = frame.width;
        g_state.height = frame.height;
        g_state.colorFormat = frame.format;
      }
      return true;
    }

    // The buffers of the chunks no longer kept go. Emptying one first hands its GPU buffer to RenderLayer, which
    // destroys it once the frames that may still draw from it are done (Direct3D 12).
    void Sync(const RenderLayerFrame& frame, const std::vector<std::shared_ptr<const GrassChunk>>& resident, unsigned revision) {
      if (g_state.residentSeen != revision) {
        g_state.residentSeen = revision;
        for (auto it = g_state.buffers.begin(); it != g_state.buffers.end();) {
          const bool kept = std::any_of(resident.begin(), resident.end(), [&](const auto& c) { return c && c->serial == it->first; });
          if (kept) {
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

    void FillSharedUniforms(ProgramState& p, const GrassFrame& in, int w, int h, float kx, float ky, bool held) {
      const float* v = in.fromWorld;
      const float* m = in.toWorld;
      Set(p, kVx, v[0], v[1], v[2], 0.0f);
      Set(p, kVy, v[3], v[4], v[5], 0.0f);
      Set(p, kVz, v[6], v[7], v[8], 0.0f);
      Set(p, kVt, v[9], v[10], v[11], 0.0f);
      Set(p, kRx, m[0], m[1], m[2], 0.0f);
      Set(p, kRy, m[3], m[4], m[5], 0.0f);
      Set(p, kProj, in.f0, in.f1, in.cx, in.cy);
      Set(p, kDecode, in.nearZ, in.farScale, kx, ky);
      Set(p, kPix, static_cast<float>(w), static_cast<float>(h), 1.0f / w, 1.0f / h);
      Set(p, kBlade, kTallest, 1.0f, 0.0f, 0.0f);
      Set(p, kField, in.target[0], in.target[1], in.reach, kCoreFull);
      Set(p, kMisc, in.time, held ? 1.0f : 0.0f, static_cast<float>(in.palette), 1e9f);
      Set(p, kWind, in.wind[0], in.wind[1], 0.0f, 0.0f);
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

    // Upload newly visible chunks (bounded per frame).
    unsigned uploads = 0;
    bool any = false;
    for (const ChunkDraw& d : in.draws) {
      const GrassChunk& chunk = *resident[d.chunk];
      if (chunk.vertices.empty()) continue;
      if (g_state.buffers.count(chunk.serial)) {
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
          packed[i] = {src.x, src.y, src.z, src.look, static_cast<float>(entry.slotBase + i)};
        }
        ok = RenderLayer_UploadBuffer(frame, entry.buffer, packed.data(), packed.size() * sizeof(InstanceVertex));
        if (!ok) FreeSlots(entry.slotBase, entry.slotCount);
      } else {
        auto& expanded = g_state.scratchExpanded;
        expanded.resize(chunk.vertices.size() * kTuftVertices);
        size_t out = 0;
        for (const BladeVertex& src : chunk.vertices) {
          const std::uint32_t baseLook = src.look & 0x00FFFFFFu;
          for (std::uint32_t c = 0; c < kTuftVertices; ++c) expanded[out++] = {src.x, src.y, src.z, baseLook | (c << 24)};
        }
        ok = RenderLayer_UploadBuffer(frame, entry.buffer, expanded.data(), expanded.size() * sizeof(BladeVertex));
      }
      if (!ok) {
        RenderLayer_DestroyBuffer(frame.device, entry.buffer);
        Fail(frame.device, "a chunk's blades could not be uploaded");
        return;
      }
      g_state.buffers.emplace(chunk.serial, entry);
      any = true;
    }
    if (!any) return;

    if (!RenderLayer_CopyTarget(frame, g_state.color.res)) {
      Fail(frame.device, "the picture could not be copied");
      return;
    }
    const bool held = in.trample.texels != nullptr;
    if (held && in.trample.revision != g_state.stepsRevision) {
      RenderLayer_UpdateTexture(frame, g_state.steps.res, in.trample.texels->data(), TrampleGrid::kSide * 4, TrampleGrid::kSide * TrampleGrid::kSide * 4);
      g_state.stepsRevision = in.trample.revision;
    }

    std::uint64_t vertices = 0;
    std::uint64_t tuftsDrawn = 0;

    if (g_state.instanced) {
      // Pass 0 (offscreen point cache): prepare each visible tuft once into TuftCache.
      FillSharedUniforms(g_state.prep, in, w, h, kx, ky, held);
      resource_view prepTextures[kTextures] = {};
      if (g_state.prep.textures[kColor] >= 0) prepTextures[g_state.prep.textures[kColor]] = g_state.color.view;
      if (g_state.prep.textures[kStepsTex] >= 0) prepTextures[g_state.prep.textures[kStepsTex]] = g_state.steps.view;
      RenderLayer_BindPassTo(g_state.prep.program, frame, 0, g_state.cache, g_state.prep.uniforms.data(), prepTextures);
      for (const ChunkDraw& d : in.draws) {
        const unsigned tufts = d.vertices / kTuftVertices;
        if (!tufts) continue;
        const GrassChunk& chunk = *resident[d.chunk];
        const auto found = g_state.buffers.find(chunk.serial);
        if (found == g_state.buffers.end()) continue;
        RenderLayer_DrawBuffer(frame, found->second.buffer, sizeof(InstanceVertex), 0, tufts);
      }

      // Transition TuftCache to shader_resource once for both world passes.
      const resource_view cacheView = RenderLayer_TargetTexture(frame, g_state.cache);
      FillSharedUniforms(g_state.draw, in, w, h, kx, ky, held);
      resource_view drawTextures[kTextures] = {};
      if (g_state.draw.textures[kCardTex] >= 0) drawTextures[g_state.draw.textures[kCardTex]] = g_state.card.view;
      if (g_state.draw.textures[kTuftTex] >= 0) drawTextures[g_state.draw.textures[kTuftTex]] = cacheView;
      for (unsigned pass = 0; pass < 2; ++pass) {
        Set(g_state.draw, kMisc, in.time, held ? 1.0f : 0.0f, static_cast<float>(in.palette), pass == 0 ? kCoreReach : 1e9f);
        const bool bound = pass == 0 ? RenderLayer_BindPassDepthWrite(g_state.draw.program, frame, 0, g_state.draw.uniforms.data(), drawTextures)
                                     : RenderLayer_BindPassDepth(g_state.draw.program, frame, 1, g_state.draw.uniforms.data(), drawTextures);
        if (!bound) {
          Fail(frame.device, "the world's depth cannot be tested");
          return;
        }
        // Core (pass 0): nearest-first for early-Z; Edge (pass 1): farthest-first for blending.
        const size_t n = in.draws.size();
        for (size_t idx = 0; idx < n; ++idx) {
          const ChunkDraw& d = pass == 0 ? in.draws[n - 1 - idx] : in.draws[idx];
          const unsigned tufts = d.vertices / kTuftVertices;
          if (!tufts) continue;
          const GrassChunk& chunk = *resident[d.chunk];
          if (pass == 0) {
            const float dx = std::max({chunk.box[0] - in.target[0], 0.0f, in.target[0] - chunk.box[3]});
            const float dz = std::max({chunk.box[2] - in.target[1], 0.0f, in.target[1] - chunk.box[5]});
            if (dx * dx + dz * dz > kCoreReach * kCoreReach) continue;
          }
          const auto found = g_state.buffers.find(chunk.serial);
          if (found == g_state.buffers.end()) continue;
          RenderLayer_DrawInstances(frame, found->second.buffer, sizeof(InstanceVertex), kTuftVertices, tufts);
          if (pass == 0) {
            vertices += d.vertices;
            tuftsDrawn += tufts;
          }
        }
      }
    } else {
      FillSharedUniforms(g_state.draw, in, w, h, kx, ky, held);
      resource_view drawTextures[kTextures] = {};
      if (g_state.draw.textures[kColor] >= 0) drawTextures[g_state.draw.textures[kColor]] = g_state.color.view;
      if (g_state.draw.textures[kStepsTex] >= 0) drawTextures[g_state.draw.textures[kStepsTex]] = g_state.steps.view;
      if (g_state.draw.textures[kCardTex] >= 0) drawTextures[g_state.draw.textures[kCardTex]] = g_state.card.view;
      for (unsigned pass = 0; pass < 2; ++pass) {
        Set(g_state.draw, kMisc, in.time, held ? 1.0f : 0.0f, static_cast<float>(in.palette), pass == 0 ? kCoreReach : 1e9f);
        const bool bound = pass == 0 ? RenderLayer_BindPassDepthWrite(g_state.draw.program, frame, 0, g_state.draw.uniforms.data(), drawTextures)
                                     : RenderLayer_BindPassDepth(g_state.draw.program, frame, 1, g_state.draw.uniforms.data(), drawTextures);
        if (!bound) {
          Fail(frame.device, "the world's depth cannot be tested");
          return;
        }
        const size_t n = in.draws.size();
        for (size_t idx = 0; idx < n; ++idx) {
          const ChunkDraw& d = pass == 0 ? in.draws[n - 1 - idx] : in.draws[idx];
          if (!d.vertices) continue;
          const GrassChunk& chunk = *resident[d.chunk];
          if (pass == 0) {
            const float dx = std::max({chunk.box[0] - in.target[0], 0.0f, in.target[0] - chunk.box[3]});
            const float dz = std::max({chunk.box[2] - in.target[1], 0.0f, in.target[1] - chunk.box[5]});
            if (dx * dx + dz * dz > kCoreReach * kCoreReach) continue;
          }
          const auto found = g_state.buffers.find(chunk.serial);
          if (found == g_state.buffers.end()) continue;
          RenderLayer_DrawBuffer(frame, found->second.buffer, sizeof(BladeVertex), 0, d.vertices);
          if (pass == 0) {
            vertices += d.vertices;
            tuftsDrawn += d.vertices / kTuftVertices;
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
    Destroy(g_state.color);
    Destroy(g_state.steps);
    Destroy(g_state.card);
    RenderLayer_DestroyProgram(g_state.prep.program);
    RenderLayer_DestroyProgram(g_state.draw.program);
    g_state = {};
  }
}
