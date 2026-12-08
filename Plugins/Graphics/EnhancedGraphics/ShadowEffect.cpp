#include "ShadowEffect.h"

#include "Settings.h"

#include "RoPlugin.h"

#include <algorithm>
#include <cmath>
#include <cstring>

namespace enhanced {
  namespace {
    using namespace reshade::api;

    constexpr unsigned kMapSize = 2048;
    // The depth map holds casters this far before and behind the focus along the light: taller than any map.
    constexpr float kDepthRange = 4000.0f;

    // Three techniques, one per vertex layout: Casters (passes: solid, cut out by a repeating texture, by a clamped
    // one), Receive (full screen) and Sprites. Clip-space positions land on the same pixels on every device
    // (RenderLayerApi.h), so nothing here shifts by half a pixel.
    const char kSource[] = R"(
uniform float4 LightX;   // world -> map clip x
uniform float4 LightY;   // world -> map clip y
uniform float4 LightZ;   // world -> map depth 0..1
uniform float4 Screen;   // 1 / width, 1 / height, width, height
uniform float4 Ray;      // view x per pixel x, offset; view y per pixel y, offset (divided by the view depth)
uniform float4 Decode;   // depth decode offset, scale; opacity; penumbra (map uv per unit of map depth)
uniform float4 MapU;     // view -> map u
uniform float4 MapV;     // view -> map v
uniform float4 MapZ;     // view -> map depth
uniform float4 Map;      // one map texel (uv), depth bias, blocker search radius (uv), largest depth slope per uv
uniform float4 Shade;    // the colour of the shade

texture CasterTexture { Format = RGBA8; };
texture DepthTexture { Format = R32F; };
texture ShadowMapTexture { Format = R32F; };
texture SpriteTexture { Format = RGBA8; };
// The map's models repeat their textures; sprites are clamped.
sampler CasterWrap { Texture = CasterTexture; AddressU = WRAP; AddressV = WRAP; MinFilter = POINT; MagFilter = POINT; MipFilter = POINT; };
sampler CasterClamp { Texture = CasterTexture; AddressU = CLAMP; AddressV = CLAMP; MinFilter = POINT; MagFilter = POINT; MipFilter = POINT; };
sampler Depth { Texture = DepthTexture; AddressU = CLAMP; AddressV = CLAMP; MinFilter = POINT; MagFilter = POINT; MipFilter = POINT; };
sampler ShadowMap { Texture = ShadowMapTexture; AddressU = CLAMP; AddressV = CLAMP; MinFilter = POINT; MagFilter = POINT; MipFilter = POINT; };
sampler Sprite { Texture = SpriteTexture; AddressU = CLAMP; AddressV = CLAMP; MinFilter = LINEAR; MagFilter = LINEAR; MipFilter = POINT; };

// Casters, seen from the sun into the depth map.
struct CasterOut { float4 position : SV_Position; float3 data : TEXCOORD0; };
CasterOut VSCaster(float3 position : TEXCOORD0, float2 uv : TEXCOORD1) {
  float4 world = float4(position, 1.0);
  float3 light = float3(dot(LightX, world), dot(LightY, world), dot(LightZ, world));
  CasterOut o;
  // A caster nearer the sun than the map's range still casts: it is kept on the near plane.
  o.position = float4(light.x, light.y, max(light.z, 0.0), 1.0);
  o.data = float3(uv, light.z);
  return o;
}
float4 PSCasterSolid(float4 pixel : SV_Position, float3 data : TEXCOORD0) : SV_Target { return float4(data.z, 0.0, 0.0, 1.0); }
float4 PSCasterWrap(float4 pixel : SV_Position, float3 data : TEXCOORD0) : SV_Target {
  if (tex2D(CasterWrap, data.xy).a < 0.5) discard;
  return float4(data.z, 0.0, 0.0, 1.0);
}
float4 PSCasterClamp(float4 pixel : SV_Position, float3 data : TEXCOORD0) : SV_Target {
  if (tex2D(CasterClamp, data.xy).a < 0.5) discard;
  return float4(data.z, 0.0, 0.0, 1.0);
}

float MapDepth(float2 uv) { return tex2Dlod(ShadowMap, float4(uv, 0.0, 0.0)).r; }
// A disc of evenly spread samples (Vogel). The same for every pixel: a per-pixel turn would show as grain, which
// nothing here averages away over time.
float2 Disc(float index, float count) {
  float angle = index * 2.39996323;
  return sqrt((index + 0.5) / count) * float2(cos(angle), sin(angle));
}
// How lit `uv` is, 0..1: the four texels around it are compared, each with the receiver's plane at its own centre,
// and the results are blended by where uv lies between them, so the answer changes smoothly across a texel.
float Lit(float2 uv, float2 centre, float reference, float2 slope) {
  float2 t = uv / Map.x - 0.5;
  float2 f = frac(t);
  float2 base = (floor(t) + 0.5) * Map.x;
  float4 lit;
  float2 o = base - centre;
  lit.x = MapDepth(base) >= reference + dot(slope, o) ? 1.0 : 0.0;
  lit.y = MapDepth(base + float2(Map.x, 0.0)) >= reference + dot(slope, o + float2(Map.x, 0.0)) ? 1.0 : 0.0;
  lit.z = MapDepth(base + float2(0.0, Map.x)) >= reference + dot(slope, o + float2(0.0, Map.x)) ? 1.0 : 0.0;
  lit.w = MapDepth(base + Map.xx) >= reference + dot(slope, o + Map.xx) ? 1.0 : 0.0;
  return lerp(lerp(lit.x, lit.y, f.x), lerp(lit.z, lit.w, f.x), f.y);
}

// The world's pixels the sun does not reach, darkened: a full-screen pass multiplying the picture.
struct ScreenOut { float4 position : SV_Position; float2 uv : TEXCOORD0; };
ScreenOut VSScreen(float2 position : TEXCOORD0) {
  ScreenOut o;
  o.position = float4(position, 0.0, 1.0);
  o.uv = float2(position.x * 0.5 + 0.5, 0.5 - position.y * 0.5);
  return o;
}
float4 PSReceive(float4 pixelPosition : SV_Position, float2 uv : TEXCOORD0) : SV_Target {
  // The pixel back in view space, then in the light's.
  float z = tex2Dlod(Depth, float4(uv, 0.0, 0.0)).r;
  float2 pixel = uv * Screen.zw - 0.5;
  float depth = Decode.x / max(1.0 - z / Decode.y, 0.000001);
  float4 view = float4((pixel.x * Ray.x + Ray.y) * depth, (pixel.y * Ray.z + Ray.w) * depth, depth, 1.0);
  float3 light = float3(dot(MapU, view), dot(MapV, view), dot(MapZ, view));

  // How the receiver's depth changes across the map, from its neighbours on screen: each sample is compared with
  // the receiver's own plane, so a slope does not shadow itself (receiver-plane depth bias).
  float3 dx = ddx(light), dy = ddy(light);
  float det = dx.x * dy.y - dx.y * dy.x;
  float2 slope = abs(det) > 1e-12 ? float2(dy.y * dx.z - dx.y * dy.z, dx.x * dy.z - dy.x * dx.z) / det : float2(0.0, 0.0);
  slope = clamp(slope, -Map.w, Map.w);
  float reference = light.z - Map.y;

  // Blocker search: the average depth of what stands between the pixel and the sun.
  float blockers = 0.0, blockerDepth = 0.0;
  for (int i = 0; i < 12; ++i) {
    float2 offset = Disc(i, 12.0) * Map.z;
    float d = MapDepth(light.xy + offset);
    if (d < reference + dot(slope, offset)) {
      blockerDepth += d;
      blockers += 1.0;
    }
  }
  // The penumbra widens with the distance from the caster: sharp at the feet, soft at the far end.
  float radius = clamp((light.z - blockerDepth / max(blockers, 1.0)) * Decode.w, Map.x, Map.z);
  // A blocker only just inside the search is far from the pixel: the filter grows with how many were found, so the
  // shadow's outer edge fades in instead of starting where the search first meets it.
  radius = lerp(Map.x, radius, saturate(blockers / 4.0));
  float lit = 0.0;
  for (int j = 0; j < 24; ++j) lit += Lit(light.xy + Disc(j, 24.0) * radius, light.xy, reference, slope);
  float shadow = 1.0 - lit / 24.0;

  // Nothing beyond the map's edge, on the sky, or outside the map's depth.
  float2 edge = min(light.xy, 1.0 - light.xy);
  shadow *= saturate(min(edge.x, edge.y) * 24.0) * step(z, 0.99999) * step(light.z, 1.0);
  return float4(lerp(float3(1.0, 1.0, 1.0), Shade.rgb, shadow * Decode.z), 1.0);
}

// The sprites, darkened one by one where the map and its models shade them.
struct SpriteOut { float4 position : SV_Position; float2 uv : TEXCOORD0; float3 light : TEXCOORD1; };
// A vertex the game already placed on screen, drawn again where it was, a hair nearer: the depth the device computes
// here is not bit for bit the one it wrote for the game's own vertex, and an equal-depth test would pass on some rows
// and fail on others, differently each frame. The margin is far below the step between two sprite layers.
SpriteOut VSSprite(float4 screen : TEXCOORD0, float2 uv : TEXCOORD1, float3 world : TEXCOORD2) {
  float4 place = float4(world, 1.0);
  float w = 1.0 / screen.w;
  float2 clipXY = float2((screen.x + 0.5) * Screen.x * 2.0 - 1.0, 1.0 - (screen.y + 0.5) * Screen.y * 2.0);
  SpriteOut o;
  o.position = float4(clipXY * w, max(screen.z - 0.00003, 0.0) * w, w);
  o.uv = uv;
  o.light = float3(dot(LightX, place) * 0.5 + 0.5, 0.5 - dot(LightY, place) * 0.5, dot(LightZ, place));
  return o;
}
float4 PSSprite(float4 pixel : SV_Position, float2 uv : TEXCOORD0, float3 light : TEXCOORD1) : SV_Target {
  if (tex2D(Sprite, uv).a < 0.5) discard;
  float reference = light.z - 3.0 * Map.y;
  float lit = 0.0;
  for (int i = 0; i < 8; ++i) lit += Lit(light.xy + Disc(i, 8.0) * 2.5 * Map.x, light.xy, reference, float2(0.0, 0.0));
  float shadow = 1.0 - lit / 8.0;
  float2 edge = min(light.xy, 1.0 - light.xy);
  shadow *= saturate(min(edge.x, edge.y) * 24.0) * step(light.z, 1.0);
  return float4(lerp(float3(1.0, 1.0, 1.0), Shade.rgb, shadow * Decode.z), 1.0);
}

// Passes 0-2: casters (solid; cut out by a repeating texture; by a clamped one).
technique Casters {
  pass { VertexShader = VSCaster; PixelShader = PSCasterSolid; PrimitiveTopology = TRIANGLELIST; }
  pass { VertexShader = VSCaster; PixelShader = PSCasterWrap; PrimitiveTopology = TRIANGLELIST; }
  pass { VertexShader = VSCaster; PixelShader = PSCasterClamp; PrimitiveTopology = TRIANGLELIST; }
}
// The target multiplied by the shade.
technique Receive {
  pass {
    VertexShader = VSScreen;
    PixelShader = PSReceive;
    PrimitiveTopology = TRIANGLESTRIP;
    BlendEnable = true;
    SrcBlend = ZERO;
    DestBlend = SRCCOLOR;
    RenderTargetWriteMask = 7;
  }
}
// Multiplied where the sprite is the nearest thing drawn, and once per pixel: the stencil counts.
technique Sprites {
  pass {
    VertexShader = VSSprite;
    PixelShader = PSSprite;
    PrimitiveTopology = TRIANGLELIST;
    BlendEnable = true;
    SrcBlend = ZERO;
    DestBlend = SRCCOLOR;
    RenderTargetWriteMask = 7;
    StencilEnable = true;
    StencilFunc = EQUAL;
    StencilRef = 0;
    StencilPass = INCRSAT;
    StencilFail = KEEP;
    StencilZFail = KEEP;
  }
}
)";

