#include "WaterEffect.h"

#include "Settings.h"

#include "RoPlugin.h"

#include <algorithm>
#include <cstring>

namespace enhanced {
  namespace {
    using namespace reshade::api;

    // Vertices arrive in the game's screen pixels (Direct3D 9 pixel centres); RenderLayer's convention puts them on
    // the same pixels on every device (RenderLayerApi.h).
    const char kSource[] = R"(
uniform float4 Target;    // 2 / width, 2 / height, the projection's depth numerator
uniform float4 Screen;    // 1 / width, 1 / height, 1 / tile, seconds
uniform float4 Eye;       // eye, strength
uniform float4 Light;     // towards the light, fog (0 or 1)
uniform float4 Decode;    // depth decode offset, scale; the game's alpha test: lowest and highest alpha passing (0..255)
uniform float4 Sky;
uniform float4 Sun;
uniform float4 FogColor;

texture WaterTexture { Format = RGBA8; };
texture PictureTexture { Format = RGBA8; };
texture DepthTexture { Format = R32F; };
// The texture repeats: the game maps one repeat onto 4 cells and clamps.
sampler Water { Texture = WaterTexture; AddressU = WRAP; AddressV = WRAP; MinFilter = LINEAR; MagFilter = LINEAR; MipFilter = POINT; };
sampler Picture { Texture = PictureTexture; MinFilter = LINEAR; MagFilter = LINEAR; MipFilter = POINT; };
sampler Depth { Texture = DepthTexture; MinFilter = POINT; MagFilter = POINT; MipFilter = POINT; };

struct WaterOut {
  float4 position : SV_Position;
  float4 diffuse : TEXCOORD0;
  float4 specular : TEXCOORD1;
  float2 uv : TEXCOORD2;
  float4 world : TEXCOORD3;
};

// A vertex the game already placed on screen, drawn exactly where it is; its view depth goes along.
WaterOut VSWater(float4 screen : TEXCOORD0, float4 diffuse : TEXCOORD1, float4 specular : TEXCOORD2, float2 uv : TEXCOORD3, float3 world : TEXCOORD4) {
  float w = 1.0 / screen.w;
  float2 clipXY = float2((screen.x + 0.5) * Target.x - 1.0, 1.0 - (screen.y + 0.5) * Target.y);
  WaterOut o;
  o.position = float4(clipXY * w, screen.z * w, w);
  o.diffuse = diffuse;
  o.specular = specular;
  o.uv = uv;
  o.world = float4(world, Target.z * w);
  return o;
}

float3 Surface(float2 uv) { return tex2Dlod(Water, float4(uv, 0.0, 0.0)).rgb; }
float Relief(float2 uv) { return dot(Surface(uv), float3(0.299, 0.587, 0.114)); }
float SceneDepth(float2 uv) { return Decode.x / max(1.0 - tex2Dlod(Depth, float4(uv, 0.0, 0.0)).r / Decode.y, 0.000001); }
// The slope of one travelling wave: direction, length and height in world units, speed in radians per second.
float2 Wave(float2 xz, float2 direction, float waveLength, float height, float speed) {
  float k = 6.2831853 / waveLength;
  return direction * (height * k * cos(dot(direction, xz) * k - Screen.w * speed));
}

float4 PSWater(float4 pixel : SV_Position, float4 diffuse : TEXCOORD0, float4 specular : TEXCOORD1, float2 uv : TEXCOORD2, float4 world : TEXCOORD3) : SV_Target {
  float2 screen = (pixel.xy + RENDERLAYER_PIXEL_OFFSET) * Screen.xy;
  float depth = world.w;
  float behind = SceneDepth(screen);
  // The game's depth test: the pass draws without the depth buffer, to read it.
  if (behind < depth) discard;

  float3 toEye = Eye.xyz - world.xyz;
  float3 view = normalize(toEye);
  float time = Screen.w, strength = Eye.w;

  // The surface's slope: four waves across the water, and the texture's own relief drifting two ways (whole
  // multiples of its coordinates, so it joins across the texture's repeats).
  float2 slope = Wave(world.xz, float2(0.8, 0.6), 45.0, 0.55, 1.1) + Wave(world.xz, float2(-0.5, 0.866), 28.0, 0.35, 1.5) +
                 Wave(world.xz, float2(0.3, -0.954), 15.0, 0.18, 2.2) + Wave(world.xz, float2(-0.914, -0.406), 8.0, 0.09, 3.1);
  float2 a = uv + time * float2(0.013, 0.009), b = uv * 2.0 - time * float2(0.011, 0.016);
  float texel = 1.0 / 96.0;
  float reliefA = Relief(a), reliefB = Relief(b);
  slope += (float2(Relief(a + float2(texel, 0.0)), Relief(a + float2(0.0, texel))) - reliefA +
            float2(Relief(b + float2(texel, 0.0)), Relief(b + float2(0.0, texel))) - reliefB) * 2.2;
  slope *= strength;
  // World y grows downwards: up is -y.
  float3 normal = normalize(float3(-slope.x, -1.0, -slope.y));

  // How much water is under the pixel, straight down: the bottom lies further along the view ray.
  float height = world.y - Eye.y;
  float deep = max((behind / depth - 1.0) * height, 0.0);

  // The bottom, seen where the bent ray lands; not when that lands on something in front of the water.
  float2 bent = screen + slope * 0.035 * saturate(deep * 0.2);
  float bentBehind = SceneDepth(bent);
  if (bentBehind < depth) {
    bent = screen;
    bentBehind = behind;
  }
  float bentDeep = max((bentBehind / depth - 1.0) * height, 0.0);
  float3 bottom = tex2Dlod(Picture, float4(bent, 0.0, 0.0)).rgb;
  // Caustics: the sun focused by the waves onto the bottom, strongest in the shallows.
  float2 floorUv = (world.xz - toEye.xz * (bentBehind / depth - 1.0)) * Screen.z;
  float caustics = Relief(floorUv * 1.5 + time * float2(0.021, 0.013)) * Relief(floorUv * 1.5 - time * float2(0.017, 0.024) + 0.37);
  bottom *= 1.0 + smoothstep(0.22, 0.60, caustics) * 0.9 * saturate(bentDeep * 0.6) * exp(-bentDeep * 0.07) * strength;
  // Water takes red first, then green.
  bottom *= exp(-bentDeep * float3(0.085, 0.040, 0.028));

  // The game's texture is the water's own colour, drifting with the waves; it takes over as the water deepens.
  float3 surface = Surface(uv + slope * 0.06) * diffuse.rgb;
  float3 colour = lerp(bottom, surface, (1.0 - exp(-bentDeep * 0.13)) * (0.55 + 0.45 * diffuse.a));

  // The sky at grazing angles, and the sun's glints.
  float facing = saturate(dot(normal, view));
  float fresnel = 0.02 + 0.98 * pow(1.0 - facing, 5.0);
  colour = lerp(colour, Sky.rgb, saturate(fresnel * 1.6) * strength);
  float glint = pow(saturate(dot(normal, normalize(Light.xyz + view))), 180.0);
  colour += Sun.rgb * glint * 1.4 * strength;

  // Foam lapping at the shore: bands moving in, broken up by the texture's relief.
  float shore = saturate(1.0 - deep / 3.5);
  float lap = 0.5 + 0.5 * sin(deep * 2.4 + time * 1.7 + reliefA * 5.0);
  float foam = smoothstep(0.45, 0.85, shore * (0.55 + 0.6 * lap) + (reliefB - 0.5) * 0.5 * shore);
  colour = lerp(colour, float3(0.94, 0.97, 1.0) * diffuse.rgb, foam * 0.8 * strength);

  if (Light.w > 0.5) colour = lerp(FogColor.rgb, colour, specular.a);
  // A soft edge where the water meets the land.
  float alpha = saturate(deep / 0.7);
  // The game's alpha test, which pipelines do not have.
  float level = floor(alpha * 255.0 + 0.5);
  if (level < Decode.z || level > Decode.w) discard;
  return float4(colour, alpha);
}

technique Water {
  pass {
    VertexShader = VSWater;
    PixelShader = PSWater;
    PrimitiveTopology = TRIANGLESTRIP;
    BlendEnable = true;
    SrcBlend = SRCALPHA;
    DestBlend = INVSRCALPHA;
    SrcBlendAlpha = SRCALPHA;
    DestBlendAlpha = INVSRCALPHA;
  }
}
)";

