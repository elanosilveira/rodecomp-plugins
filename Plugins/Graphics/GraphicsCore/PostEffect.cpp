#include "PostEffect.h"

#include "ColorLut.h"
#include "LutMath.h"
#include "FrameState.h"
#include "PassConstants.h"
#include "Settings.h"
#include "Sun.h"
#include "WindowIntegration.h"

#include "RenderLayerApi.h"

#include "RoPlugin.h"

#include <windows.h>

#include <cstdint>
#include <cstring>
#include <string>
#include <vector>

namespace enhanced {
  namespace {
    using namespace reshade::api;

    // Every pass draws one full-target triangle; RenderLayer puts clip space on the same pixels on every device, so
    // uv is a pixel's centre in its target on both renderers.
    // Skip the first line when there is no provider: no extra samplers or local lighting shader in that case.
    const char kSource[] = R"(#define WINDOW_LIGHTING
// k[] rows: PassConstants.h.
uniform float4 k[14];

texture SourceTexture;
texture SecondTexture;
texture3D WeatherTexture { Width = 32; Height = 32; Depth = 32; Format = RGBA8; };
texture3D GradeTexture { Width = 32; Height = 32; Depth = 32; Format = RGBA8; };
texture DepthTexture { Format = R32F; };
#ifdef WINDOW_LIGHTING
texture PaneTexture { Format = RG32F; };
texture PoolTexture { Format = RGBA16F; };
sampler Pools { Texture = PoolTexture; MinFilter = POINT; MagFilter = POINT; MipFilter = POINT; };
texture TorchTexture { Format = RGBA16F; };
sampler Torches { Texture = TorchTexture; MinFilter = POINT; MagFilter = POINT; MipFilter = POINT; };
sampler Pane { Texture = PaneTexture; MinFilter = POINT; MagFilter = POINT; MipFilter = POINT; };
#endif
sampler S0s { Texture = SourceTexture; MinFilter = LINEAR; MagFilter = LINEAR; MipFilter = POINT; };
sampler S1s { Texture = SecondTexture; MinFilter = LINEAR; MagFilter = LINEAR; MipFilter = POINT; };
sampler3D S2s { Texture = WeatherTexture; MinFilter = LINEAR; MagFilter = LINEAR; MipFilter = POINT; };
sampler3D S3s { Texture = GradeTexture; MinFilter = LINEAR; MagFilter = LINEAR; MipFilter = POINT; };
sampler Depth { Texture = DepthTexture; MinFilter = POINT; MagFilter = POINT; MipFilter = POINT; };
float4 S0(float2 uv) { return tex2Dlod(S0s, float4(uv, 0.0, 0.0)); }
float4 S1(float2 uv) { return tex2Dlod(S1s, float4(uv, 0.0, 0.0)); }

struct VSOut { float4 position : SV_Position; float2 uv : TEXCOORD0; };
// A full-target triangle from clip-space corners; uv 0 at the top left, 1 at the bottom right.
VSOut VSMain(float2 clip : TEXCOORD0) {
  VSOut o;
  o.position = float4(clip, 0.0, 1.0);
  o.uv = clip * float2(0.5, -0.5) + 0.5;
  return o;
}

static const float LutSize = 32.0;

float3 Lut2(float3 c) { return tex3Dlod(S2s, float4(saturate(c) * ((LutSize - 1.0) / LutSize) + 0.5 / LutSize, 0.0)).rgb; }
float3 Lut3(float3 c) { return tex3Dlod(S3s, float4(saturate(c) * ((LutSize - 1.0) / LutSize) + 0.5 / LutSize, 0.0)).rgb; }
float Luma(float3 c) { return dot(c, float3(0.2126, 0.7152, 0.0722)); }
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
float4 PSBloomPrefilter(VSOut i) : SV_Target { float2 uv = i.uv;
  float3 c = ToHdr(Down13(uv, true));
  float bright = max(c.r, max(c.g, c.b));
  const float threshold = 2.0, knee = 1.0;
  float soft = clamp(bright - threshold + knee, 0.0, 2.0 * knee);
  soft = soft * soft / (4.0 * knee + 0.00001);
  float keep = max(soft, bright - threshold) / max(bright, 0.00001);
  return float4(c * keep, 1.0);
}

// One level -> the next, half its size.
float4 PSBloomDown(VSOut i) : SV_Target { float2 uv = i.uv; return float4(Down13(uv, false), 1.0); }

// The smaller level (SourceTexture, k[4].xy its texel) blown up with a 3x3 tent onto this level (SecondTexture); k[4].z
// how far the light spreads to the wider levels.
float4 PSBloomUp(VSOut i) : SV_Target { float2 uv = i.uv;
  float2 d = k[4].xy;
  float3 c = S0(uv).rgb * 4.0;
  c += (S0(uv + float2(d.x, 0)).rgb + S0(uv - float2(d.x, 0)).rgb + S0(uv + float2(0, d.y)).rgb + S0(uv - float2(0, d.y)).rgb) * 2.0;
  c += S0(uv + d).rgb + S0(uv - d).rgb + S0(uv + float2(d.x, -d.y)).rgb + S0(uv + float2(-d.x, d.y)).rgb;
  return float4(lerp(S1(uv).rgb, c / 16.0, k[4].z), 1.0);
}

// Tilt-shift works on distances in the world, not on screen positions.
// How far from the camera what is drawn at uv is: from the world's depth buffer when there is one (k[9].w > 0),
// otherwise as if everything lay on the ground plane.
float ViewDepth(float2 uv) {
  if (k[9].w > 0.0) return k[8].w / max(1.0 - tex2Dlod(Depth, float4(uv, 0.0, 0.0)).r / k[9].w, 0.000001);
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

float4 PSFinal(VSOut i) : SV_Target { float2 uv = i.uv;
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
    float reach = coc0;
    float2 probe = px * (0.011 * k[0].w * k[2].z);
    [unroll] for (int q = 0; q < 4; ++q) {
      float2 at = uv + float2(q == 0 || q == 2 ? -1.0 : 1.0, q < 2 ? -1.0 : 1.0) * probe;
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
  // RO supplies a display image, not an HDR scene buffer. Approximate linear light for exposure
  // and saturation, then apply the display-referred tints before the static weather preset.
  float3 daylight = scene;
  if (k[11].w > 0.0) {
    float3 irradiance = k[11].rgb;
#ifdef WINDOW_LIGHTING
    if (k[7].y > 0.0) {
      float4 pool = tex2Dlod(Pools, float4(uv, 0.0, 0.0));
      float surface = 1024.0 * pool.a / max(pool.r, 0.0001);
      irradiance += pool.rgb * smoothstep(-1.0, -0.15, ViewDepth(uv) - surface);
    }
#endif
    float3 lightRGB = scene * scene * irradiance;
    float luminance = Luma(lightRGB);
    // Low-light approximation: greater blue-green sensitivity only in dim areas. Lit surfaces
    // recover their colour as their luminance rises, regardless of the sprite or material hue.
    float dim = k[1].z * (1.0 - smoothstep(0.015, 0.28, luminance));
    float rod = dot(lightRGB, float3(0.08, 0.72, 0.20));
    luminance = lerp(luminance, rod, 0.55 * dim);
    float chroma = lerp(k[11].w, 0.97, k[1].z - dim) * (1.0 - 0.12 * dim);
    lightRGB = lerp(float3(luminance, luminance, luminance), lightRGB, chroma);
    // A common shoulder keeps the hue of overlapping lights and leaves midtones untouched.
    float peak = max(lightRGB.r, max(lightRGB.g, lightRGB.b));
    float excess = max(0.0, peak - 0.55);
    lightRGB *= 1.0 - k[1].z * excess * excess / ((0.45 + excess) * max(peak, 0.0001));
    lightRGB = sqrt(saturate(lightRGB));
    lightRGB = saturate(lightRGB + lerp(k[12].rgb, k[13].rgb, Luma(lightRGB)));
    lightRGB = lerp(lightRGB, lightRGB * lightRGB * (3.0 - 2.0 * lightRGB), k[12].w);
    daylight = pow(lightRGB, k[13].w);
#ifdef WINDOW_LIGHTING
    // Keep only visible glass warm, never a similarly coloured sprite or a foreground occluder.
    if (k[7].x > 0.0) {
      float2 glass = tex2Dlod(Pane, float4(uv, 0.0, 0.0)).rg;
      daylight = lerp(daylight, scene, saturate(glass.x) * step(glass.y - 0.1, ViewDepth(uv)));
    }
    // A fire's light (GraphicsCore_TorchPool) over the night as it now is: the lit surface in its own colours from
    // before the night (not the night's blue), warmed by half the light's colour and lifted on a curve that never
    // passes white - the brighter what is under it the less; several lights saturate instead of adding up.
    if (k[5].x > 0.0) {
      float4 fire = tex2Dlod(Torches, float4(uv, 0.0, 0.0));
      float amount = fire.r + fire.g + fire.b;
      if (amount > 0.0) {
        float surface = 1024.0 * fire.a / amount;
        float light = amount * smoothstep(-1.0, -0.15, ViewDepth(uv) - surface);
        float lum = Luma(daylight);
        // The pool exists only under a sky provider, which keeps indoor maps' own light: outdoors, and k[1].z how
        // much night it is. Under the open sky at night a bright surface is lit as a dark one (the night's grey gone
        // from it) but lifted no more than a moonlit night's surface is to a tenth over its day brightness: the moon
        // leaves about 60 % of the day's light, so at most 1.1 / 0.6 times the surface as the night shows it - the
        // same lift whatever our own night's depth (the darks lifted fourfold flattened a figure).
        float night = k[1].z;
        float w = (1.0 - exp(-2.4 * light)) * (1.0 - 0.6 * smoothstep(0.3, 0.8, lum) * (1.0 - night));
        float3 base = scene;
        float b = Luma(base);
        float target = lum * 4.0 / (1.0 + lum * 3.0);
        target = lerp(target, min(target, lum * (1.1 / 0.6)), night);
        float3 colour = fire.rgb / amount;
        float3 hue = base / max(b, 0.001) * lerp(float3(1.0, 1.0, 1.0), colour / max(Luma(colour), 0.05), 0.5);
        float3 warm = hue * (target / max(Luma(hue), 0.001));
        daylight = lerp(daylight, saturate(warm), w * 0.9);
      }
    }
#endif
  }
  // Bypass disabled transforms: even an identity RGBA8 LUT would quantise the colours.
  float3 c = k[7].w > 0.0 ? Lut2(daylight) : daylight;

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
    c += detail * amp * k[1].x * 2.0 * (1.0 - soft) * (1.0 - 0.7 * k[1].z);
  }

  // Fog thickens with the ground's distance (k[4..6].w), in drifting banks.
  if (k[3].w > 0.0) {
    float bank = sin(p.x * 5 + p.y * 8 + t * 0.19 + sin(p.y * 5 - t * 0.11));
    float veil = sin(p.x * 13 - p.y * 9 - t * 0.33 + bank);
    // At and above the ground horizon there is no forward intersection: use the far fog limit.
    float invDepth = dot(float3(uv, 1), float3(k[4].w, k[5].w, k[6].w));
    float depth = rcp(max(invDepth, 1.0 / 1500.0));
    float f = k[3].w * smoothstep(90.0, 900.0, depth) * saturate(0.70 + bank * 0.26 + veil * 0.14);
    c = lerp(c, k[3].rgb, f);
  }

  // Light diffusion: the glow added in the expanded range, like a lens scattering a fraction of the light (Unreal
  // Engine's bloom intensity), and compressed back: where nothing glows the picture is exactly the same.
  if (k[1].y > 0.0) {
    c = ToLdr(ToHdr(c) + S1(uv).rgb * (k[1].y * 0.3 * (1.0 - 0.45 * k[1].z)));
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

  if (k[7].z > 0.0) c = lerp(c, Lut3(c), k[7].z);

  float gray = k[2].x;
  if (gray > 0.0) {
    c = lerp(c, Luma(c), gray);
  }

  if (k[1].w > 0.0) {
    float2 v = uv - 0.5;
    v.x *= k[0].z / k[0].w;
    c *= 1.0 - k[1].w * (1.0 - 0.5 * k[1].z) * smoothstep(0.35, 1.0, dot(v, v) * 1.6);
  }

  return float4(saturate(c), 1.0);
}

// Passes, in PostEffect.cpp's Pass order.
technique Post {
  pass { VertexShader = VSMain; PixelShader = PSBloomPrefilter; }
  pass { VertexShader = VSMain; PixelShader = PSBloomDown; }
  pass { VertexShader = VSMain; PixelShader = PSBloomUp; }
  pass { VertexShader = VSMain; PixelShader = PSFinal; }
}
)";

    struct Vertex {
      float x, y;
    };
    constexpr Vertex kTriangle[3] = {{-1.0f, 1.0f}, {3.0f, 1.0f}, {-1.0f, -3.0f}};
    const input_element kInputs[] = {{0, "TEXCOORD", 0, format::r32g32_float, 0, 0}};

    // The technique's passes.
    enum Pass : unsigned { kPrefilter, kDown, kUp, kFinal };
    // The textures each pass reads.
    enum Texture { kSourceTex, kSecondTex, kWeatherTex, kGradeTex, kDepthTex, kPaneTex, kPoolTex, kTorchTex, kTextures };
    const char* const kTextureNames[kTextures] = {"SourceTexture", "SecondTexture", "WeatherTexture", "GradeTexture",
                                                  "DepthTexture",  "PaneTexture",   "PoolTexture",    "TorchTexture"};

    // Half-float levels: the glow is kept in a range above 1 until the final pass.
    constexpr format kBloomFormat = format::r16g16b16a16_float;

    PostFrame g_published[2];

    void Publish(void*) {
      // Publish can overlap the previous frame's World callback, which reads the other slot.
      PostFrame& post = g_published[RenderLayer_PublishIndex() & 1];
      if (!g_frame.pending) {
        post.view.pending = false;
        return;
      }
      post.view = g_frame;
      g_frame.pending = false;
      post.settings = g_settings;
      post.settingsRevision = g_settingsRevision;
      post.skyActive = SkyActive();
      if (post.skyActive) post.skyLook = GraphicsCore_SkyLook();
      post.skyNight = SkyNight();
      const auto now = GetTickCount64();
      static const auto start = now;
      post.seconds = static_cast<float>(now - start) * 0.001f;
    }

    // Build the expensive colour curves once per edit. Retarget from the last uploaded
    // image, not the last chosen preset: another click can arrive halfway through a fade.
    struct Transition {
      static constexpr unsigned size=LutSize*LutSize*LutSize;
      std::uint32_t from[size], target[size], current[size];
      unsigned generation=0;
      float progress=-1;
      template<class Weights>
      bool Update(const RenderLayerFrame& frame,Lut which,const Settings& s,const Weights& mix,resource texture) {
        if(!mix.active) { generation=0; return true; }
        if(generation!=mix.generation) {
          if(generation && generation+1==mix.generation) std::memcpy(from,current,sizeof(from));
          else if(mix.progress<1) lut::Fill(from,0.f,[](lut::Color c){return c;});
          BuildLut(which,s,target);
          generation=mix.generation;
          progress=-1;
        }
        if(progress==mix.progress) return true;
        progress=mix.progress;
        const unsigned t=unsigned(progress*256+0.5f);
        if(t==256) std::memcpy(current,target,sizeof(current));
        else for(unsigned i=0;i<size;++i) {
          constexpr unsigned mask=0xff00ff;
          const unsigned a=from[i], b=target[i];
          const unsigned rb=((a&mask)*(256-t)+(b&mask)*t+0x800080)>>8;
          const unsigned g=((a&0xff00)*(256-t)+(b&0xff00)*t+0x8000)>>8;
          current[i]=0xff000000|(rb&mask)|(g&0xff00);
        }
        return RenderLayer_UpdateTexture(frame,texture,current,LutSize*4,LutSize*LutSize*4);
      }
    };
    Transition transitions[2];

    struct State {
      device* owner = nullptr;
      bool failed = false;
      RenderLayerProgram* program = nullptr;
      int constants = -1;
      int textures[kTextures] = {};
      std::vector<unsigned char> uniforms;
      // Keep valid 3D views bound even for a disabled transform (RenderLayer's null view is 2D).
      resource luts[2] = {};
      resource_view lutViews[2] = {};
      unsigned revision = 0;
      // The world's picture, read by the bloom prefilter and the final pass.
      resource copy = {};
      resource_view copyView = {};
      unsigned width = 0, height = 0;
      format copyFormat = format::unknown;
      // Light diffusion: the downsampled levels, then the levels merged back up (up[0] is what the final pass reads).
      // Made the first frame that needs them and kept while the size stays.
      RenderLayerTarget* down[BloomLevels] = {};
      RenderLayerTarget* up[BloomLevels - 1] = {};
      // The night light pool when no window provider drew one (GraphicsCore_LightPool), cleared for poolIndex.
      RenderLayerTarget* pool = nullptr;
      unsigned poolWidth = 0, poolHeight = 0, poolIndex = ~0u;
      // The fires' light (GraphicsCore_TorchPool), cleared for torchIndex.
      RenderLayerTarget* torch = nullptr;
      unsigned torchWidth = 0, torchHeight = 0, torchIndex = ~0u;
    } g_state;

    void ReleaseSized() {
      device* d = g_state.owner;
      for (RenderLayerTarget*& level : g_state.down) RenderLayer_DestroyTarget(d, level), level = nullptr;
      for (RenderLayerTarget*& level : g_state.up) RenderLayer_DestroyTarget(d, level), level = nullptr;
      RenderLayer_DestroyTarget(d, g_state.pool);
      g_state.pool = nullptr;
      g_state.poolWidth = g_state.poolHeight = 0;
      g_state.poolIndex = ~0u;
      RenderLayer_DestroyTarget(d, g_state.torch);
      g_state.torch = nullptr;
      g_state.torchWidth = g_state.torchHeight = 0;
      g_state.torchIndex = ~0u;
      if (g_state.copyView != 0) d->destroy_resource_view(g_state.copyView);
      if (g_state.copy != 0) d->destroy_resource(g_state.copy);
      g_state.copy = {};
      g_state.copyView = {};
      g_state.width = g_state.height = 0;
    }

    void ReleaseAll(device* d) {
      if (!d || d != g_state.owner) return;
      ReleaseSized();
      for (int i = 0; i < 2; ++i) {
        if (g_state.lutViews[i] != 0) d->destroy_resource_view(g_state.lutViews[i]);
        if (g_state.luts[i] != 0) d->destroy_resource(g_state.luts[i]);
      }
      RenderLayer_DestroyProgram(g_state.program);
      g_state = {};
      for(auto& blend:transitions) blend.generation=0;
    }

    bool Fail(device* d, const char* why) {
      g_host->Log("%s: post-processing unavailable (%s)", kName, why);
      ReleaseAll(g_state.owner);
      g_state.owner = d;
      g_state.failed = true;
      return false;
    }

    bool CreateLuts(device* d) {
      const resource_desc desc(resource_type::texture_3d, LutSize, LutSize, LutSize, 1, format::r8g8b8a8_unorm, 1, memory_heap::default_,
                               resource_usage::copy_dest | resource_usage::shader_resource);
      for (int i = 0; i < 2; ++i) {
        if (!d->create_resource(desc, nullptr, resource_usage::shader_resource, &g_state.luts[i]) ||
            !d->create_resource_view(g_state.luts[i], resource_usage::shader_resource,
                                     resource_view_desc(resource_view_type::texture_3d, format::r8g8b8a8_unorm, 0, 1, 0, 1), &g_state.lutViews[i]))
          return false;
      }
      return true;
    }

    bool CreateSized(const RenderLayerFrame& frame) {
      ReleaseSized();
      const resource_desc desc(frame.width, frame.height, 1, 1, frame.format, 1, memory_heap::default_,
                               resource_usage::copy_dest | resource_usage::shader_resource);
      if (!frame.device->create_resource(desc, nullptr, resource_usage::shader_resource, &g_state.copy) ||
          !frame.device->create_resource_view(g_state.copy, resource_usage::shader_resource, resource_view_desc(format_to_default_typed(frame.format)),
                                              &g_state.copyView))
        return false;
      g_state.width = frame.width;
      g_state.height = frame.height;
      g_state.copyFormat = frame.format;
      return true;
    }

    bool CreateBloom(const RenderLayerFrame& frame) {
      for (unsigned i = 0; i < BloomLevels; ++i) {
        const unsigned w = BloomLevelSize(frame.width, i), h = BloomLevelSize(frame.height, i);
        g_state.down[i] = RenderLayer_CreateTarget(frame.device, w, h, kBloomFormat, false);
        if (!g_state.down[i]) return false;
        if (i + 1 < BloomLevels && !(g_state.up[i] = RenderLayer_CreateTarget(frame.device, w, h, kBloomFormat, false))) return false;
      }
      return true;
    }

    bool Prepare(const RenderLayerFrame& frame, const PostFrame& post, bool bloom) {
      if (g_state.owner != frame.device) {
        ReleaseAll(g_state.owner);
        g_state.owner = frame.device;
      }
      if (g_state.failed) return false;
      const bool updateLuts = !g_state.program || g_state.revision != post.settingsRevision;
      if (!g_state.program) {
        std::string errors;
        const char* source = HasWindowLighting() ? kSource : std::strchr(kSource, '\n');
        g_state.program = RenderLayer_CreateProgram(frame.device, frame.format, source, kInputs, 1, errors);
        if (!g_state.program) {
          g_host->Log("%s: post-processing shader: %s", kName, errors.c_str());
          return Fail(frame.device, "its shader could not be built");
        }
        g_state.constants = RenderLayer_Uniform(g_state.program, "k");
        for (int i = 0; i < kTextures; ++i) g_state.textures[i] = RenderLayer_Texture(g_state.program, kTextureNames[i]);
        g_state.uniforms.assign(RenderLayer_UniformSize(g_state.program), 0);
        if (g_state.constants < 0 || !CreateLuts(frame.device)) return Fail(frame.device, "its colour transforms could not be created");
        g_host->Log("%s: post-processing ready", kName);
      }
      if (updateLuts) {
        // A slider edit should only rebuild the transform it changes, never an inactive one.
        const Settings& s = post.settings;
        if (!transitions[0].Update(frame,Lut::Weather,s,s.weatherMix,g_state.luts[0]) ||
            !transitions[1].Update(frame,Lut::Grade,s,s.gradeMix,g_state.luts[1]))
          return Fail(frame.device, "its colour transforms could not be filled");
        g_state.revision = post.settingsRevision;
      }
      if (g_state.width != frame.width || g_state.height != frame.height || g_state.copyFormat != frame.format) {
        if (!CreateSized(frame)) {
          g_host->Log("%s: post-processing textures for %ux%u could not be created", kName, frame.width, frame.height);
          ReleaseSized();
          return false;
        }
      }
      if (bloom && !g_state.down[0] && !CreateBloom(frame)) {
        g_host->Log("%s: light diffusion textures for %ux%u could not be created", kName, frame.width, frame.height);
        ReleaseSized();
        return false;
      }
      return true;
    }

    void SetConstants(const Constants& constants) {
      std::memcpy(g_state.uniforms.data() + g_state.constants, constants.k, sizeof(constants.k));
    }

    // Draws `pass` into `target` (the frame's picture when null) from `source` and `second`.
    void Run(const RenderLayerFrame& frame, Pass pass, RenderLayerTarget* target, resource_view source, resource_view second,
             resource_view depth, resource_view glass = resource_view{0}, resource_view pool = resource_view{0},
             resource_view torch = resource_view{0}) {
      resource_view views[kTextures] = {};
      const resource_view wanted[kTextures] = {source, second, g_state.lutViews[0], g_state.lutViews[1], depth, glass, pool, torch};
      for (int i = 0; i < kTextures; ++i)
        if (g_state.textures[i] >= 0) views[g_state.textures[i]] = wanted[i];
      if (target)
        RenderLayer_BindPassTo(g_state.program, frame, pass, target, g_state.uniforms.data(), views);
      else
        RenderLayer_BindPass(g_state.program, frame, pass, g_state.uniforms.data(), views);
      RenderLayer_Draw(frame, kTriangle, 3, sizeof(Vertex));
    }

    void World(const RenderLayerFrame& frame, void*) {
      const PostFrame& post = g_published[frame.publishedIndex & 1];
      if (!post.view.pending) return;
      const bool bloom = post.settings.Bloom(post.skyActive && post.skyLook.rays > 0.0f);
      if (!Prepare(frame, post, bloom)) return;
      const WindowTargets targets = GetWindowTargets(frame);
      const resource_view glass = targets.glass ? RenderLayer_TargetTexture(frame, targets.glass) : resource_view{0};
      RenderLayerTarget* const poolTarget = targets.pool ? targets.pool : g_state.poolIndex == frame.publishedIndex ? g_state.pool : nullptr;
      const resource_view pool = poolTarget ? RenderLayer_TargetTexture(frame, poolTarget) : resource_view{0};
      const resource_view torch =
        g_state.torch && g_state.torchIndex == frame.publishedIndex ? RenderLayer_TargetTexture(frame, g_state.torch) : resource_view{0};
      const resource_view depth =
        post.settings.tiltShift > 0.0f || glass != 0 || pool != 0 || torch != 0 ? RenderLayer_ReadDepth(frame) : resource_view{0};
      RenderLayer_MarkGpu(frame, "before post-processing");
      if (!RenderLayer_CopyTarget(frame, g_state.copy)) return;

      Constants constants;
      if (bloom) {
        RenderLayerTarget** down = g_state.down;
        RenderLayerTarget** up = g_state.up;
        // Each pass renders one level from the previous ones: a level is a render target while written, read after.
        unsigned w = frame.width, h = frame.height;
        resource_view from = g_state.copyView;
        for (unsigned i = 0; i < BloomLevels; ++i) {
          FillPassConstants(constants, BloomLevelSize(frame.width, i), BloomLevelSize(frame.height, i), 1.0f / w, 1.0f / h);
          SetConstants(constants);
          Run(frame, i == 0 ? kPrefilter : kDown, down[i], from, {0}, {0});
          from = RenderLayer_TargetTexture(frame, down[i]);
          w = BloomLevelSize(frame.width, i), h = BloomLevelSize(frame.height, i);
        }
        for (unsigned i = BloomLevels - 1; i-- > 0;) {
          // What a merge reads below its level: the smallest level as downsampled, then the merged ones.
          RenderLayerTarget* below = i + 2 == BloomLevels ? down[i + 1] : up[i + 1];
          FillPassConstants(constants, BloomLevelSize(frame.width, i), BloomLevelSize(frame.height, i), 1.0f / BloomLevelSize(frame.width, i + 1),
                            1.0f / BloomLevelSize(frame.height, i + 1));
          constants.k[4][2] = BloomScatter;
          SetConstants(constants);
          Run(frame, kUp, up[i], RenderLayer_TargetTexture(frame, below), RenderLayer_TargetTexture(frame, down[i]), {0});
        }
        RenderLayer_MarkGpu(frame, "light diffusion");
      }

      FillFinalConstants(constants, frame.width, frame.height, post);
      if (depth != 0) {
        constants.k[7][0] = glass != 0 ? 1.0f : 0.0f;
        constants.k[7][1] = pool != 0 ? 1.0f : 0.0f;
        constants.k[5][0] = torch != 0 ? 1.0f : 0.0f;
        constants.k[8][3] = post.view.depthDecode[0];
        constants.k[9][3] = post.view.depthDecode[1];
      }
      SetConstants(constants);
      Run(frame, kFinal, nullptr, g_state.copyView, bloom ? RenderLayer_TargetTexture(frame, g_state.up[0]) : resource_view{0}, depth, glass, pool,
          torch);
      RenderLayer_MarkGpu(frame, "post-processing");
    }

    void Release(device* d, void*) {
      ReleaseAll(d);
    }
  }

