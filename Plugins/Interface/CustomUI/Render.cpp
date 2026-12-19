// RmlUi's render interface onto the game's own renderer: each RenderGeometry becomes one indexed triangle-list
// RenderCommand submitted like the game's windows (CRenderer::Submit with RSF_ALPHA | RSF_NO_DEPTH, the unsorted
// no-depth alpha queue, drawn in submission order after the world), so the documents are drawn by whichever renderer
// the game uses (DirectX 7, 9, or RendererDX12's DirectX 12) with no shader of ours. Textures are CTextures of the
// game (TextureCache::CreateTexture, A8R8G8B8, filled with CTexture::Upload).
// - Each compiled geometry keeps its vertices converted to the game's format for the last translation and texture
//   it was drawn with, so an unchanged element submits the same buffer frame after frame with no per-vertex work.
//   A buffer that is replaced or released is freed three frames later: RendererDX12 may draw a frame on its render
//   thread while the game builds the next one (it copies commands when the frame is published, later than Submit).
// - Geometry too large for one command, or clipped by a scissor region it crosses, is converted every frame into
//   per-frame arenas, kept three frames for the same reason. Geometry wholly inside the scissor region takes the
//   cached path; wholly outside it is skipped.
// - Colours: RmlUi's are premultiplied, the game's queue blends SRCALPHA / INVSRCALPHA: converted back to straight.
// - Scissor regions clip the triangles on the CPU; transforms are applied to the vertices on the CPU; clip masks and
//   layers (filters) are not supported (RmlUi then draws unclipped / unfiltered).
// - Released textures are deleted three frames later, once no queued command can still use them.
#include "CustomUI.h"
#include "RoPlugin.h"

#include "Render/Primitives/RenderPrimitive.h"
#include "Render/Primitives/RenderQueues.h"
#include "Render/Renderer.h"
#include "Render/Textures/Texture.h"
#include "Render/Textures/TextureCache.h"
#include "Resource/Bitmap/BitmapResource.h"
#include "Resource/Bitmap/EmblemResource.h"
#include "Resource/Bitmap/TextureNames.h"
#include "Resource/ResourceMgr.h"

#include <d3d9types.h>
#include <windows.h>

extern "C" IMAGE_DOS_HEADER __ImageBase;

#include <cmath>
#include <cstdint>
#include <cstring>
#include <deque>
#include <fstream>
#include <memory>
#include <vector>

namespace {
  constexpr int kFrames = 3;            // frames a frame's vertices and released textures are kept
  constexpr int kChunkVertices = 16384; // one arena block
  constexpr int kTextureFormatArgb = 4; // TextureFormat::A8R8G8B8
  constexpr char kGamePrefix[] = "?game/";  // RmlUi passes '?' sources through unresolved
  constexpr char kIconPrefix[] = "?icon/";  // an RCDATA PNG of CustomUI.dll (Icons.rc), by resource name

  // The game-format copy of a geometry for one translation and texture. Never written once built.
  struct Converted {
    std::unique_ptr<RenderVertex[]> vertices;
    std::unique_ptr<std::uint16_t[]> indices;
  };

  struct Geometry {
    std::vector<Rml::Vertex> vertices;
    std::vector<int> indices;
    float left = 0, top = 0, right = 0, bottom = 0;  // bounds before translation
    std::unique_ptr<Converted> converted;
    Rml::Vector2f translation;
    const CTexture* texture = nullptr;  // with its UV scale: a released Texture's address can be reused
    float u = 0, v = 0;
    unsigned builtFrame = 0;
  };

  struct Texture {
    CTexture* texture;
    int width, height;
    float u, v;  // the image's extent in the texture's UV space
  };

  // One frame's storage: blocks never move once allocated, so a command's pointers stay valid.
  struct Arena {
    struct Block {
      std::unique_ptr<RenderVertex[]> vertices{new RenderVertex[kChunkVertices]};
      std::unique_ptr<std::uint16_t[]> indices{new std::uint16_t[kChunkVertices * 3]};
    };
    std::vector<std::unique_ptr<Block>> blocks;
    size_t block = 0;
    int usedVertices = 0, usedIndices = 0;

