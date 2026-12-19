// RmlUi's font engine with GDI (no FreeType): a face is an HFONT of the family RCSS names (fallback "Malgun Gothic"
// for code points the family lacks, so Hangul always shows), glyphs are rasterised with GetGlyphOutlineW
// (GGO_GRAY8_BITMAP) into one atlas texture shared by every face, uploaded once per frame when glyphs were added.
// Font effects: outline (the glyph drawn at eight offsets under it) and shadow (one offset copy); others are ignored.
// Rml::ReleaseFontResources (a size change in game) empties the faces and the atlas; the version makes RmlUi lay out
// its text again with the new glyphs.
#include "CustomUI.h"

#include "../../../ThirdParty/rmlui/Source/Core/FontEffectOutline.h"
#include "../../../ThirdParty/rmlui/Source/Core/FontEffectShadow.h"

#include <windows.h>

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <map>
#include <unordered_map>
#include <vector>

namespace {
  constexpr int kAtlas = 1024;
  constexpr int kPad = 1;

  struct Glyph {
    int x = 0, y = 0, w = 0, h = 0;  // in the atlas
    int left = 0, top = 0;           // bitmap origin relative to the pen and the baseline (top is above it)
    int advance = 0;
  };

  struct Face {
    HFONT font = nullptr;
    HFONT fallback = nullptr;
    Rml::FontMetrics metrics{};
    std::unordered_map<char32_t, Glyph> glyphs;
  };

  struct Effects {
    Rml::Colourb outlineColour, shadowColour;
    int outline = 0;
    Rml::Vector2i shadow{0, 0};
    bool hasShadow = false;
  };

  std::wstring Wide(const std::string& utf8) {
    std::wstring out(utf8.size(), L'\0');
    out.resize(MultiByteToWideChar(CP_UTF8, 0, utf8.data(), static_cast<int>(utf8.size()), out.data(), static_cast<int>(out.size())));
    return out;
  }

  class Engine final : public Rml::FontEngineInterface {
  public:
    Engine() : m_pixels(static_cast<size_t>(kAtlas) * kAtlas, 0) {}

    Rml::FontFaceHandle GetFontFaceHandle(const Rml::String& family, Rml::Style::FontStyle style, Rml::Style::FontWeight weight, int size) override {
      const std::string key = family + '|' + std::to_string(static_cast<int>(style)) + '|' + std::to_string(static_cast<int>(weight)) + '|' + std::to_string(size);
      auto found = m_faces.find(key);
      if (found != m_faces.end()) {
        return reinterpret_cast<Rml::FontFaceHandle>(found->second.get());
      }
      auto face = std::make_unique<Face>();
      const int gdiWeight = weight == Rml::Style::FontWeight::Auto ? FW_NORMAL : static_cast<int>(weight);
      const BOOL italic = style == Rml::Style::FontStyle::Italic;
      const std::wstring name = Wide(family.empty() ? std::string("Segoe UI") : family);
      face->font = CreateFontW(-size, 0, 0, 0, gdiWeight, italic, FALSE, FALSE, DEFAULT_CHARSET, OUT_TT_PRECIS, CLIP_DEFAULT_PRECIS,
                               ANTIALIASED_QUALITY, DEFAULT_PITCH, name.c_str());
      face->fallback = CreateFontW(-size, 0, 0, 0, gdiWeight, italic, FALSE, FALSE, HANGUL_CHARSET, OUT_TT_PRECIS, CLIP_DEFAULT_PRECIS,
                                   ANTIALIASED_QUALITY, DEFAULT_PITCH, L"Malgun Gothic");
      SelectObject(m_dc, face->font);
      TEXTMETRICW tm{};
      GetTextMetricsW(m_dc, &tm);
      face->metrics.size = size;
      face->metrics.ascent = static_cast<float>(tm.tmAscent);
      face->metrics.descent = static_cast<float>(tm.tmDescent);
      face->metrics.line_spacing = static_cast<float>(tm.tmHeight + tm.tmExternalLeading);
      face->metrics.x_height = static_cast<float>(tm.tmAscent) * 0.52f;
      face->metrics.underline_position = static_cast<float>(tm.tmDescent) * 0.5f;
      face->metrics.underline_thickness = std::max(1.0f, static_cast<float>(size) / 14.0f);
      face->metrics.has_ellipsis = true;
      Face* raw = face.get();
      m_faces.emplace(key, std::move(face));
      return reinterpret_cast<Rml::FontFaceHandle>(raw);
    }

