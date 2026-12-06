#include "Shaders.h"

namespace enhanced {
  // DX12: VSMain draws a full-screen triangle from SV_VertexID and k[] are root constants. DX9 (ps_3_0 needs vs_3_0):
  // VSMain takes a clip-space quad and k[] are c0-c10 of both shaders.
  const char kShaderSource[] = R"(
#ifdef DX12
cbuffer PassConstants : register(b0) { float4 k[11]; };
Texture2D t0 : register(t0);
Texture2D t1 : register(t1);
Texture3D t2 : register(t2);
Texture3D t3 : register(t3);
SamplerState linearClamp : register(s0);
#define S0(uv) t0.SampleLevel(linearClamp, uv, 0)
#define S1(uv) t1.SampleLevel(linearClamp, uv, 0)
#define S2(uvw) t2.SampleLevel(linearClamp, uvw, 0)
#define S3(uvw) t3.SampleLevel(linearClamp, uvw, 0)
struct VSOut { float4 position : SV_Position; float2 uv : TEXCOORD0; };
VSOut VSMain(uint id : SV_VertexID) {
  VSOut o;
  float2 p = float2((id << 1) & 2, id & 2);
  o.position = float4(p * float2(2.0, -2.0) + float2(-1.0, 1.0), 0.0, 1.0);
  o.uv = p;
  return o;
}
#define TARGET SV_Target
#define PSIn VSOut
#else
float4 k[11] : register(c0);
sampler2D s0 : register(s0);
sampler2D s1 : register(s1);
sampler3D s2 : register(s2);
sampler3D s3 : register(s3);
#define S0(uv) tex2Dlod(s0, float4(uv, 0, 0))
#define S1(uv) tex2Dlod(s1, float4(uv, 0, 0))
#define S2(uvw) tex3Dlod(s2, float4(uvw, 0))
#define S3(uvw) tex3Dlod(s3, float4(uvw, 0))
struct VSOut { float4 position : POSITION; float2 uv : TEXCOORD0; };
// Clip-space quad; D3D9 pixel centres sit half a pixel from D3D10+'s, so the quad moves by that much.
VSOut VSMain(float4 position : POSITION, float2 uv : TEXCOORD0) {
  VSOut o;
  o.position = float4(position.x - k[0].x, position.y + k[0].y, 0.0, 1.0);
  o.uv = uv;
  return o;
}
// ps_3_0 cannot read POSITION.
struct PSIn { float2 uv : TEXCOORD0; };
#define TARGET COLOR0
#endif

static const float LutSize = 32.0;

float3 Lut2(float3 c) { return S2(saturate(c) * ((LutSize - 1.0) / LutSize) + 0.5 / LutSize).rgb; }
float3 Lut3(float3 c) { return S3(saturate(c) * ((LutSize - 1.0) / LutSize) + 0.5 / LutSize).rgb; }
float Luma(float3 c) { return dot(c, float3(0.2126, 0.7152, 0.0722)); }
// Continuous translation through randomly populated cells; every row has its own layout.
float Hash(float2 p) {
  float3 h = frac(p.xyx * float3(0.1031, 0.1030, 0.0973));
  h += dot(h, h.yzx + 33.33);
  return frac((h.x + h.y) * h.z);
}
// Light diffusion, built like Unreal Engine 5's and Call of Duty: Advanced Warfare's bloom (Jimenez, "Next Generation
// Post Processing", SIGGRAPH 2014): a chain of half-size levels made with a 13-tap filter, then merged back up with a
// 3x3 tent, so the glow is wide and smooth. The game's image is low dynamic range: it is expanded with a bounded
// inverse tonemap whose white is 4 times the scene's mid range (ToLdr undoes it exactly), so a pixel keeps its own
// energy. An unbounded expansion (inverse Reinhard) turns a pale stone ground into a light 10 to 50 times brighter than
// it is, and the whole floor glows.
static const float HdrWhite = 4.0;
float3 ToHdr(float3 c) { return c / (1.0 - saturate(c) * (1.0 - 1.0 / HdrWhite)); }
float3 ToLdr(float3 h) { return h / (1.0 + h * (1.0 - 1.0 / HdrWhite)); }

// 13 taps around uv, k[4].xy the source's texel size; `karis` weighs each group of 4 by 1 / (1 + luma) so a single
// bright pixel (a sprite's sparkle) does not flicker into a blob.
float3 Down13(float2 uv, bool karis) {
  float2 d = k[4].xy;
  float3 a = S0(uv + d * float2(-2, -2)).rgb, b = S0(uv + d * float2(0, -2)).rgb, c = S0(uv + d * float2(2, -2)).rgb;
  float3 e = S0(uv + d * float2(-1, -1)).rgb, f = S0(uv + d * float2(1, -1)).rgb;
  float3 g = S0(uv + d * float2(-2, 0)).rgb, h = S0(uv).rgb, l = S0(uv + d * float2(2, 0)).rgb;
  float3 m = S0(uv + d * float2(-1, 1)).rgb, n = S0(uv + d * float2(1, 1)).rgb;
  float3 o = S0(uv + d * float2(-2, 2)).rgb, p = S0(uv + d * float2(0, 2)).rgb, q = S0(uv + d * float2(2, 2)).rgb;
  float3 g0 = (e + f + m + n) * 0.25, g1 = (a + b + g + h) * 0.25, g2 = (b + c + h + l) * 0.25;
  float3 g3 = (g + h + o + p) * 0.25, g4 = (h + l + p + q) * 0.25;
  if (!karis) return g0 * 0.5 + (g1 + g2 + g3 + g4) * 0.125;
  float w0 = 0.5 / (1.0 + Luma(g0)), w1 = 0.125 / (1.0 + Luma(g1)), w2 = 0.125 / (1.0 + Luma(g2));
  float w3 = 0.125 / (1.0 + Luma(g3)), w4 = 0.125 / (1.0 + Luma(g4));
  return (g0 * w0 + g1 * w1 + g2 * w2 + g3 * w3 + g4 * w4) / (w0 + w1 + w2 + w3 + w4);
}

// World -> first level: expanded, then a quadratic soft knee around a threshold of 2 (0.8 on screen). Only the
// energy above it glows: a pale ground adds a little, white sparks and spell effects at the top of the range add most.
float4 PSBloomPrefilter(PSIn i) : TARGET {
  float3 c = ToHdr(Down13(i.uv, true));
  float bright = max(c.r, max(c.g, c.b));
  const float threshold = 2.0, knee = 1.0;
  float soft = clamp(bright - threshold + knee, 0.0, 2.0 * knee);
  soft = soft * soft / (4.0 * knee + 0.00001);
  float keep = max(soft, bright - threshold) / max(bright, 0.00001);
  return float4(c * keep, 1.0);
}

// One level -> the next, half its size.
float4 PSBloomDown(PSIn i) : TARGET { return float4(Down13(i.uv, false), 1.0); }

// The smaller level (s0, k[4].xy its texel) blown up with a 3x3 tent onto this level (s1); k[4].z how far the light
// spreads to the wider levels.
float4 PSBloomUp(PSIn i) : TARGET {
  float2 d = k[4].xy;
  float3 c = S0(i.uv).rgb * 4.0;
  c += (S0(i.uv + float2(d.x, 0)).rgb + S0(i.uv - float2(d.x, 0)).rgb + S0(i.uv + float2(0, d.y)).rgb + S0(i.uv - float2(0, d.y)).rgb) * 2.0;
  c += S0(i.uv + d).rgb + S0(i.uv - d).rgb + S0(i.uv + float2(d.x, -d.y)).rgb + S0(i.uv + float2(-d.x, d.y)).rgb;
  return float4(lerp(S1(i.uv).rgb, c / 16.0, k[4].z), 1.0);
}

// Distance from the player's character in units of its radius (k[9]); the shape is taller than wide, like a sprite.
float FocusDistance(float2 uv, float aspect) {
  float2 d = (uv - k[9].xy) * float2(aspect, 1.0) / max(k[9].z, 0.0001);
  return length(d * float2(1.6, 1.0));
}

// Tilt-shift works on distances in the world, not on screen positions.
#ifdef DX12
float SceneZ(float2 uv) { return 1.0; }
#else
sampler2D s4 : register(s4);
float SceneZ(float2 uv) { return tex2Dlod(s4, float4(uv, 0, 0)).r; }
#endif
// How far from the camera what is drawn at uv is: from the world's depth buffer when there is one (k[9].w > 0),
// otherwise as if everything lay on the ground plane.
float ViewDepth(float2 uv) {
  if (k[9].w > 0.0) return k[8].w / max(1.0 - SceneZ(uv) / k[9].w, 0.000001);
  return rcp(max(dot(float3(uv, 1), float3(k[4].w, k[5].w, k[6].w)), 1.0 / 1500.0));
}
// The blur radius in pixels of what is drawn at uv, `depth` from the camera. The lens is focused on an upright plane
// through the player, across the view: what counts is how far along the ground a thing is before or behind that
// plane (k[10]), not its distance from the camera, which changes with its height. A tree beside the player is sharp
// from foot to top. Nothing within a slab around the plane, then growing with the distance from it.
// Overlays that stand in no place of the world (emotes, skill names, damage numbers: render.flatDepth, drawn at a fixed
// reciprocal depth of about 0.1 by CRenderObject::CalcDepth) write the depth buffer at the near plane (k[8].w). Read as
// a place, they would be the nearest and most out-of-focus thing on screen and spread a wide blur over everything
// around them; they are sharp and spread nothing.
float Confusion(float2 uv, float depth) {
  if (depth < k[8].w * 2.0) return 0.0;
  float along = depth * dot(float3(uv, 1), k[10].xyz) + k[10].w;
  float off = max(abs(along) / k[2].w - 0.10, 0.0);
  return min(off * 0.05, 0.022) * k[0].w * k[2].z;
}

float4 PSFinal(PSIn i) : TARGET {
  float2 uv = i.uv;
  float2 px = k[0].xy;

  float t = k[2].y;
  float2 p = uv * float2(k[0].z * px.y, 1);
  float3 base = S0(uv).rgb;
  float3 scene = base;
  // Tilt-shift: a lens focused on the player's row of the ground. Each pixel is blurred by where the thing drawn
  // there stands in the world, so a roof, the ground behind it and a tree in front each get their own blur.
  float soft = 0.0;
  if (k[2].z > 0.0) {
    float depth0 = ViewDepth(uv);
    float coc0 = Confusion(uv, depth0);
    // What is nearer and out of focus spreads over what is behind it: the search reaches as far as a nearer
    // neighbour's blur does.
    static const float2 probes[4] = {float2(-1, -1), float2(1, -1), float2(-1, 1), float2(1, 1)};
    float reach = coc0;
    float2 probe = px * (0.011 * k[0].w * k[2].z);
    [unroll] for (int q = 0; q < 4; ++q) {
      float2 at = uv + probes[q] * probe;
      float d = ViewDepth(at);
      if (d < depth0) reach = max(reach, Confusion(at, d));
    }
    if (reach > 0.5) {
      float3 sum = scene;
      float weight = 1.0;
      [unroll] for (int j = 0; j < 20; ++j) {
        float angle = j * 2.39996323;
        float r = reach * sqrt((j + 0.5) / 20.0);
        float2 tap = uv + px * r * float2(cos(angle), sin(angle));
        float d = ViewDepth(tap);
        float coc = Confusion(tap, d);
        // What is behind this pixel does not spread onto it more than this pixel is blurred itself.
        if (d > depth0) coc = min(coc, coc0 * 2.0);
        // A tap counts when its own blur reaches this pixel: what is in focus never leaks into the blur around it.
        float w = saturate(coc - r + 1.0);
        sum += S0(tap).rgb * w;
        weight += w;
      }
      scene = sum / weight;
    }
    soft = saturate(coc0 * 0.5);
  }
  // First colour transform: the weather / time-of-day look.
  float3 c = Lut2(scene);

  // Contrast-adaptive sharpening on the transformed image, from the luma of the 4 neighbours. Not where the
  // tilt-shift blurs.
  if (k[1].x > 0.0 && soft < 1.0) {
    float3 n = S0(uv + float2(0, -px.y)).rgb;
    float3 s = S0(uv + float2(0, px.y)).rgb;
    float3 w = S0(uv + float2(-px.x, 0)).rgb;
    float3 e = S0(uv + float2(px.x, 0)).rgb;
    float3 mn = min(base, min(min(n, s), min(w, e)));
    float3 mx = max(base, max(max(n, s), max(w, e)));
    float3 amp = sqrt(saturate(min(mn, 1.0 - mx) / max(mx, 0.0001)));
    float3 detail = base - (n + s + w + e) * 0.25;
    c += detail * amp * k[1].x * 2.0 * (1.0 - soft);
  }

  // Fog thickens with the ground's distance (k[4..6].w), in drifting banks.
  if (k[3].w > 0.0) {
    float bank = sin(p.x * 5 + p.y * 8 + t * 0.19 + sin(p.y * 5 - t * 0.11));
    float veil = sin(p.x * 13 - p.y * 9 - t * 0.33 + bank);
    // At and above the ground horizon there is no forward intersection: use the far fog limit.
    float invDepth = dot(float3(i.uv, 1), float3(k[4].w, k[5].w, k[6].w));
    float depth = rcp(max(invDepth, 1.0 / 1500.0));
    float f = k[3].w * smoothstep(90.0, 900.0, depth) * saturate(0.70 + bank * 0.26 + veil * 0.14);
    c = lerp(c, k[3].rgb, f);
  }

  // Light diffusion: the glow added in the expanded range, like a lens scattering a fraction of the light (Unreal
  // Engine's bloom intensity), and compressed back: where nothing glows the picture is exactly the same.
  if (k[1].y > 0.0) {
    c = ToLdr(ToHdr(c) + S1(uv).rgb * (k[1].y * 0.3));
  }

  if (k[8].z > 0) {
    float2 ray = k[8].xy - uv;
    float illumination = 0;
    [unroll] for (int j = 1; j <= 6; ++j) {
      float y = Luma(S1(uv + ray * (j * 0.095)).rgb);
      illumination += y / (1.0 + y);
    }
    float halo = saturate(1 - length(ray * float2(k[0].z * px.y, 1)));
    c += (1 - saturate(c)) * k[3].rgb * k[8].z * (illumination * 0.10 + halo * halo * 0.06);
  }

  // Second colour transform: the cinematic grade.
  c = Lut3(c);

  float gray = k[2].x;
  if (gray > 0.0) {
    c = lerp(c, Luma(c).xxx, gray);
  }

  if (k[1].w > 0.0) {
    float2 v = uv - 0.5;
    v.x *= k[0].z / k[0].w;
    c *= 1.0 - k[1].w * smoothstep(0.35, 1.0, dot(v, v) * 1.6);
  }

  return float4(saturate(c), 1.0);
}
)";
  const unsigned kShaderSourceLength = sizeof(kShaderSource) - 1;
}
