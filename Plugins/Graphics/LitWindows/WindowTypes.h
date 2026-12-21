#pragma once
#include <cmath>
#include <memory>
#include <vector>

namespace litwindows {
  struct WindowMask;

  inline float Random(unsigned model, unsigned ordinal, unsigned channel) {
    unsigned x = model * 0x9e3779b9u + ordinal * 0x85ebca6bu + channel * 0xc2b2ae35u;
    x ^= x >> 16;
    x *= 0x7feb352du;
    x ^= x >> 15;
    x *= 0x846ca68bu;
    x ^= x >> 16;
    return (x >> 8) * (1.0f / 16777216.0f);
  }

  struct Vec {
    float x, y, z;
  };
  inline Vec operator+(Vec a, Vec b) {
    return {a.x + b.x, a.y + b.y, a.z + b.z};
  }
  inline Vec operator-(Vec a, Vec b) {
    return {a.x - b.x, a.y - b.y, a.z - b.z};
  }
  inline Vec operator*(Vec a, float s) {
    return {a.x * s, a.y * s, a.z * s};
  }
  inline float Dot(Vec a, Vec b) {
    return a.x * b.x + a.y * b.y + a.z * b.z;
  }
  inline Vec Cross(Vec a, Vec b) {
    return {a.y * b.z - a.z * b.y, a.z * b.x - a.x * b.z, a.x * b.y - a.y * b.x};
  }
  inline float Length(Vec a) {
    return std::sqrt(Dot(a, a));
  }
  inline Vec Unit(Vec a) {
    const float len = Length(a);
    return len > 1e-6f ? a * (1.0f / len) : Vec{};
  }
  struct Vertex {
    Vec p;
    float u, v;
  };
  struct Piece {
    std::shared_ptr<const WindowMask> mask;
    std::vector<Vertex> vertices;
  };
  struct Window {
    Vec origin, t, b, n;
    float size, width, height, level, warmth, on;
    unsigned swarmSeed;
    unsigned mapRevision = 0;
    int slot = -1;
    bool fresh = true;
    std::shared_ptr<const std::vector<Piece>> pieces;
  };
}