    void Reset() {
      block = 0;
      usedVertices = usedIndices = 0;
    }
    bool Take(int vertexCount, int indexCount, RenderVertex*& vertices, std::uint16_t*& indices) {
      if (vertexCount > kChunkVertices || indexCount > kChunkVertices * 3) {
        return false;
      }
      if (block < blocks.size() && (usedVertices + vertexCount > kChunkVertices || usedIndices + indexCount > kChunkVertices * 3)) {
        ++block;
        usedVertices = usedIndices = 0;
      }
      if (block == blocks.size()) {
        blocks.push_back(std::make_unique<Block>());
      }
      vertices = blocks[block]->vertices.get() + usedVertices;
      indices = blocks[block]->indices.get() + usedIndices;
      usedVertices += vertexCount;
      usedIndices += indexCount;
      return true;
    }
  };

  struct ClipVertex {
    float x, y, u, v;
    float r, g, b, a;
  };

  ClipVertex Lerp(const ClipVertex& a, const ClipVertex& b, float t) {
    return {a.x + (b.x - a.x) * t, a.y + (b.y - a.y) * t, a.u + (b.u - a.u) * t, a.v + (b.v - a.v) * t,
            a.r + (b.r - a.r) * t, a.g + (b.g - a.g) * t, a.b + (b.b - a.b) * t, a.a + (b.a - a.a) * t};
  }

  // Sutherland-Hodgman against one edge: keep where inside(v) >= 0.
  template <class Distance>
  int ClipEdge(const ClipVertex* in, int count, ClipVertex* out, Distance distance) {
    int written = 0;
    for (int i = 0; i < count; ++i) {
      const ClipVertex& a = in[i];
      const ClipVertex& b = in[(i + 1) % count];
      const float da = distance(a), db = distance(b);
      if (da >= 0) {
        out[written++] = a;
      }
      if ((da >= 0) != (db >= 0)) {
        out[written++] = Lerp(a, b, da / (da - db));
      }
    }
    return written;
  }

  class Renderer final : public Rml::RenderInterface {
  public:
    Rml::CompiledGeometryHandle CompileGeometry(Rml::Span<const Rml::Vertex> vertices, Rml::Span<const int> indices) override {
      auto* geometry = new Geometry;
      geometry->vertices.assign(vertices.begin(), vertices.end());
      geometry->indices.assign(indices.begin(), indices.end());
      if (!geometry->vertices.empty()) {
        geometry->left = geometry->right = geometry->vertices[0].position.x;
        geometry->top = geometry->bottom = geometry->vertices[0].position.y;
        for (const Rml::Vertex& v : geometry->vertices) {
          geometry->left = std::min(geometry->left, v.position.x);
          geometry->right = std::max(geometry->right, v.position.x);
          geometry->top = std::min(geometry->top, v.position.y);
          geometry->bottom = std::max(geometry->bottom, v.position.y);
        }
      }
      return reinterpret_cast<Rml::CompiledGeometryHandle>(geometry);
    }

    void ReleaseGeometry(Rml::CompiledGeometryHandle handle) override {
      auto* geometry = reinterpret_cast<Geometry*>(handle);
      Retire(std::move(geometry->converted));
      delete geometry;
    }

    void RenderGeometry(Rml::CompiledGeometryHandle handle, Rml::Vector2f translation, Rml::TextureHandle textureHandle) override {
      const Geometry& geometry = *reinterpret_cast<const Geometry*>(handle);
      const Texture* texture = textureHandle ? reinterpret_cast<const Texture*>(textureHandle) : White();
      if (!texture || !texture->texture || geometry.indices.empty()) {
        return;
      }
      if (!m_transformOn && m_scissorOn) {
        const float left = geometry.left + translation.x, right = geometry.right + translation.x;
        const float top = geometry.top + translation.y, bottom = geometry.bottom + translation.y;
        if (right <= m_scissor[0] || left >= m_scissor[2] || bottom <= m_scissor[1] || top >= m_scissor[3]) {
          return;  // wholly clipped away
        }
        if (left >= m_scissor[0] && right <= m_scissor[2] && top >= m_scissor[1] && bottom <= m_scissor[3]) {
          SubmitCached(*reinterpret_cast<Geometry*>(handle), translation, *texture);
          return;
        }
      }
      if (!m_scissorOn && !m_transformOn) {
        SubmitCached(*reinterpret_cast<Geometry*>(handle), translation, *texture);
        return;
      }
      SubmitClipped(geometry, translation, *texture);
    }