  extern "C" GRAPHICSCORE_API RenderLayerTarget* GraphicsCore_LightPool(const RenderLayerFrame& frame) {
    const PostFrame& post = g_published[frame.publishedIndex & 1];
    if (!LightPoolWanted() || !post.view.pending || !post.skyActive || g_state.failed || !g_state.program || g_state.owner != frame.device)
      return nullptr;
    if (RenderLayerTarget* windows = GetWindowTargets(frame).pool) return windows;
    if (g_state.poolIndex != frame.publishedIndex) {
      if (g_state.poolWidth != frame.width || g_state.poolHeight != frame.height) {
        RenderLayer_DestroyTarget(frame.device, g_state.pool);
        g_state.pool = RenderLayer_CreateTarget(frame.device, frame.width, frame.height, format::r16g16b16a16_float, false);
        g_state.poolWidth = frame.width;
        g_state.poolHeight = frame.height;
        if (!g_state.pool) g_host->Log("%s: light pool for %ux%u could not be created", kName, frame.width, frame.height);
      }
      if (!g_state.pool) return nullptr;
      constexpr float black[4] = {};
      RenderLayer_ClearTarget(frame, g_state.pool, black, 1.0f);
      g_state.poolIndex = frame.publishedIndex;
    }
    return g_state.pool;
  }

