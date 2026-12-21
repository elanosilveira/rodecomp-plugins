#pragma once

namespace impact {
  constexpr char kDistortion[] = R"(
texture SceneTexture;
sampler Scene { Texture = SceneTexture; AddressU = CLAMP; AddressV = CLAMP; MinFilter = LINEAR; MagFilter = LINEAR; MipFilter = POINT; };
struct Varying { float4 position : SV_Position; float4 coords : TEXCOORD0; float4 params : TEXCOORD1; };
Varying VS(float4 coords : TEXCOORD0, float4 params : TEXCOORD1) {
  Varying o;
  o.position = float4(coords.xy * float2(2.0,-2.0) + float2(-1.0,1.0), 0.0, 1.0);
  o.coords = coords;
  o.params = params;
  return o;
}
float4 PS(Varying i) : SV_Target {
  float2 p = i.coords.zw;
  float r = length(p);
  float phase = i.params.z;
  float2 shift;
  float opacity;
  // Positive strength marks a hit. Two opposite slopes magnify the leading edge and
  // compress the trailing edge. Only blend the annulus so nearby waves can overlap.
  if (i.params.w > 0.0) {
    float d = (r - phase) * 7.0;
    opacity = saturate(1.0 - d*d) * (1.0 - phase);
    shift = p * (d * i.params.w / max(0.01, r));
  } else {
    opacity = saturate(1.0 - r*r) * -i.params.w;
    float wave = sin(14.0*p.y + phase + 2.0*sin(p.x*7.0 + phase*0.4));
    shift = float2(wave, 0.45*cos(p.x*12.0 - phase*0.7));
  }
  if (opacity < 0.005) discard;
  return float4(tex2Dlod(Scene, float4(i.coords.xy + i.params.xy*shift, 0.0, 0.0)).rgb, opacity);
}
technique DistortionEffects {
  pass { VertexShader = VS; PixelShader = PS; BlendEnable = true; SrcBlend = SRCALPHA; DestBlend = INVSRCALPHA; RenderTargetWriteMask = 7; }
}
)";

  constexpr char kSparks[] = R"(
struct Varying { float4 position : SV_Position; float2 p : TEXCOORD0; float4 tint : TEXCOORD1; };
Varying VS(float4 coords : TEXCOORD0, float4 tint : TEXCOORD1) {
  Varying o;
  o.position = float4(coords.xy * float2(2.0,-2.0) + float2(-1.0,1.0), 0.0, 1.0);
  o.p = coords.zw;
  o.tint = tint;
  return o;
}
float4 PS(Varying i) : SV_Target {
  float f = saturate(1.0 - abs(i.p.x) - abs(i.p.y));
  return float4((i.tint.rgb + f*f*0.6) * (f * i.tint.w), 0.0);
}
technique Sparks {
  pass { VertexShader = VS; PixelShader = PS; BlendEnable = true; SrcBlend = INVDESTCOLOR; DestBlend = ONE; RenderTargetWriteMask = 7; }
}
)";
}