    Rml::TextureHandle LoadTexture(Rml::Vector2i& dimensions, const Rml::String& source) override {
      std::vector<std::uint32_t> pixels;
      int width = 0, height = 0;
      if (!LoadPixels(source, pixels, width, height)) {
        dimensions = {0, 0};
        return 0;
      }
      dimensions = {width, height};
      return Create(width, height, pixels.data());
    }

    Rml::TextureHandle GenerateTexture(Rml::Span<const Rml::byte> source, Rml::Vector2i dimensions) override {
      std::vector<std::uint32_t> pixels(static_cast<size_t>(dimensions.x) * dimensions.y);
      for (size_t i = 0; i < pixels.size(); ++i) {
        const Rml::byte* p = &source[i * 4];
        const std::uint32_t a = p[3];
        std::uint32_t r = p[0], g = p[1], b = p[2];
        if (a != 0 && a != 255) {
          r = r * 255 / a, g = g * 255 / a, b = b * 255 / a;
        }
        pixels[i] = a << 24 | r << 16 | g << 8 | b;
      }
      return Create(dimensions.x, dimensions.y, pixels.data());
    }

    void ReleaseTexture(Rml::TextureHandle handle) override {
      auto* texture = reinterpret_cast<Texture*>(handle);
      m_released[m_frame % kFrames].push_back(texture->texture);
      delete texture;
    }

    void EnableScissorRegion(bool enable) override { m_scissorOn = enable; }
    void SetScissorRegion(Rml::Rectanglei region) override {
      m_scissor[0] = static_cast<float>(region.Left());
      m_scissor[1] = static_cast<float>(region.Top());
      m_scissor[2] = static_cast<float>(region.Right());
      m_scissor[3] = static_cast<float>(region.Bottom());
    }
    void SetTransform(const Rml::Matrix4f* transform) override {
      m_transformOn = transform != nullptr;
      if (transform) {
        m_transform = *transform;
      }
    }

    void BeginFrame() {
      ++m_frame;
      m_arenas[m_frame % kFrames].Reset();
      auto& released = m_released[m_frame % kFrames];
      for (CTexture* texture : released) {
        delete texture;
      }
      released.clear();
      m_retired[m_frame % kFrames].clear();
    }

    Rml::TextureHandle Create(int width, int height, const std::uint32_t* pixels) {
      CTexture* created = g_texMgr.CreateTexture(width, height, kTextureFormatArgb, false, false);
      if (!created) {
        return 0;
      }
      if (pixels) {
        created->Upload(0, 0, width, height, pixels, 0, 0);
      } else {
        created->SetImageSize(width, height);
      }
      auto* texture = new Texture{created, width, height,
                                  static_cast<float>(width) / static_cast<float>(created->TextureWidth()),
                                  static_cast<float>(height) / static_cast<float>(created->TextureHeight())};
      return reinterpret_cast<Rml::TextureHandle>(texture);
    }

    void Update(Rml::TextureHandle handle, const std::uint32_t* pixels) {
      const auto* texture = reinterpret_cast<const Texture*>(handle);
      texture->texture->Upload(0, 0, texture->width, texture->height, pixels, 0, 0);
    }

  private:
    const Texture* White() {
      if (!m_white) {
        std::uint32_t pixels[16];
        std::fill(std::begin(pixels), std::end(pixels), 0xFFFFFFFFu);
        m_white = reinterpret_cast<Texture*>(Create(4, 4, pixels));
        if (m_white) {
          m_white->u = m_white->v = 0.5f * 4 / m_white->texture->TextureWidth();  // sample the middle texel
        }
      }
      return m_white;
    }

    static std::uint32_t Straight(const Rml::ColourbPremultiplied& c) {
      std::uint32_t r = c.red, g = c.green, b = c.blue;
      const std::uint32_t a = c.alpha;
      if (a != 0 && a != 255) {
        r = std::min(255u, r * 255 / a), g = std::min(255u, g * 255 / a), b = std::min(255u, b * 255 / a);
      }
      return a << 24 | r << 16 | g << 8 | b;
    }