    const input_element kCasterInputs[] = {
      {0, "TEXCOORD", 0, format::r32g32b32_float, 0, offsetof(ShadowVertex, x)},
      {1, "TEXCOORD", 1, format::r32g32_float, 0, offsetof(ShadowVertex, u)},
    };
    const input_element kScreenInputs[] = {
      {0, "TEXCOORD", 0, format::r32g32_float, 0, 0},
    };
    const input_element kSpriteInputs[] = {
      {0, "TEXCOORD", 0, format::r32g32b32a32_float, 0, offsetof(ShadowReceiverVertex, x)},
      {1, "TEXCOORD", 1, format::r32g32_float, 0, offsetof(ShadowReceiverVertex, u)},
      {2, "TEXCOORD", 2, format::r32g32b32_float, 0, offsetof(ShadowReceiverVertex, worldX)},
    };

    enum Row { kLightX, kLightY, kLightZ, kScreen, kRay, kDecode, kMapU, kMapV, kMapZ, kMap, kShade, kRows };
    const char* const kRowNames[kRows] = {"LightX", "LightY", "LightZ", "Screen", "Ray", "Decode", "MapU", "MapV", "MapZ", "Map", "Shade"};
    enum Tex { kCaster, kDepth, kShadowMap, kSprite, kTextures };
    const char* const kTextureNames[kTextures] = {"CasterTexture", "DepthTexture", "ShadowMapTexture", "SpriteTexture"};
    enum CasterPass { kSolid, kCutoutWrap, kCutoutClamp };