    Rml::FontEffectsHandle PrepareFontEffects(Rml::FontFaceHandle, const Rml::FontEffectList& effects) override {
      Effects prepared;
      bool any = false;
      for (const auto& effect : effects) {
        if (const auto* outline = dynamic_cast<const Rml::FontEffectOutline*>(effect.get())) {
          prepared.outline = std::max(1, outline->width);
          prepared.outlineColour = outline->GetColour();
          any = true;
        } else if (const auto* shadow = dynamic_cast<const Rml::FontEffectShadow*>(effect.get())) {
          prepared.shadow = shadow->offset;
          prepared.shadowColour = shadow->GetColour();
          prepared.hasShadow = any = true;
        }
      }
      if (!any) {
        return 0;
      }
      m_effects.push_back(std::make_unique<Effects>(prepared));
      return reinterpret_cast<Rml::FontEffectsHandle>(m_effects.back().get());
    }

    const Rml::FontMetrics& GetFontMetrics(Rml::FontFaceHandle handle) override { return reinterpret_cast<Face*>(handle)->metrics; }

    int GetStringWidth(Rml::FontFaceHandle handle, Rml::StringView string, const Rml::TextShapingContext& context, Rml::Character) override {
      Face& face = *reinterpret_cast<Face*>(handle);
      int width = 0;
      for (Rml::StringIteratorU8 it(string.begin(), string.begin(), string.end()); it; ++it) {
        width += Find(face, static_cast<char32_t>(*it)).advance + static_cast<int>(context.letter_spacing);
      }
      return width;
    }

    int GenerateString(Rml::RenderManager& manager, Rml::FontFaceHandle handle, Rml::FontEffectsHandle effectsHandle, Rml::StringView string,
                       Rml::Vector2f position, Rml::ColourbPremultiplied colour, float opacity, const Rml::TextShapingContext& context,
                       Rml::TexturedMeshList& meshes) override {
      Face& face = *reinterpret_cast<Face*>(handle);
      const auto* effects = reinterpret_cast<const Effects*>(effectsHandle);
      Rml::Mesh mesh;
      const auto emit = [&](Rml::Vector2f offset, Rml::ColourbPremultiplied c) {
        float pen = 0;
        for (Rml::StringIteratorU8 it(string.begin(), string.begin(), string.end()); it; ++it) {
          const Glyph& g = Find(face, static_cast<char32_t>(*it));
          if (g.w > 0) {
            const float x0 = std::round(position.x + pen + offset.x) + g.left - kPad;
            const float y0 = std::round(position.y + offset.y) - g.top - kPad;
            const int base = static_cast<int>(mesh.vertices.size());
            const float inv = 1.0f / kAtlas;
            for (int q = 0; q < 4; ++q) {
              Rml::Vertex v;
              v.position = {x0 + (q & 1) * (g.w + 2 * kPad), y0 + (q >> 1) * (g.h + 2 * kPad)};
              v.colour = c;
              v.tex_coord = {(g.x - kPad + (q & 1) * (g.w + 2 * kPad)) * inv, (g.y - kPad + (q >> 1) * (g.h + 2 * kPad)) * inv};
              mesh.vertices.push_back(v);
            }
            for (int q : {0, 1, 2, 1, 3, 2}) {
              mesh.indices.push_back(base + q);
            }
          }
          pen += g.advance + context.letter_spacing;
        }
        return static_cast<int>(pen);
      };
      if (effects) {
        if (effects->hasShadow) {
          emit({static_cast<float>(effects->shadow.x), static_cast<float>(effects->shadow.y)}, effects->shadowColour.ToPremultiplied(opacity));
        }
        if (effects->outline > 0) {
          const float o = static_cast<float>(effects->outline);
          const Rml::ColourbPremultiplied oc = effects->outlineColour.ToPremultiplied(opacity);
          for (const Rml::Vector2f d : {Rml::Vector2f{-o, 0}, {o, 0}, {0, -o}, {0, o}, {-o, -o}, {o, -o}, {-o, o}, {o, o}}) {
            emit(d, oc);
          }
        }
      }
      const int width = emit({0, 0}, colour);
      if (!mesh.vertices.empty()) {
        meshes.push_back({std::move(mesh), m_source.GetTexture(manager)});
      }
      return width;
    }

    int GetVersion(Rml::FontFaceHandle) override { return m_version; }

    void ReleaseFontResources() override {
      SelectObject(m_dc, GetStockObject(SYSTEM_FONT));  // a font selected into the DC can't be deleted
      for (const auto& entry : m_faces) {
        DeleteObject(entry.second->font);
        if (entry.second->fallback) DeleteObject(entry.second->fallback);
      }
      m_faces.clear();
      std::fill(m_pixels.begin(), m_pixels.end(), 0u);
      m_shelfX = 0, m_shelfY = 1, m_shelfHeight = 0;
      m_dirty = true;
      ++m_version;
    }

    void Flush() {
      if (!m_dirty) {
        return;
      }
      if (!m_texture) {
        m_texture = cui::CreateDynamicTexture(kAtlas, kAtlas);
      }
      if (m_texture) {
        cui::UpdateDynamicTexture(m_texture, m_pixels.data());
        m_dirty = false;
      }
    }

