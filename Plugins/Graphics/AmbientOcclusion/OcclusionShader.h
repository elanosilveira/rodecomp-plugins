#pragma once

namespace {
  constexpr char kShader[] = R"(
uniform float4 Camera[3]; // UV focal length and centre; texel size and depth decode; radius and strength
texture DepthTexture { Format = R32F; };
sampler Depth { Texture = DepthTexture; AddressU = CLAMP; AddressV = CLAMP; MinFilter = POINT; MagFilter = POINT; MipFilter = POINT; };

float4 VS(float2 clip : TEXCOORD0) : SV_Position { return float4(clip, 0.0, 1.0); }
float ReadDepth(float2 uv) { return tex2Dlod(Depth, float4(uv, 0.0, 0.0)).r; }
float ViewZ(float d) { return Camera[1].z / max(1.0 - d * Camera[1].w, 0.000001); }

// Choose the side nearest in depth so silhouettes do not tip the receiver plane.
float3 Tangent(float2 uv, float3 ray, float z, float2 stepUV) {
  float a = ViewZ(ReadDepth(uv - stepUV));
  float b = ViewZ(ReadDepth(uv + stepUV));
  float3 dr = float3(stepUV / Camera[0].xy, 0.0);
  return abs(a - z) < abs(b - z) ? dr * a + ray * (z - a) : dr * b + ray * (b - z);
}

float4 PS(float4 position : SV_Position) : SV_Target {
  float2 px = Camera[1].xy;
  float2 uv = (position.xy + RENDERLAYER_PIXEL_OFFSET) * px;
  float d = ReadDepth(uv);
  if (d >= 1.0) return 1.0;
  float z = ViewZ(d);
  float3 ray = float3((uv - Camera[0].zw) / Camera[0].xy, 1.0);
  float3 dx = Tangent(uv, ray, z, float2(px.x, 0.0));
  float3 dy = Tangent(uv, ray, z, float2(0.0, px.y));
  float3 n = normalize(cross(dy, dx));
  if (dot(n, ray) > 0.0) n = -n;

  // Fixed golden-angle spiral: favour close contacts without temporal or per-pixel noise.
  // Snap rays to sampled texel centres, so an inclined plane never shadows itself.
  float2 reach = Camera[2].x * abs(Camera[0].xy) / (px * z);
  float2 dir = float2(1.0, 0.0);
  float ao = 0.0;
  [loop] for (int i = 0; i < SAMPLE_COUNT; ++i) {
    float r = (float(i) + 0.75) / float(SAMPLE_COUNT);
    float2 delta = round(dir * reach * r) * px;
    dir = dir * -0.73736888 + float2(-dir.y, dir.x) * 0.67549029;
    float2 tap = uv + delta;
    float sampleDepth = ReadDepth(tap);
    float s = ViewZ(sampleDepth);
    float3 v = ray * (s - z) + float3(delta / Camera[0].xy * s, 0.0);
    float dist2 = dot(v, v);
    float cosine = dot(n, v) * rsqrt(max(dist2, 0.00001));
    float falloff = saturate(1.0 - dist2 * Camera[2].y);
    if (sampleDepth < 1.0 && all(tap > 0.0) && all(tap < 1.0))
      ao += saturate(cosine - 0.06) * falloff;
  }
  float light = 1.0 - Camera[2].z * saturate(3.0 * ao / float(SAMPLE_COUNT));
  return float4(light, light, light, 1.0);
}
technique Occlusion {
  pass {
    VertexShader = VS; PixelShader = PS;
    BlendEnable = true; SrcBlend = ZERO; DestBlend = SRCCOLOR; RenderTargetWriteMask = 7;
  }
}
)";
}