    struct Program {
      RenderLayerProgram* program = nullptr;
      int rows[kRows] = {};
      int textures[kTextures] = {};
      std::vector<unsigned char> uniforms;
    };

    struct State {
      device* owner = nullptr;
      bool failed = false;
      Program casters, receive, sprites;
      RenderLayerTarget* map = nullptr;         // R32F with its own depth buffer
      RenderLayerTarget* staticMap = nullptr;   // the map with the terrain and the models only
      bool staticReady = false;                 // staticMap is this frame's
      RenderLayerBuffer* fixed = nullptr;
      unsigned fixedRevision = 0;
      unsigned fixedCount = 0;
      bool fixedUploaded = false;
    } g_state;

    void Fail(device* device, const char* why) {
      g_host->Log("%s: shadows unavailable (%s); the game's are kept", kName, why);
      ReleaseShadowEffect(g_state.owner);
      g_state.owner = device;
      g_state.failed = true;
    }

    bool Create(const RenderLayerFrame& frame, Program& out, const char* technique, const input_element* inputs, unsigned count) {
      std::string errors;
      out.program = RenderLayer_CreateProgram(frame.device, frame.format, kSource, inputs, count, errors, technique);
      if (!out.program) {
        g_host->Log("%s: shadow shader %s: %s", kName, technique, errors.c_str());
        return false;
      }
      for (int i = 0; i < kRows; ++i) out.rows[i] = RenderLayer_Uniform(out.program, kRowNames[i]);
      for (int i = 0; i < kTextures; ++i) out.textures[i] = RenderLayer_Texture(out.program, kTextureNames[i]);
      out.uniforms.assign(RenderLayer_UniformSize(out.program), 0);
      return true;
    }

