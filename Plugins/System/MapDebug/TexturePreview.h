#pragma once

#include <cstdint>
#include <vector>
#include <windows.h>

class CTexture;

namespace modeldebug {
  struct TexturePreview {
    int width = 0;
    int height = 0;
    std::vector<std::uint32_t> pixels;
  };

  bool LoadTexturePreview(const CTexture& texture, TexturePreview& preview);
  void DrawTexturePreview(HDC dc, const RECT& bounds, const TexturePreview& preview);
}
