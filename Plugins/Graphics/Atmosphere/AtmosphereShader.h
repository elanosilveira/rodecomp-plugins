#pragma once

namespace {
  constexpr char kShader[] = R"(
uniform float4 Air[14];
texture DepthTexture { Format = R32F; };
texture ShadowTexture { Format = R32F; };
texture SunMapTexture { Format = R32F; };
sampler SunMap { Texture = SunMapTexture; AddressU = CLAMP; AddressV = CLAMP; MinFilter = POINT; MagFilter = POINT; MipFilter = POINT; };
sampler Shadow { Texture = ShadowTexture; AddressU = CLAMP; AddressV = CLAMP; MinFilter = LINEAR; MagFilter = LINEAR; MipFilter = POINT; };
sampler Depth { Texture = DepthTexture; AddressU = CLAMP; AddressV = CLAMP; MinFilter = POINT; MagFilter = POINT; MipFilter = POINT; };

float4 VS(float2 uv : TEXCOORD0) : SV_Position {
  return float4(uv * float2(2.0, -2.0) + float2(-1.0, 1.0), 0.0, 1.0);
}
float ViewZ(float2 uv) {
  float d = tex2Dlod(Depth, float4(uv, 0.0, 0.0)).r;
  return Air[1].z / max(1.0 - d / Air[1].w, 0.000001);
}
float Sunlit(float2 uv) { return saturate(1.0 - tex2Dlod(Shadow, float4(uv, 0.0, 0.0)).r); }
// Screen blend adds amber to lit stone and leaves the cool ambient colour in shade.
float4 Sun(float4 pos : SV_Position) : SV_Target {
  float2 uv = (pos.xy + RENDERLAYER_PIXEL_OFFSET) * Air[1].xy;
  float z = ViewZ(uv);
  float3 p = float3((uv - Air[0].zw) / Air[0].xy, 1.0) * z;
  float3 n = normalize(cross(ddy(p), ddx(p)));
  if (dot(n, p) > 0.0) n = -n;
  // Wrap lighting: a grazing sunset sun still gilds flat ground; faces towards it get more.
  float incidence = 0.45 + 0.55 * saturate(dot(n, Air[5].xyz) * 1.4 + 0.2);
  float key = Air[7].w * saturate(Air[6].x * 1.6) * Sunlit(uv) * incidence;
  return float4(float3(0.62, 0.36, 0.10) * key, 0.0);
}
// In-scattering along the camera ray: every sample in the air is tested against the sun's
// depth map, so canopy gaps and building edges cast real beams, including off-screen casters.
// Dithered start hides the banding of 16 steps; it is fixed per pixel so frozen frames match.
float AirLight(float2 pos, float3 viewPos) {
  float len = min(length(viewPos), 1.6 * Air[5].w);
  float3 dir = normalize(viewPos);
  float jitter = frac(52.9829189 * frac(dot(pos, float2(0.06711056, 0.00583715))));
  float lit = 0.0;
  [unroll] for (int j = 0; j < 16; ++j) {
    float4 p = float4(dir * (len * (float(j) + jitter) / 16.0), 1.0);
    float2 uv = float2(dot(Air[10], p), dot(Air[11], p));
    float depth = dot(Air[12], p);
    float inside = all(uv > 0.0) && all(uv < 1.0) ? 1.0 : 0.0;
    lit += inside * step(depth - 4.0 * Air[13].x, tex2Dlod(SunMap, float4(uv, 0.0, 0.0)).r) + (1.0 - inside);
  }
  return lit / 16.0;
}
// Integrate visibility along the projected light ray. A roof closer than the
// sample cuts off the light behind it. Fade tests out at the viewport edge.
float Shafts(float2 uv, float3 viewPos, float reach) {
  float3 origin = viewPos * (1.0 - 0.12 * reach / viewPos.z);
  float3 delta = Air[5].xyz * reach * 0.1;
  float transmission = 1.0;
  float sum = 0.0;
  [unroll] for (int j = 1; j <= 10; ++j) {
    float3 p = origin + delta * float(j);
    float2 q = Air[0].zw + p.xy * Air[0].xy / p.z;
    float2 edge = min(q, 1.0 - q);
    float inside = saturate(min(edge.x, edge.y) * 24.0);
    float blocked = smoothstep(0.01, 0.09, (p.z - ViewZ(q)) / reach);
    transmission *= 1.0 - blocked * inside;
    // Follow projected gaps in the canopy. Nearer blockers stop the ray; shadowed
    // ground along it contributes less scattering without occluding the entire shaft.
    float opening = Air[8].w > 0.0 ? Sunlit(q) : 1.0;
    sum += transmission * inside * (0.12 + 0.88 * opening);
  }
  return sum * 0.1;
}
// Smooth value noise in world space, not a layer stuck to the camera.
float Hash(float2 p) {
  float3 h = frac(p.xyx * float3(0.1031, 0.1030, 0.0973));
  h += dot(h, h.yzx + 33.33);
  return frac((h.x + h.y) * h.z);
}
float Noise(float2 p) {
  float2 i = floor(p);
  float2 f = frac(p);
  f = f * f * (3.0 - 2.0 * f);
  return lerp(lerp(Hash(i), Hash(i + float2(1.0, 0.0)), f.x),
              lerp(Hash(i + float2(0.0, 1.0)), Hash(i + 1.0), f.x), f.y);
}
float4 PS(float4 pos : SV_Position) : SV_Target {
  float2 uv = (pos.xy + RENDERLAYER_PIXEL_OFFSET) * Air[1].xy;
  float z = ViewZ(uv);
  float3 viewPos = float3((uv - Air[0].zw) / Air[0].xy, 1.0) * z;
  float focus = Air[5].w;
  float distanceFade = smoothstep(0.55, 1.65, z / focus);
  float groundY = dot(Air[3].xyz, viewPos) + Air[3].w;
  float low = smoothstep(-34.0, 16.0, groundY);
  // Keep the player's plane crisp, but separate the next ridge even at a steep camera pitch.
  float density = Air[6].y * smoothstep(0.97, 1.29, z / focus);
  density += Air[6].z * low * distanceFade;
  if (Air[6].w > 0.0) {
    // Intersect a shallow bank above the camera target's ground plane.
    // Stop at the visible surface, including when it lies inside the bank.
    float dy = max(groundY - Air[3].w, 0.001);
    float entry = saturate((-18.0 - Air[3].w) / dy);
    float exitT = saturate((6.0 - Air[3].w) / dy);
    float3 mid = viewPos * ((entry + exitT) * 0.5);
    float2 xz = float2(dot(Air[2].xyz, mid) + Air[2].w, dot(Air[4].xyz, mid) + Air[4].w);
    float2 p = xz * float2(0.018, 0.032) - Air[9].xy;
    float banks = Noise(p) * 0.7 + Noise(p.yx * 2.6 + Air[9].zw) * 0.3;
    density += Air[6].w * smoothstep(0.46, 0.78, banks) * saturate((exitT - entry) * z / 32.0);
  }
  float opacity = 1.0 - exp2(-density);
  float3 scatter = Air[7].rgb * opacity;
  if (Air[6].x > 0.0) {
    float3 shaft = lerp(Air[8].rgb, float3(1.0, 0.76, 0.38), Air[7].w);
    if (Air[13].y > 0.0) {
      // Contrast between lit and shadowed air makes the beam; uniform air adds only a faint glow.
      // Forward scattering brightens rays that look towards the sun.
      float air = AirLight(pos.xy, viewPos);
      float towards = 0.55 + 0.45 * saturate(dot(normalize(viewPos), Air[5].xyz) * 0.5 + 0.5);
      float depthFade = saturate(length(viewPos) / Air[5].w);
      // Contrast against the average air: lit air brightens towards the sun's colour and air the
      // map says is shadowed darkens, so the difference between neighbouring rays reads as beams.
      float k = Air[6].x * (0.45 + 0.35 * Air[7].w) * depthFade;
      float lit = k * air * air * towards;
      float dark = 0.55 * k * (1.0 - air);
      scatter = scatter * (1.0 - lit - dark) + shaft * lit;
      opacity = saturate(max(opacity, lit + dark));
    } else {
      float reach = min(90.0, 0.42 * z);
      float light = Shafts(uv, viewPos, reach);
      // Concentrate the light where gaps in foreground geometry expose the full ray.
      float beam = smoothstep(0.12, 0.80, light);
      float mist = 0.20 + 0.80 * distanceFade;
      scatter += shaft * (Air[6].x * (0.60 + 0.50 * Air[7].w) * mist * beam * beam);
    }
  }
  return float4(scatter, opacity);
}
technique Atmosphere {
  pass { VertexShader = VS; PixelShader = PS; BlendEnable = true; SrcBlend = ONE; DestBlend = INVSRCALPHA; RenderTargetWriteMask = 7; }
  pass { VertexShader = VS; PixelShader = Sun; BlendEnable = true; SrcBlend = INVDESTCOLOR; DestBlend = ONE; RenderTargetWriteMask = 7; }
}
)";
}