    bool Prepare(const RenderLayerFrame& frame) {
      if (g_state.owner != frame.device) {
        ReleaseShadowEffect(g_state.owner);
        g_state.owner = frame.device;
      }
      if (g_state.failed) return false;
      if (g_state.map) return true;
      if (!Create(frame, g_state.casters, "Casters", kCasterInputs, 2) || !Create(frame, g_state.receive, "Receive", kScreenInputs, 1) ||
          !Create(frame, g_state.sprites, "Sprites", kSpriteInputs, 3)) {
        Fail(frame.device, "their shaders could not be built");
        return false;
      }
      g_state.map = RenderLayer_CreateTarget(frame.device, kMapSize, kMapSize, format::r32_float, true);
      g_state.staticMap = RenderLayer_CreateTarget(frame.device, kMapSize, kMapSize, format::r32_float, false);
      g_state.fixed = RenderLayer_CreateBuffer(frame.device);
      if (!g_state.map || !g_state.staticMap || !g_state.fixed) {
        Fail(frame.device, "the depth map could not be created");
        return false;
      }
      g_host->Log("%s: shadows ready (%ux%u depth map)", kName, kMapSize, kMapSize);
      return true;
    }

    void Set(Program& p, Row row, const float* values) {
      if (p.rows[row] >= 0) std::memcpy(p.uniforms.data() + p.rows[row], values, 4 * sizeof(float));
    }