  extern "C" GRAPHICSCORE_API RenderLayerTarget* GraphicsCore_TorchPool(const RenderLayerFrame& frame) {
    const PostFrame& post = g_published[frame.publishedIndex & 1];
    if (!LightPoolWanted() || !post.view.pending || !post.skyActive || g_state.failed || !g_state.program || g_state.owner != frame.device)
      return nullptr;
    if (g_state.torchIndex != frame.publishedIndex) {
      if (g_state.torchWidth != frame.width || g_state.torchHeight != frame.height) {
        RenderLayer_DestroyTarget(frame.device, g_state.torch);
        g_state.torch = RenderLayer_CreateTarget(frame.device, frame.width, frame.height, format::r16g16b16a16_float, false);
        g_state.torchWidth = frame.width;
        g_state.torchHeight = frame.height;
        if (!g_state.torch) g_host->Log("%s: torch light pool for %ux%u could not be created", kName, frame.width, frame.height);
      }
      if (!g_state.torch) return nullptr;
      constexpr float black[4] = {};
      RenderLayer_ClearTarget(frame, g_state.torch, black, 1.0f);
      g_state.torchIndex = frame.publishedIndex;
    }
    return g_state.torch;
  }

  bool InstallPostEffect() {
    RenderLayer_SetWorldDemand(&World, [](unsigned published, unsigned) { return g_published[published & 1].view.pending; });
    // Whether LitWindows registers (HasWindowLighting) is only known once it has loaded, after this plugin: both
    // sources are prepared; the one not used costs a compile on RenderLayer's worker.
    RenderLayer_PrepareProgram(kSource);
    RenderLayer_PrepareProgram(std::strchr(kSource, '\n'));
    return RenderLayer_AddPublishCallback(&Publish, nullptr) && RenderLayer_AddWorldCallback(&World, nullptr) &&
           RenderLayer_AddReleaseCallback(&Release, nullptr);
  }
}
