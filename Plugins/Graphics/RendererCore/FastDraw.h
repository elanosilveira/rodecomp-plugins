#pragma once
#include "NativeDevice.h"

struct SpriteQuad {
  struct Vertex { float x, y, z, rhw; std::uint32_t diffuse, specular; float u, v; } vertices[4];
  GpuResource* texture;
};
// A queued sprite read in place: its four strip vertices (the game's RenderVertex, the same 32 bytes as
// SpriteQuad::Vertex) and its texture. The backend copies the vertices straight into GPU upload memory.
struct SpriteSource {
  const SpriteQuad::Vertex* vertices;
  GpuResource* texture;
};
// Backends advertise support only after successful pipeline setup. False means no draws recorded.
struct FastDraw {
  virtual bool Sprites(const SpriteQuad* quads, UINT count, std::uint32_t key, const DrawConstants& constants) = 0;
};