    float Dot(const float* a, const float* b) {
      return a[0] * b[0] + a[1] * b[1] + a[2] * b[2];
    }

    void Cross(const float* a, const float* b, float* out) {
      out[0] = a[1] * b[2] - a[2] * b[1];
      out[1] = a[2] * b[0] - a[0] * b[2];
      out[2] = a[0] * b[1] - a[1] * b[0];
    }

    // Every row any of the three programs reads.
    struct Rows {
      float r[kRows][4];
    };

    // world -> light as n . p + k, rewritten for a view-space point (view = B p + t).
    void ToView(const float* n, float k, const double inverse[3][3], const float* t, float* row) {
      for (int j = 0; j < 3; ++j) row[j] = static_cast<float>(n[0] * inverse[0][j] + n[1] * inverse[1][j] + n[2] * inverse[2][j]);
      row[3] = k - Dot(row, t);
    }

    bool Build(const ShadowView& view, unsigned width, unsigned height, Rows& rows) {
      // The light's axes: forward along its rays, right and up across them.
      const float forward[3] = {-view.towardsLight[0], -view.towardsLight[1], -view.towardsLight[2]};
      const float helper[3] = {std::fabs(forward[1]) < 0.99f ? 0.0f : 1.0f, std::fabs(forward[1]) < 0.99f ? 1.0f : 0.0f, 0.0f};
      float right[3], up[3];
      Cross(helper, forward, right);
      const float length = std::sqrt(Dot(right, right));
      if (!(length > 1e-6f) || !(view.radius > 0.0f)) return false;
      for (float& value : right) value /= length;
      Cross(forward, right, up);

      // The map moves with the focus in whole texels, so a caster always lands on the same texels: no shimmer.
      const float texel = 2.0f * view.radius / kMapSize;
      const float centreRight = std::round(Dot(view.focus, right) / texel) * texel;
      const float centreUp = std::round(Dot(view.focus, up) / texel) * texel;
      const float centreForward = Dot(view.focus, forward);
      const float inverseRadius = 1.0f / view.radius, inverseDepth = 0.5f / kDepthRange;

      rows = {};
      float (*r)[4] = rows.r;
      for (int i = 0; i < 3; ++i) {
        r[kLightX][i] = right[i] * inverseRadius;
        r[kLightY][i] = up[i] * inverseRadius;
        r[kLightZ][i] = forward[i] * inverseDepth;
      }
      r[kLightX][3] = -centreRight * inverseRadius;
      r[kLightY][3] = -centreUp * inverseRadius;
      r[kLightZ][3] = (kDepthRange - centreForward) * inverseDepth;

      // view = B p + t; the receiver pass starts from view space, so each light row goes through B's inverse.
      const float* m = view.view;
      const double b[3][3] = {{m[0], m[3], m[6]}, {m[1], m[4], m[7]}, {m[2], m[5], m[8]}};
      const float t[3] = {m[9], m[10], m[11]};
      double inverse[3][3];
      const double det = b[0][0] * (b[1][1] * b[2][2] - b[1][2] * b[2][1]) - b[0][1] * (b[1][0] * b[2][2] - b[1][2] * b[2][0]) +
                         b[0][2] * (b[1][0] * b[2][1] - b[1][1] * b[2][0]);
      if (std::fabs(det) < 1e-12) return false;
      for (int i = 0; i < 3; ++i) {
        for (int j = 0; j < 3; ++j) {
          const int r0 = (j + 1) % 3, r1 = (j + 2) % 3, c0 = (i + 1) % 3, c1 = (i + 2) % 3;
          inverse[i][j] = (b[r0][c0] * b[r1][c1] - b[r0][c1] * b[r1][c0]) / det;
        }
      }
      float mapU[3], mapV[3];
      for (int i = 0; i < 3; ++i) {
        mapU[i] = 0.5f * r[kLightX][i];
        mapV[i] = -0.5f * r[kLightY][i];
      }
      const float scale = view.numerator * view.scaleX, scaleY = view.numerator * view.scaleY;
      if (std::fabs(scale) < 1e-6f || std::fabs(scaleY) < 1e-6f) return false;
      r[kScreen][0] = 1.0f / width, r[kScreen][1] = 1.0f / height, r[kScreen][2] = static_cast<float>(width), r[kScreen][3] = static_cast<float>(height);
      r[kRay][0] = 1.0f / scale, r[kRay][1] = -view.centerX / scale, r[kRay][2] = 1.0f / scaleY, r[kRay][3] = -view.centerY / scaleY;
      r[kDecode][0] = view.offset;
      r[kDecode][1] = 1.0067114f * view.numerator;
      r[kDecode][2] = std::clamp(view.opacity, 0.0f, 1.0f);
      // A caster `d` units of depth before the receiver spreads its edge over d * tan(sun's half-angle); the sun is
      // drawn larger than life (about 2 degrees at softness 1), as games do, so the gradient is visible.
      r[kDecode][3] = 2.0f * kDepthRange * 0.035f * std::max(view.softness, 0.0f) / (2.0f * view.radius);
      ToView(mapU, 0.5f * r[kLightX][3] + 0.5f, inverse, t, r[kMapU]);
      ToView(mapV, -0.5f * r[kLightY][3] + 0.5f, inverse, t, r[kMapV]);
      ToView(r[kLightZ], r[kLightZ][3], inverse, t, r[kMapZ]);
      const float texelUv = 1.0f / kMapSize;
      const float bias = (1.0f + 1.5f * texel) * inverseDepth;
      r[kMap][0] = texelUv;
      r[kMap][1] = bias;
      // The widest penumbra: 5 world units, and no more texels than the filter's samples cover without gaps.
      r[kMap][2] = std::min(5.0f / (2.0f * view.radius), 7.0f * texelUv);
      r[kMap][3] = 6.0f * bias / texelUv;  // a slope steeper than this is an edge between two surfaces, not a plane
      r[kShade][0] = 0.26f, r[kShade][1] = 0.30f, r[kShade][2] = 0.42f;  // the sky's light is left in the shade: cool, not black
      return true;
    }