    const input_element kInputs[] = {
      {0, "TEXCOORD", 0, format::r32g32b32a32_float, 0, offsetof(WaterVertex, x)},
      {1, "TEXCOORD", 1, format::b8g8r8a8_unorm, 0, offsetof(WaterVertex, diffuse)},
      {2, "TEXCOORD", 2, format::b8g8r8a8_unorm, 0, offsetof(WaterVertex, specular)},
      {3, "TEXCOORD", 3, format::r32g32_float, 0, offsetof(WaterVertex, u)},
      {4, "TEXCOORD", 4, format::r32g32b32_float, 0, offsetof(WaterVertex, worldX)},
    };

    enum Row { kTarget, kScreen, kEye, kLight, kDecode, kSky, kSun, kFogColor, kRows };
    const char* const kRowNames[kRows] = {"Target", "Screen", "Eye", "Light", "Decode", "Sky", "Sun", "FogColor"};

    struct State {
      device* owner = nullptr;
      bool failed = false;
      RenderLayerProgram* program = nullptr;
      int rows[kRows] = {};
      int water = -1, picture = -1, depth = -1;
      std::vector<unsigned char> uniforms;
      resource copy = {};
      resource_view copyView = {};
      unsigned width = 0, height = 0;
      format copyFormat = format::unknown;
      // What the last bind used: a quad that finds its pass still bound changes only what differs.
      resource_view boundTexture = {};
      float boundAlpha[2] = {};
    } g_state;