  private:
    const Glyph& Find(Face& face, char32_t codepoint) {
      auto found = face.glyphs.find(codepoint);
      if (found != face.glyphs.end()) {
        return found->second;
      }
      Glyph glyph = Rasterise(face, codepoint);
      return face.glyphs.emplace(codepoint, glyph).first->second;
    }

    Glyph Rasterise(Face& face, char32_t codepoint) {
      Glyph glyph;
      if (codepoint == '\n' || codepoint == '\r') {
        return glyph;
      }
      wchar_t units[2];
      int count = 1;
      if (codepoint >= 0x10000) {
        units[0] = static_cast<wchar_t>(0xD800 + ((codepoint - 0x10000) >> 10));
        units[1] = static_cast<wchar_t>(0xDC00 + ((codepoint - 0x10000) & 0x3FF));
        count = 2;
      } else {
        units[0] = static_cast<wchar_t>(codepoint);
      }
      SelectObject(m_dc, face.font);
      WORD index = 0;
      if (count == 1 && GetGlyphIndicesW(m_dc, units, 1, &index, GGI_MARK_NONEXISTING_GLYPHS) != GDI_ERROR && index == 0xFFFF && face.fallback) {
        SelectObject(m_dc, face.fallback);
      }
      const MAT2 identity = {{0, 1}, {0, 0}, {0, 0}, {0, 1}};
      GLYPHMETRICS gm{};
      const DWORD size = GetGlyphOutlineW(m_dc, units[0], GGO_GRAY8_BITMAP, &gm, 0, nullptr, &identity);
      glyph.advance = gm.gmCellIncX;
      if (size == GDI_ERROR || size == 0 || codepoint == ' ') {
        if (size == GDI_ERROR) {
          SIZE extent{};
          GetTextExtentPoint32W(m_dc, units, count, &extent);
          glyph.advance = extent.cx;
        }
        return glyph;
      }
      std::vector<BYTE> bits(size);
      GetGlyphOutlineW(m_dc, units[0], GGO_GRAY8_BITMAP, &gm, size, bits.data(), &identity);
      const int w = static_cast<int>(gm.gmBlackBoxX), h = static_cast<int>(gm.gmBlackBoxY);
      const int pitch = (w + 3) & ~3;
      if (!Place(w + 2 * kPad, h + 2 * kPad, glyph.x, glyph.y)) {
        return glyph;
      }
      glyph.x += kPad, glyph.y += kPad;
      glyph.w = w, glyph.h = h;
      glyph.left = gm.gmptGlyphOrigin.x;
      glyph.top = gm.gmptGlyphOrigin.y;
      for (int row = 0; row < h; ++row) {
        for (int column = 0; column < w; ++column) {
          const std::uint32_t a = std::min<std::uint32_t>(255, bits[row * pitch + column] * 255u / 64u);
          m_pixels[static_cast<size_t>(glyph.y + row) * kAtlas + glyph.x + column] = a << 24 | 0xFFFFFF;
        }
      }
      m_dirty = true;
      return glyph;
    }

    // Shelf packing; a full atlas drops new glyphs (they draw as nothing) - 1024² holds thousands at UI sizes.
    bool Place(int w, int h, int& x, int& y) {
      if (m_shelfX + w > kAtlas) {
        m_shelfY += m_shelfHeight;
        m_shelfX = 0;
        m_shelfHeight = 0;
      }
      if (m_shelfY + h > kAtlas || w > kAtlas) {
        return false;
      }
      x = m_shelfX, y = m_shelfY;
      m_shelfX += w;
      m_shelfHeight = std::max(m_shelfHeight, h);
      return true;
    }

    HDC m_dc = CreateCompatibleDC(nullptr);
    std::map<std::string, std::unique_ptr<Face>> m_faces;
    std::vector<std::unique_ptr<Effects>> m_effects;
    std::vector<std::uint32_t> m_pixels;
    int m_shelfX = 0, m_shelfY = 1, m_shelfHeight = 0;  // row 0 left clear
    bool m_dirty = false;
    int m_version = 1;
    Rml::TextureHandle m_texture = 0;
    Rml::CallbackTextureSource m_source{[this](const Rml::CallbackTextureInterface& texture) {
      Flush();
      texture.SetTextureHandle(m_texture, {kAtlas, kAtlas});
      return m_texture != 0;
    }};
  };

  Engine* g_engine;
}

Rml::FontEngineInterface* cui::Fonts() {
  if (!g_engine) {
    g_engine = new Engine;  // lives to the end of the process, as RmlUi's references to it
  }
  return g_engine;
}

void cui::FlushFonts() {
  if (g_engine) {
    g_engine->Flush();
  }
}