    static void Put(RenderVertex& out, float x, float y, std::uint32_t color, float u, float v) {
      out.x = x - 0.5f;  // pixel centres: the game's screen space is Direct3D 9's
      out.y = y - 0.5f;
      out.z = 0.000001f;
      out.rhw = 0.999999f;
      out.diffuse = color;
      out.specular = 0xFF000000;
      out.u = u;
      out.v = v;
    }

    void Queue(RenderVertex* vertices, int vertexCount, std::uint16_t* indices, int indexCount, const Texture& texture) {
      RenderCommand* command = g_renderer->AcquireCommand();
      command->vertices = vertices;
      command->vertexCount = vertexCount;
      command->indices = indices;
      command->indexCount = static_cast<std::uint32_t>(indexCount);
      command->texture = texture.texture;
      command->primitiveType = D3DPT_TRIANGLELIST;
      g_renderer->Submit(command, RSF_ALPHA | RSF_NO_DEPTH);
    }

    // A converted buffer may still be read by a queued command: free it three frames from now.
    void Retire(std::unique_ptr<Converted> converted) {
      if (converted) m_retired[m_frame % kFrames].push_back(std::move(converted));
    }

    // Unchanged geometry submits its game-format copy as is; a new translation or texture builds a new copy once.
    void SubmitCached(Geometry& geometry, Rml::Vector2f t, const Texture& texture) {
      const int vertexCount = static_cast<int>(geometry.vertices.size());
      const int indexCount = static_cast<int>(geometry.indices.size());
      if (vertexCount > kChunkVertices || indexCount > kChunkVertices * 3) {
        SubmitClipped(geometry, t, texture);  // too big for one command: split into triangles
        return;
      }
      const bool current = geometry.converted && geometry.texture == texture.texture && geometry.u == texture.u &&
                           geometry.v == texture.v && geometry.translation == t;
      if (!current) {
        if (geometry.converted && geometry.builtFrame == m_frame) {
          Submit(geometry, t, texture);  // drawn twice this frame at different places: don't rebuild per draw
          return;
        }
        auto converted = std::make_unique<Converted>();
        converted->vertices.reset(new RenderVertex[vertexCount]);
        converted->indices.reset(new std::uint16_t[indexCount]);
        Convert(geometry, t, texture, converted->vertices.get(), converted->indices.get());
        Retire(std::move(geometry.converted));
        geometry.converted = std::move(converted);
        geometry.texture = texture.texture;
        geometry.u = texture.u;
        geometry.v = texture.v;
        geometry.translation = t;
        geometry.builtFrame = m_frame;
      }
      Queue(geometry.converted->vertices.get(), vertexCount, geometry.converted->indices.get(), indexCount, texture);
    }

    static void Convert(const Geometry& geometry, Rml::Vector2f t, const Texture& texture, RenderVertex* vertices, std::uint16_t* indices) {
      const int vertexCount = static_cast<int>(geometry.vertices.size());
      const int indexCount = static_cast<int>(geometry.indices.size());
      for (int i = 0; i < vertexCount; ++i) {
        const Rml::Vertex& v = geometry.vertices[i];
        Put(vertices[i], v.position.x + t.x, v.position.y + t.y, Straight(v.colour), v.tex_coord.x * texture.u,
            v.tex_coord.y * texture.v);
      }
      for (int i = 0; i < indexCount; ++i) {
        indices[i] = static_cast<std::uint16_t>(geometry.indices[i]);
      }
    }

    void Submit(const Geometry& geometry, Rml::Vector2f t, const Texture& texture) {
      Arena& arena = m_arenas[m_frame % kFrames];
      const int vertexCount = static_cast<int>(geometry.vertices.size());
      const int indexCount = static_cast<int>(geometry.indices.size());
      RenderVertex* vertices;
      std::uint16_t* indices;
      if (!arena.Take(vertexCount, indexCount, vertices, indices)) {
        SubmitClipped(geometry, t, texture);  // too big for one command: split into triangles
        return;
      }
      Convert(geometry, t, texture, vertices, indices);
      Queue(vertices, vertexCount, indices, indexCount, texture);
    }

