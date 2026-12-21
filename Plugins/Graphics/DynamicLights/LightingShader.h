#pragma once

namespace lighting {
  // Actor cards use a negative radius. Sample the finished depth silhouette, not individual
  // body, equipment and hair layers. Local lights use the same test towards their centre.
  constexpr char kShader[] = R"(
uniform float4 Camera[4];
texture DepthTexture { Format = R32F; };
texture ShadowTexture { Format = R32F; };
sampler Shadow { Texture = ShadowTexture; AddressU = CLAMP; AddressV = CLAMP; MinFilter = LINEAR; MagFilter = LINEAR; MipFilter = POINT; };
sampler Depth { Texture = DepthTexture; AddressU = CLAMP; AddressV = CLAMP; MinFilter = POINT; MagFilter = POINT; MipFilter = POINT; };
struct Varying { float4 position : SV_Position; float4 source : TEXCOORD0; float4 tint : TEXCOORD1; };
Varying VS(float2 uv : TEXCOORD0, float4 source : TEXCOORD1, float4 tint : TEXCOORD2) {
  Varying o;
  o.position = float4(uv * float2(2.0, -2.0) + float2(-1.0, 1.0), 0.0, 1.0);
  o.source = source;
  o.tint = tint;
  return o;
}
float ViewZ(float2 uv) {
  float d = tex2Dlod(Depth, float4(uv, 0.0, 0.0)).r;
  return Camera[1].z / max(1.0 - d / Camera[1].w, 0.000001);
}
float4 Light(Varying i) {
  float2 uv = (i.position.xy + RENDERLAYER_PIXEL_OFFSET) * Camera[1].xy;
  float z = ViewZ(uv);
  float2 ray = (uv - Camera[0].zw) / Camera[0].xy;
  float3 delta = i.source.xyz - float3(ray * z, z);
  float amount = 0.0;
  float2 dir = Camera[2].xy;
  float rim = 1.0;
  float sunlit = 1.0;
  if (i.source.w > 0.0) {
    float r2 = dot(delta, delta) / (i.source.w * i.source.w);
    if (r2 >= 1.0) discard;
    float f = (1.0 - r2) * (1.0 - r2) / (1.0 + 4.0 * r2);
    amount = f;
    rim = f * i.tint.w;
    float2 projected = (delta.xy - ray * delta.z) * Camera[0].xy / Camera[1].xy;
    dir = projected * rsqrt(max(0.001, dot(projected, projected)));
  } else {
    // Sprite layers tilt towards the camera above the feet; ground, grass and trees behind the
    // character are at or beyond the feet plane. Only pixels in front of it belong to the sprite.
    if (delta.z < 0.15 || delta.z > -i.source.w) discard;
    // Nothing below the feet line: that is ground in front of the character, not the sprite.
    float2 feet = Camera[0].zw + i.source.xy * Camera[0].xy / i.source.z;
    if (uv.y > feet.y) discard;
    // Sunlight only reaches a character standing in the sun: read the ground shadow under the
    // feet (three taps across the body). No shadow mask means no shadow information: keep it lit.
    if (Camera[3].x > 0.0) {
      float2 dx = float2(0.5 * i.tint.w, 0.0);
      float shade = tex2Dlod(Shadow, float4(feet, 0.0, 0.0)).r + tex2Dlod(Shadow, float4(feet + dx, 0.0, 0.0)).r +
                    tex2Dlod(Shadow, float4(feet - dx, 0.0, 0.0)).r;
      sunlit = smoothstep(0.15, 0.85, 1.0 - shade / 3.0);
    }
  }
  // A soft band a few sprite pixels inside the sun-facing edge. For actors, a tap counts as
  // "outside" only when it lands behind the character's own plane (ground, trees, sky): the
  // sprite's hair, headgear and body layers are all pushed in front of the feet, so their
  // internal steps never light up, at any zoom.
  float2 stepUV = dir * Camera[2].zw;
  float band = 0.0;
  [unroll] for (int k = 1; k <= 6; ++k) {
    float s = ViewZ(uv + stepUV * (float(k) * 0.75));
    float outside = i.source.w > 0.0 ? smoothstep(3.0, 10.0, s - z) : smoothstep(0.0, 2.0, s - i.source.z);
    band += outside * (1.15 - 0.15 * float(k));
  }
  band /= 4.35;
  return float4(saturate(i.tint.rgb * (amount + rim * band) * sunlit), z);
}
float4 PS(Varying i) : SV_Target { return float4(Light(i).rgb, 0.0); }
float4 PSPool(Varying i) : SV_Target {
  float4 light = Light(i);
  return float4(light.rgb, (light.r + light.g + light.b) * light.a / 1024.0);
}
technique Lighting {
  pass { VertexShader = VS; PixelShader = PS; BlendEnable = true; SrcBlend = INVDESTCOLOR; DestBlend = ONE; RenderTargetWriteMask = 7; }
  pass { VertexShader = VS; PixelShader = PSPool; BlendEnable = true; SrcBlend = ONE; DestBlend = ONE; SrcBlendAlpha = ONE; DestBlendAlpha = ONE; }
}
)";
}