    void ReleaseCopy() {
      if (g_state.copyView != 0) g_state.owner->destroy_resource_view(g_state.copyView);
      if (g_state.copy != 0) g_state.owner->destroy_resource(g_state.copy);
      g_state.copy = {};
      g_state.copyView = {};
      g_state.width = g_state.height = 0;
    }

    bool Fail(device* device, const char* why) {
      g_host->Log("%s: water pass unavailable (%s); the game's water is kept", kName, why);
      ReleaseWaterEffect(g_state.owner);
      g_state.owner = device;
      g_state.failed = true;
      return false;
    }

    bool Prepare(const RenderLayerFrame& frame) {
      if (g_state.owner != frame.device) {
        ReleaseWaterEffect(g_state.owner);
        g_state.owner = frame.device;
      }
      if (g_state.failed) return false;
      if (!g_state.program) {
        std::string errors;
        g_state.program = RenderLayer_CreateProgram(frame.device, frame.format, kSource, kInputs, 5, errors);
        if (!g_state.program) {
          g_host->Log("%s: water shader: %s", kName, errors.c_str());
          return Fail(frame.device, "its shader could not be built");
        }
        for (int i = 0; i < kRows; ++i) g_state.rows[i] = RenderLayer_Uniform(g_state.program, kRowNames[i]);
        g_state.water = RenderLayer_Texture(g_state.program, "WaterTexture");
        g_state.picture = RenderLayer_Texture(g_state.program, "PictureTexture");
        g_state.depth = RenderLayer_Texture(g_state.program, "DepthTexture");
        g_state.uniforms.assign(RenderLayer_UniformSize(g_state.program), 0);
        g_host->Log("%s: water pass ready", kName);
      }
      if (g_state.width != frame.width || g_state.height != frame.height || g_state.copyFormat != frame.format) {
        ReleaseCopy();
        const resource_desc desc(frame.width, frame.height, 1, 1, frame.format, 1, memory_heap::default_,
                                 resource_usage::copy_dest | resource_usage::shader_resource);
        if (!frame.device->create_resource(desc, nullptr, resource_usage::shader_resource, &g_state.copy) ||
            !frame.device->create_resource_view(g_state.copy, resource_usage::shader_resource, resource_view_desc(format_to_default_typed(frame.format)),
                                                &g_state.copyView))
          return Fail(frame.device, "the picture could not be copied");
        g_state.width = frame.width;
        g_state.height = frame.height;
        g_state.copyFormat = frame.format;
      }
      return true;
    }