    // Triangle by triangle: transformed, clipped to the scissor region, batched into commands.
    void SubmitClipped(const Geometry& geometry, Rml::Vector2f t, const Texture& texture) {
      Arena& arena = m_arenas[m_frame % kFrames];
      std::vector<RenderVertex>& outVertices = m_scratchVertices;
      std::vector<std::uint16_t>& outIndices = m_scratchIndices;
      outVertices.clear();
      outIndices.clear();
      const auto flush = [&]() {
        if (outIndices.empty()) {
          return;
        }
        RenderVertex* vertices;
        std::uint16_t* indices;
        if (arena.Take(static_cast<int>(outVertices.size()), static_cast<int>(outIndices.size()), vertices, indices)) {
          std::memcpy(vertices, outVertices.data(), outVertices.size() * sizeof(RenderVertex));
          std::memcpy(indices, outIndices.data(), outIndices.size() * sizeof(std::uint16_t));
          Queue(vertices, static_cast<int>(outVertices.size()), indices, static_cast<int>(outIndices.size()), texture);
        }
        outVertices.clear();
        outIndices.clear();
      };

      ClipVertex polygon[2][12];
      for (size_t i = 0; i + 2 < geometry.indices.size() + 0; i += 3) {
        for (int corner = 0; corner < 3; ++corner) {
          const Rml::Vertex& v = geometry.vertices[geometry.indices[i + corner]];
          float x = v.position.x + t.x, y = v.position.y + t.y;
          if (m_transformOn) {
            const Rml::Vector4f p = m_transform * Rml::Vector4f(x, y, 0, 1);
            const float w = p.w != 0 ? p.w : 1;
            x = p.x / w, y = p.y / w;
          }
          const std::uint32_t c = Straight(v.colour);
          polygon[0][corner] = {x, y, v.tex_coord.x * texture.u, v.tex_coord.y * texture.v,
                                static_cast<float>(c >> 16 & 255), static_cast<float>(c >> 8 & 255),
                                static_cast<float>(c & 255), static_cast<float>(c >> 24)};
        }
        int count = 3;
        int src = 0;
        if (m_scissorOn) {
          const float* s = m_scissor;
          count = ClipEdge(polygon[src], count, polygon[1 - src], [s](const ClipVertex& v) { return v.x - s[0]; }), src = 1 - src;
          count = ClipEdge(polygon[src], count, polygon[1 - src], [s](const ClipVertex& v) { return s[2] - v.x; }), src = 1 - src;
          count = ClipEdge(polygon[src], count, polygon[1 - src], [s](const ClipVertex& v) { return v.y - s[1]; }), src = 1 - src;
          count = ClipEdge(polygon[src], count, polygon[1 - src], [s](const ClipVertex& v) { return s[3] - v.y; }), src = 1 - src;
        }
        if (count < 3) {
          continue;
        }
        if (outVertices.size() + count > kChunkVertices) {
          flush();
        }
        const auto base = static_cast<std::uint16_t>(outVertices.size());
        for (int k = 0; k < count; ++k) {
          const ClipVertex& v = polygon[src][k];
          const auto channel = [](float f) { return static_cast<std::uint32_t>(std::lround(std::clamp(f, 0.0f, 255.0f))); };
          RenderVertex out;
          Put(out, v.x, v.y, channel(v.a) << 24 | channel(v.r) << 16 | channel(v.g) << 8 | channel(v.b), v.u, v.v);
          outVertices.push_back(out);
        }
        for (int k = 1; k + 1 < count; ++k) {
          outIndices.push_back(base);
          outIndices.push_back(static_cast<std::uint16_t>(base + k));
          outIndices.push_back(static_cast<std::uint16_t>(base + k + 1));
        }
      }
      flush();
    }

