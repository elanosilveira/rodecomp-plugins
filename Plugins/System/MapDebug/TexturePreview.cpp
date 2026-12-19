#include "TexturePreview.h"

#include "Render/Textures/Texture.h"
#include "Resource/Bitmap/BitmapResource.h"
#include "Resource/Bitmap/TextureNames.h"
#include "Resource/ResourceMgr.h"

#include <algorithm>
#include <cstring>
#include <memory>

namespace modeldebug {

bool LoadTexturePreview(const CTexture& texture, TexturePreview& preview) {
  preview = {};
  if (!texture.m_name[0] || std::strstr(texture.m_name, ".bik")) return false;

  // Follow TextureCache::Create, without locking and re-uploading the live model texture.
  auto& mgr = ResourceMgr::Instance();
  auto release = [&mgr](CBitmapRes* bitmap) { mgr.Remove(bitmap); };
  std::unique_ptr<CBitmapRes, decltype(release)> bitmap(
      static_cast<CBitmapRes*>(mgr.Load(::Resolve(texture.m_name))), release);
  if (!bitmap) return false;
  const auto& image = bitmap->image;
  if (!image.pixels || image.width <= 0 || image.height <= 0) return false;

  preview.width = image.width;
  preview.height = image.height;
  preview.pixels.reserve(std::size_t(image.width) * image.height);
  // Match the upload's magenta and optional black keys at 4/5 bits per channel.
  const unsigned mask = image.alpha ? 0xF0F0F0u : 0xF8F8F8u;
  const int tile = (std::max)(1, (std::max)(image.width, image.height) / 24);
  const auto* source = image.pixels;
  for (int y = 0; y < image.height; ++y) {
    for (int x = 0; x < image.width; ++x) {
      const unsigned pixel = *source++;
      const unsigned rgb = pixel & mask;
      const bool keyed = rgb == (0xFF00FFu & mask) || (texture.transparent && !rgb);
      const unsigned alpha = keyed ? 0 : pixel >> 24;
      if (alpha == 255) {
        preview.pixels.push_back(pixel);
      } else {
        const unsigned gray = ((x / tile ^ y / tile) & 1) ? 96 : 64;
        const unsigned background = gray * (255 - alpha);
        auto blend = [&](unsigned channel) { return ((channel & 255) * alpha + background + 127) / 255; };
        preview.pixels.push_back(blend(pixel >> 16) << 16 | blend(pixel >> 8) << 8 | blend(pixel));
      }
    }
  }
  return true;
}

void DrawTexturePreview(HDC dc, const RECT& bounds, const TexturePreview& preview) {
  const int width = bounds.right - bounds.left;
  const int height = bounds.bottom - bounds.top;
  if (width <= 0 || height <= 0) return;
  if (preview.pixels.empty()) {
    RECT text = bounds;
    DrawTextW(dc, L"Preview unavailable", -1, &text, DT_CENTER | DT_VCENTER | DT_SINGLELINE);
    return;
  }

  const double scale = (std::min)(double(width) / preview.width, double(height) / preview.height);
  const int w = (std::max)(1, int(preview.width * scale + 0.5));
  const int h = (std::max)(1, int(preview.height * scale + 0.5));
  BITMAPINFO info{};
  info.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
  info.bmiHeader.biWidth = preview.width;
  info.bmiHeader.biHeight = -preview.height;
  info.bmiHeader.biPlanes = 1;
  info.bmiHeader.biBitCount = 32;
  info.bmiHeader.biCompression = BI_RGB;
  const int saved = SaveDC(dc);
  if (saved && scale < 1) {
    SetStretchBltMode(dc, HALFTONE);
    SetBrushOrgEx(dc, 0, 0, nullptr);
  }
  StretchDIBits(dc, bounds.left + (width - w) / 2, bounds.top + (height - h) / 2, w, h,
                0, 0, preview.width, preview.height, preview.pixels.data(), &info, DIB_RGB_COLORS, SRCCOPY);
  if (saved) RestoreDC(dc, saved);
}

}
