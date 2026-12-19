#pragma once

// FastDraw sprite variant: compiles the native combiner source with texture(texture0, uv) redirected to a
// per-instance texture selected by SpriteFragmentSuffix.

inline constexpr const char* FastDrawConstants = R"glsl(
layout(std140, binding = 0) uniform DrawConstants {
  vec2 targetSize;
  uint color0Op, color0Arg1, color0Arg2;
  uint alpha0Op, alpha0Arg1, alpha0Arg2;
  uint color1Op, color1Arg1, color1Arg2;
  uint alpha1Op, alpha1Arg1, alpha1Arg2;
  uvec2 address, coordinate;
  uint alphaTest, alphaFunction, alphaReference;
  uint fog, fogColor, textureFactor;
};
)glsl";

// Instanced pretransformed quads: four triangle-strip corners and a texture selector per instance.
inline constexpr const char* SpriteVertexShader = R"glsl(
struct Corner { vec4 position; uint diffuse; uint specular; vec2 uv; };
struct Sprite { Corner corners[4]; uvec2 selector; };
layout(std430, binding = 2) readonly buffer Sprites { Sprite sprites[]; };
layout(location = 0) uniform uint spriteBase;

layout(location = 0) out vec4 diffuse;
layout(location = 1) out vec4 specular;
layout(location = 2) out vec2 uv0;
layout(location = 3) out vec2 uv1;
layout(location = 4) flat out uvec2 selector;

void main() {
  uint index = spriteBase + uint(gl_InstanceID);
  Corner corner = sprites[index].corners[gl_VertexID];
  vec4 position = corner.position;
  // Same mapping as NativeVertexShader.
  vec2 xy = (position.xy + 0.5) / targetSize * 2.0 - 1.0;
  float z = position.z * 2.0 - 1.0;
  float w = position.w > 0.0 ? 1.0 / position.w : 1.0;
  gl_Position = vec4(xy * w, z * w, w);
  diffuse = unpackUnorm4x8(corner.diffuse).bgra;
  specular = unpackUnorm4x8(corner.specular).bgra;
  uv0 = corner.uv;
  uv1 = corner.uv;
  selector = sprites[index].selector;
}
)glsl";

inline constexpr const char* SpriteFragmentPrefix = R"glsl(
layout(location = 4) flat in uvec2 selector;
vec4 SpriteSample(vec2 uv);
// Sprites() rejects an enabled second stage, so only texture0 lookups execute.
#define texture(s, uv) SpriteSample(uv)
)glsl";

// Bindless handles need NV_gpu_shader5 for a handle that varies within a draw. Without it, an array bound from
// unit 2 is indexed by a uniform loop counter; textures have one level, so textureLod matches texture() exactly.
inline constexpr const char* SpriteFragmentSuffix = R"glsl(
#undef texture
#ifdef RO_BINDLESS
vec4 SpriteSample(vec2 uv) { return texture(sampler2D(selector), uv); }
#else
layout(binding = 2) uniform sampler2D spriteTextures[RO_SPRITE_UNITS];
vec4 SpriteSample(vec2 uv) {
  for (int i = 0; i < RO_SPRITE_UNITS; ++i)
    if (selector.x == uint(i)) return textureLod(spriteTextures[i], uv, 0.0);
  return vec4(1.0);
}
#endif
)glsl";