    void Set(Row row, float x, float y, float z, float w) {
      if (g_state.rows[row] < 0) return;
      const float values[4] = {x, y, z, w};
      std::memcpy(g_state.uniforms.data() + g_state.rows[row], values, sizeof(values));
    }
  }

  bool DrawWaterQuad(const RenderLayerDraw& draw, const WaterFrame& water, const WaterVertex* quad) {
    const RenderLayerFrame& frame = *draw.frame;
    if (!Prepare(frame)) return false;
    // Before the picture is read: a renderer may need it out of the depth buffer's role.
    const resource_view depth = RenderLayer_ReadDepth(frame);
    if (depth == 0) return false;
    if (!draw.continued && !RenderLayer_CopyTarget(frame, g_state.copy)) return Fail(frame.device, "the picture could not be copied");
    // Still bound from the last quad: only what differs changes. The uniforms differ only with the alpha range (the
    // two passes of the game's alpha queue), which takes the full bind below.
    if (draw.bound && draw.alphaMin == g_state.boundAlpha[0] && draw.alphaMax == g_state.boundAlpha[1]) {
      if (draw.texture != g_state.boundTexture) {
        resource_view textures[3] = {};
        if (g_state.water >= 0) textures[g_state.water] = draw.texture;
        if (g_state.picture >= 0) textures[g_state.picture] = g_state.copyView;
        if (g_state.depth >= 0) textures[g_state.depth] = depth;
        RenderLayer_BindTextures(g_state.program, frame, 0, textures);
        g_state.boundTexture = draw.texture;
      }
      return RenderLayer_Draw(frame, quad, 4, sizeof(WaterVertex));
    }
    {
      Set(kTarget, 2.0f / frame.width, 2.0f / frame.height, water.numerator, 0.0f);
      Set(kScreen, 1.0f / frame.width, 1.0f / frame.height, 1.0f / std::max(water.tile, 1.0f), water.seconds);
      Set(kEye, water.eye[0], water.eye[1], water.eye[2], std::clamp(water.strength, 0.0f, 1.0f));
      Set(kLight, water.towardsLight[0], water.towardsLight[1], water.towardsLight[2], water.fog ? 1.0f : 0.0f);
      Set(kDecode, water.depthDecode[0], water.depthDecode[1], draw.alphaMin, draw.alphaMax);
      Set(kSky, water.sky[0], water.sky[1], water.sky[2], 0.0f);
      Set(kSun, water.sun[0], water.sun[1], water.sun[2], 0.0f);
      Set(kFogColor, water.fogColor[0], water.fogColor[1], water.fogColor[2], 0.0f);
      resource_view textures[3] = {};
      if (g_state.water >= 0) textures[g_state.water] = draw.texture;
      if (g_state.picture >= 0) textures[g_state.picture] = g_state.copyView;
      if (g_state.depth >= 0) textures[g_state.depth] = depth;
      RenderLayer_BindPass(g_state.program, frame, 0, g_state.uniforms.data(), textures);
      g_state.boundTexture = draw.texture;
      g_state.boundAlpha[0] = draw.alphaMin;
      g_state.boundAlpha[1] = draw.alphaMax;
    }
    return RenderLayer_Draw(frame, quad, 4, sizeof(WaterVertex));
  }

  bool WaterEffectFailed() {
    return g_state.failed;
  }

  void ReleaseWaterEffect(device* device) {
    if (!device || device != g_state.owner) return;
    ReleaseCopy();
    RenderLayer_DestroyProgram(g_state.program);
    g_state = {};
  }
}