    void Fill(Program& p, const Rows& rows) {
      for (int i = 0; i < kRows; ++i) Set(p, static_cast<Row>(i), rows.r[i]);
    }

    // Draws the batches into the bound map: from the kept buffer (fixed) or uploaded now (moving).
    void DrawBatches(const RenderLayerFrame& frame, const std::vector<ShadowBatch>& batches, const ShadowVertex* vertices, unsigned available,
                     CasterPass cutout) {
      Program& p = g_state.casters;
      resource_view textures[kTextures] = {};
      int bound = -1;
      const void* boundTexture = nullptr;
      for (const ShadowBatch& batch : batches) {
        if (batch.count < 3 || batch.first + batch.count > available) continue;
        const int pass = batch.texture ? cutout : kSolid;
        if (pass != bound) {
          if (p.textures[kCaster] >= 0) textures[p.textures[kCaster]] = RenderLayer_GameTexture(frame, batch.texture);
          RenderLayer_BindPassTo(p.program, frame, pass, g_state.map, p.uniforms.data(), textures);
          bound = pass;
          boundTexture = batch.texture;
        } else if (batch.texture != boundTexture) {
          if (p.textures[kCaster] >= 0) textures[p.textures[kCaster]] = RenderLayer_GameTexture(frame, batch.texture);
          RenderLayer_BindTextures(p.program, frame, pass, textures);
          boundTexture = batch.texture;
        }
        if (vertices) {
          RenderLayer_Draw(frame, vertices + batch.first, batch.count, sizeof(ShadowVertex));
        } else {
          RenderLayer_DrawBuffer(frame, g_state.fixed, sizeof(ShadowVertex), batch.first, batch.count);
        }
      }
    }
  }

  bool DrawShadows(const RenderLayerFrame& frame, const ShadowView& view, const ShadowCasters& casters) {
    g_state.staticReady = false;
    Rows rows;
    if (!Prepare(frame)) return false;
    if (!Build(view, frame.width, frame.height, rows)) return true;
    // Before anything is bound: a renderer may need the depth buffer out of its role to read it.
    const resource_view depth = RenderLayer_ReadDepth(frame);
    if (depth == 0) return false;
    if (g_state.fixedRevision != casters.fixedRevision || !g_state.fixedUploaded) {
      const size_t bytes = casters.fixed.size() * sizeof(ShadowVertex);
      g_state.fixedUploaded = RenderLayer_UploadBuffer(frame, g_state.fixed, casters.fixed.data(), bytes);
      g_state.fixedRevision = casters.fixedRevision;
      g_state.fixedCount = g_state.fixedUploaded ? static_cast<unsigned>(casters.fixed.size()) : 0;
    }
    Fill(g_state.casters, rows);
    Fill(g_state.receive, rows);
    Fill(g_state.sprites, rows);

    // 1. The casters, seen from the sun.
    const float cleared[4] = {1.0f, 1.0f, 1.0f, 1.0f};
    RenderLayer_ClearTarget(frame, g_state.map, cleared, 1.0f);
    DrawBatches(frame, casters.fixedBatches, nullptr, g_state.fixedCount, kCutoutWrap);
    // The sprites are compared with the map as it is now, without themselves.
    if (!casters.receivers.empty()) {
      RenderLayer_CopyTargetTo(frame, g_state.map, g_state.staticMap);
      g_state.staticReady = true;
    }
    DrawBatches(frame, casters.movingBatches, casters.moving.data(), static_cast<unsigned>(casters.moving.size()), kCutoutClamp);

    // 2. The world's pixels the sun does not reach are darkened: the target is multiplied by the pass's colour.
    Program& p = g_state.receive;
    resource_view textures[kTextures] = {};
    if (p.textures[kDepth] >= 0) textures[p.textures[kDepth]] = depth;
    if (p.textures[kShadowMap] >= 0) textures[p.textures[kShadowMap]] = RenderLayer_TargetTexture(frame, g_state.map);
    RenderLayer_BindPass(p.program, frame, 0, p.uniforms.data(), textures);
    static constexpr float quad[8] = {-1, 1, 1, 1, -1, -1, 1, -1};
    RenderLayer_Draw(frame, quad, 4, 2 * sizeof(float));
    return true;
  }

  void DrawSpriteShadows(const RenderLayerFrame& frame, const ShadowView& view, const ShadowCasters& casters) {
    Rows rows;
    if (!g_state.staticReady || g_state.owner != frame.device || g_state.failed || !Build(view, frame.width, frame.height, rows)) return;
    g_state.staticReady = false;
    Program& p = g_state.sprites;
    Fill(p, rows);
    resource_view textures[kTextures] = {};
    if (p.textures[kShadowMap] >= 0) textures[p.textures[kShadowMap]] = RenderLayer_TargetTexture(frame, g_state.staticMap);
    // Multiplied onto the target where the sprite is the nearest thing drawn, and once per pixel: the stencil counts.
    if (!RenderLayer_BindPassDepth(p.program, frame, 0, p.uniforms.data(), textures)) return;
    const void* boundTexture = nullptr;
    const unsigned available = static_cast<unsigned>(casters.receivers.size());
    for (const ShadowBatch& batch : casters.receiverBatches) {
      if (!batch.texture || batch.count < 3 || batch.first + batch.count > available) continue;
      if (batch.texture != boundTexture) {
        if (p.textures[kSprite] >= 0) textures[p.textures[kSprite]] = RenderLayer_GameTexture(frame, batch.texture);
        RenderLayer_BindTextures(p.program, frame, 0, textures);
        boundTexture = batch.texture;
      }
      RenderLayer_Draw(frame, casters.receivers.data() + batch.first, batch.count, sizeof(ShadowReceiverVertex));
    }
  }

  void ReleaseShadowEffect(device* device) {
    if (!device || device != g_state.owner) return;
    RenderLayer_DestroyBuffer(device, g_state.fixed);
    RenderLayer_DestroyTarget(device, g_state.staticMap);
    RenderLayer_DestroyTarget(device, g_state.map);
    RenderLayer_DestroyProgram(g_state.sprites.program);
    RenderLayer_DestroyProgram(g_state.receive.program);
    RenderLayer_DestroyProgram(g_state.casters.program);
    g_state = {};
  }
}