    // "<GRF path>" (a BMP/TGA/PNG/JPG of the game's data, magenta transparent) or a file under the client's folder;
    // "?game/<hex>" (cui::ResourceSource) is a name in the game's bytes as they are.
    // Icons ship inside the DLL, so installing the plugin installs them; the game's own PNG decoder reads them.
    static bool LoadIcon(const Rml::String& source, std::vector<std::uint32_t>& pixels, int& width, int& height) {
      const auto module = reinterpret_cast<HMODULE>(&__ImageBase);
      const std::string name = source.substr(sizeof(kIconPrefix) - 1);
      HRSRC found = FindResourceA(module, name.c_str(), MAKEINTRESOURCEA(10));  // RT_RCDATA
      HGLOBAL loaded = found ? LoadResource(module, found) : nullptr;
      const void* data = loaded ? LockResource(loaded) : nullptr;
      if (!data) {
        cui::g_host->Log("%s: no icon named %s", cui::kName, name.c_str());
        return false;
      }
      CBitmapRes bitmap;
      // Decode picks the decoder from the name's extension (BitmapResource.cpp:81).
      const std::string file = name + ".png";
      if (!bitmap.Decode(file.c_str(), data, static_cast<int>(SizeofResource(module, found)), false) || !bitmap.image.pixels) return false;
      width = bitmap.image.width;
      height = bitmap.image.height;
      pixels.assign(bitmap.image.pixels, bitmap.image.pixels + static_cast<size_t>(width) * height);
      bitmap.Unload();
      return width > 0 && height > 0;
    }

    static bool LoadPixels(const Rml::String& source, std::vector<std::uint32_t>& pixels, int& width, int& height) {
      if (source.rfind(kIconPrefix, 0) == 0) return LoadIcon(source, pixels, width, height);
      std::string name;
      if (source.rfind(kGamePrefix, 0) == 0) {
        for (size_t i = sizeof(kGamePrefix) - 1; i + 1 < source.size(); i += 2) {
          name.push_back(static_cast<char>(std::stoi(source.substr(i, 2), nullptr, 16)));
        }
      } else {
        name = cui::FromUtf8(source);
      }
      for (char& c : name) {
        if (c == '/') {
          c = '\\';
        }
      }
      CBitmapRes* bitmap = nullptr;
      if (name.size() >= 4 && _stricmp(name.c_str() + name.size() - 4, ".ebm") == 0) {
        auto* emblem = static_cast<CEmblemRes*>(ResourceMgr::Instance().Load(name));
        if (emblem) bitmap = &emblem->gif;
      } else {
        bitmap = static_cast<CBitmapRes*>(ResourceMgr::Instance().Load(Resolve(name.c_str())));
      }
      if (!bitmap || !bitmap->image.pixels || bitmap->image.width <= 0 || bitmap->image.height <= 0) {
        return false;
      }
      width = bitmap->image.width;
      height = bitmap->image.height;
      pixels.assign(bitmap->image.pixels, bitmap->image.pixels + static_cast<size_t>(width) * height);
      for (std::uint32_t& p : pixels) {
        if ((p & 0xFFFFFF) == 0xFF00FF) {
          p = 0;
        } else if (!bitmap->image.alpha) {
          p |= 0xFF000000;
        }
      }
      return true;
    }

    Arena m_arenas[kFrames];
    std::vector<CTexture*> m_released[kFrames];
    std::vector<std::unique_ptr<Converted>> m_retired[kFrames];
    unsigned m_frame = 0;
    Texture* m_white = nullptr;
    bool m_scissorOn = false;
    float m_scissor[4] = {};
    bool m_transformOn = false;
    Rml::Matrix4f m_transform;
    std::vector<RenderVertex> m_scratchVertices;
    std::vector<std::uint16_t> m_scratchIndices;
  };

  Renderer g_renderInterface;
}

std::string cui::ResourceSource(const std::string& name) {
  static const char kHex[] = "0123456789abcdef";
  std::string source = kGamePrefix;
  source.reserve(source.size() + name.size() * 2);
  for (const char c : name) {
    source.push_back(kHex[static_cast<unsigned char>(c) >> 4]);
    source.push_back(kHex[static_cast<unsigned char>(c) & 15]);
  }
  return source;
}

Rml::RenderInterface* cui::Renderer() {
  return &g_renderInterface;
}

void cui::BeginRender() {
  g_renderInterface.BeginFrame();
}

Rml::TextureHandle cui::CreateDynamicTexture(int width, int height) {
  return g_renderInterface.Create(width, height, nullptr);
}

void cui::UpdateDynamicTexture(Rml::TextureHandle texture, const std::uint32_t* pixels) {
  g_renderInterface.Update(texture, pixels);
}
