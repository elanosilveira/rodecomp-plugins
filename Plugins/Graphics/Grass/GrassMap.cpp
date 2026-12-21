// Filter vegetation and root colour once per ground texture. The chunk worker samples this field
// at world-anchored Poisson disk points; density changes spacing, not the odds of missing a tuft.
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include "Grass.h"
#include "../SmoothTerrain/SmoothTerrainApi.h"

#include "RoPlugin.h"

#include "Contents/Ground/GroundGeometry.h"
#include "Render/Textures/Texture.h"
#include "Resource/Bitmap/BitmapResource.h"
#include "Resource/Bitmap/TextureNames.h"
#include "Resource/ResourceMgr.h"
#include "Utility/Threading/CSyncObject.h"

#include <algorithm>
#include <cmath>
#pragma push_macro("private")
#pragma push_macro("protected")
#undef private
#undef protected
#include <condition_variable>
#include <cstdio>
#include <list>
#include <mutex>
#include <thread>
#include <share.h>
#pragma pop_macro("protected")
#pragma pop_macro("private")
#include <windows.h>
#include <string>
#include <unordered_map>

namespace grass {
  float Hash12(float x, float y);
  namespace {
    constexpr int kMaskSide = 64;

    // Throw darts on a torus once on the chunk worker. Half-spacing buckets have
    // diagonal < 0.72, so each holds at most one point. Wrapped neighbour tests
    // keep the same exclusion radius across tile seams and independent chunks.
    struct Meadow {
      static constexpr int side = 128;
      static constexpr int mask = side - 1;
      struct Point { float x, z; };
      Point points[side][side]{};

      Meadow() {
        std::uint32_t seed = 0x7f4a7c15u;
        auto coordinate = [&]() {
          seed ^= seed << 13;
          seed ^= seed >> 17;
          seed ^= seed << 5;
          return float(seed >> 8) * (side / 16777216.0f);
        };
        int remaining = side * side / 4;
        while (remaining) {
          const float x = coordinate(), z = coordinate();
          const int i = int(x), j = int(z);
          bool clear = true;
          for (int b = j - 2; clear && b <= j + 2; ++b)
            for (int a = i - 2; a <= i + 2; ++a) {
              const auto& p = points[b & mask][a & mask];
              if (p.x == 0) continue;
              const float dx = a + p.x - x, dz = b + p.z - z;
              if (dx * dx + dz * dz < 1.44f * 1.44f) {
                clear = false;
                break;
              }
            }
          if (!clear || x == i) continue;
          points[j][i] = {x - i, z - j};
          --remaining;
        }
      }
    };

    using Key = std::uint64_t;
    Key Hash(Key h, const void* data, size_t bytes) {
      const auto* p = static_cast<const unsigned char*>(data);
      while (bytes--) h = (h ^ *p++) * 1099511628211ull;
      return h;
    }

    struct Mask {
      struct Pixel { std::uint8_t r, g, b, coverage; };
      std::vector<Pixel> pixels;
      Key hash = 0;
    };
    struct Top {
      struct Vertex { float position[3], u, v, tint[3]; } vertices[4];
      const Mask* mask;  // node in Snapshot::masks, stable across rehashes
    };
    struct Input {
      std::vector<Top> tops;
      Key hash = 0;
    };
    struct Snapshot {
      float waterTop;
      std::unordered_map<std::string, Mask> masks;
      std::vector<Input> inputs;
    };
    void CancelRequests();

    float Vegetation(float r, float g, float b) {
      // Yellow-green is still foliage when blue is low. Neutral stone and brown soil are not.
      const float hue = std::clamp((g - r + 0.12f * g) / (0.18f * g + 1.0f), 0.0f, 1.0f);
      return hue * std::clamp((g - b - 0.08f * g) / (0.16f * g + 4.0f), 0.0f, 1.0f);
    }

    const Mask* MaskOf(Snapshot& snapshot, const CTexture* texture) {
      if (!texture || !*texture->m_name) return nullptr;
      auto [it, fresh] = snapshot.masks.try_emplace(texture->m_name);
      Mask& result = it->second;
      auto& mask = result.pixels;
      if (!fresh) return mask.empty() ? nullptr : &result;
      ResourceMgr& resources = ResourceMgr::Instance();
      {
        CSyncObject lock(&resources.m_lock);
        if (auto* bitmap = static_cast<CBitmapRes*>(resources.Load(Resolve(texture->m_name)))) {
          const BitmapImage& image = bitmap->image;
          if (image.pixels && image.width > 0 && image.height > 0) {
            struct Sample { float weight, r, g, b; int seen; };
            std::vector<Sample> samples(kMaskSide * kMaskSide);
            for (int y = 0; y < image.height; ++y)
              for (int x = 0; x < image.width; ++x) {
                const std::uint32_t c = image.pixels[static_cast<size_t>(y) * image.width + x];
                if ((c & 0x00F8F8F8u) == 0x00F800F8u) continue;  // the colour key's magenta hole
                const int at = (y * kMaskSide / image.height) * kMaskSide + x * kMaskSide / image.width;
                auto& sample = samples[at];
                ++sample.seen;
                const float r = float((c >> 16) & 255), g = float((c >> 8) & 255), b = float(c & 255);
                const float w = Vegetation(r, g, b);
                sample.weight += w;
                sample.r += w * r;
                sample.g += w * g;
                sample.b += w * b;
              }
            // Require broad vegetation, not isolated moss in paving joints. Filter premultiplied
            // colour so the dirt in a small gap doesn't turn the surrounding blades brown.
            float total = 0;
            for (const auto& s : samples) total += s.weight;
            if (total >= 0.25f * image.width * image.height) {
              mask.resize(samples.size());
              for (int y = 0; y < kMaskSide; ++y)
                for (int x = 0; x < kMaskSide; ++x) {
                  const int i = y * kMaskSide + x;
                  if (!samples[i].seen && image.width >= kMaskSide && image.height >= kMaskSide) continue;
                  Sample sum{};
                  for (int j = std::max(0, y - 2); j <= std::min(kMaskSide - 1, y + 2); ++j)
                    for (int k = std::max(0, x - 2); k <= std::min(kMaskSide - 1, x + 2); ++k) {
                      const auto& s = samples[j * kMaskSide + k];
                      sum.weight += s.weight;
                      sum.seen += s.seen;
                      sum.r += s.r;
                      sum.g += s.g;
                      sum.b += s.b;
                    }
                  if (sum.weight <= 0.22f * sum.seen) continue;
                  const float cover = std::min(1.0f, (sum.weight / sum.seen - 0.22f) / 0.42f);
                  mask[i] = {std::uint8_t(sum.r / sum.weight), std::uint8_t(sum.g / sum.weight),
                             std::uint8_t(sum.b / sum.weight), std::uint8_t(255 * cover * cover * (3 - 2 * cover))};
                }
            }
          }
          if (!bitmap->references) resources.Remove(bitmap);
        }
      }
      if (mask.empty()) return nullptr;
      result.hash = Hash(14695981039346656037ull, mask.data(), mask.size() * sizeof(Mask::Pixel));
      return &result;
    }

    struct MapState {
      const GroundGeometry* ground = nullptr;
      const GroundCell* cells = nullptr;  // a new map may reuse the ground object: its cells are new
      float waterTop = 1e9f;
      int across = 0, down = 0;
      std::shared_ptr<const Snapshot> snapshot;
      std::vector<float> boxes;         // per chunk, 6 floats
    } g_map;

    float Frac(float v) { return v - std::floor(v); }

    // Value noise over the hash, as the shaders' valueNoise.
    float ValueNoise(float x, float y) {
      const float ix = std::floor(x), iy = std::floor(y), fx = x - ix, fy = y - iy;
      const float ux = fx * fx * (3.0f - 2.0f * fx), uy = fy * fy * (3.0f - 2.0f * fy);
      const float bottom = Hash12(ix, iy) + (Hash12(ix + 1.0f, iy) - Hash12(ix, iy)) * ux;
      const float top = Hash12(ix, iy + 1.0f) + (Hash12(ix + 1.0f, iy + 1.0f) - Hash12(ix, iy + 1.0f)) * ux;
      return bottom + (top - bottom) * uy;
    }
  }

  float Hash12(float x, float y) {
    float q0 = Frac(x * 0.1031f), q1 = Frac(y * 0.1031f), q2 = Frac(x * 0.1031f);
    const float d = q0 * (q1 + 33.33f) + q1 * (q2 + 33.33f) + q2 * (q0 + 33.33f);
    q0 += d;
    q1 += d;
    q2 += d;
    return Frac((q0 + q1) * q2);
  }


  float ClumpAt(float x, float z) {
    const float n = ValueNoise(x * 0.085f, z * 0.085f) * 0.65f + ValueNoise(x * 0.2295f + 9.0f, z * 0.2295f + 9.0f) * 0.35f;
    return std::clamp((n - 0.22f) / 0.56f, 0.0f, 1.0f);
  }

  void GrassMapUse(const GroundGeometry* ground, float waterTop) {
    const GroundCell* cells = ground ? ground->cells.data() : nullptr;
    if (ground == g_map.ground && cells == g_map.cells && waterTop == g_map.waterTop) return;
    CancelRequests();
    g_map = {};
    g_map.ground = ground;
    g_map.cells = cells;
    g_map.waterTop = waterTop;
    if (!ground || ground->width <= 0 || ground->height <= 0) return;
    g_map.across = (ground->width + kChunkCells - 1) / kChunkCells;
    g_map.down = (ground->height + kChunkCells - 1) / kChunkCells;
    auto snapshot = std::make_shared<Snapshot>();
    snapshot->waterTop = waterTop;
    snapshot->inputs.resize(static_cast<size_t>(g_map.across) * g_map.down);
    g_map.boxes.assign(snapshot->inputs.size() * 6, 0.0f);
    // Bump when the placement algorithm or packed record changes.
    constexpr Key version = 0x475241535300000aull;
    Key seed = Hash(version, &waterTop, sizeof waterTop);
    seed = Hash(seed, &kTuftStep, sizeof kTuftStep);
    seed = Hash(seed, &kTallest, sizeof kTallest);
    int greenChunks = 0;
    for (int cr = 0; cr < g_map.down; ++cr)
      for (int cc = 0; cc < g_map.across; ++cc) {
        const size_t at = static_cast<size_t>(cr) * g_map.across + cc;
        Input& input = snapshot->inputs[at];
        input.hash = seed;
        float* box = &g_map.boxes[at * 6];
        box[0] = box[1] = box[2] = 1e30f;
        box[3] = box[4] = box[5] = -1e30f;
        for (int r = cr * kChunkCells; r < std::min((cr + 1) * kChunkCells, ground->height); ++r)
          for (int c = cc * kChunkCells; c < std::min((cc + 1) * kChunkCells, ground->width); ++c) {
            const GroundCell& cell = ground->cells[static_cast<size_t>(r) * ground->width + c];
            if (!cell.top) continue;
            const Mask* mask = MaskOf(*snapshot, cell.top->texture);
            if (!mask) continue;
            // Snapshot the strips actually drawn. Patch storage belongs to the game
            // thread; the worker and disk cache use only the copied vertex data.
            const auto append = [&](const GroundQuad& quad) {
              bool dry = false;
              for (const auto& v : quad.vertices) dry |= v.position[1] <= waterTop;
              if (!dry) return;
              Top& top = input.tops.emplace_back();
              top.mask = mask;
              for (int i = 0; i < 4; ++i) {
                const auto& v = quad.vertices[i];
                const auto& tint = v.colorChannels;
                top.vertices[i] = {{v.position[0], v.position[1], v.position[2]}, v.u, v.v,
                                   {float(tint.red), float(tint.green), float(tint.blue)}};
                for (int k = 0; k < 3; ++k) {
                  box[k] = std::min(box[k], v.position[k]);
                  box[3 + k] = std::max(box[3 + k], v.position[k]);
                }
              }
              input.hash = Hash(input.hash, top.vertices, sizeof top.vertices);
              input.hash = Hash(input.hash, &mask->hash, sizeof mask->hash);
            };
            if (const auto* patch = TerrainFor(cell.top)) {
              for (const auto& part : *patch) append(part);
            } else {
              append(*cell.top);
            }
          }
        if (input.tops.empty()) continue;
        ++greenChunks;
        // The tufts' room: up (-y), their lean and cards aside.
        box[0] -= kBladeMargin;
        box[2] -= kBladeMargin;
        box[3] += kBladeMargin;
        box[5] += kBladeMargin;
        box[1] -= kTallest * 1.5f;
      }
    g_host->Log("%s: %d of %d ground chunks with green ground (%zu textures read)", kName, greenChunks, g_map.across * g_map.down, snapshot->masks.size());
    g_map.snapshot = std::move(snapshot);
  }

  int GrassMapAcross() { return g_map.across; }
  int GrassMapDown() { return g_map.down; }

  bool GrassMapChunk(int column, int row, float box[6]) {
    if (column < 0 || row < 0 || column >= g_map.across || row >= g_map.down) return false;
    const size_t at = static_cast<size_t>(row) * g_map.across + column;
    if (g_map.snapshot->inputs[at].tops.empty()) return false;
    std::copy_n(&g_map.boxes[at * 6], 6, box);
    return true;
  }

  static std::shared_ptr<GrassChunk> Build(const Input& input, float waterTop, int percent, float flowers) {
    if (!percent) return nullptr;
    struct Blade {
      float key, x, y, z;
      std::uint32_t look, slope;
    };
    std::vector<Blade> blades;
    static const Meadow meadow;
    const float half = 0.5f * kTuftStep / std::sqrt(std::sqrt(percent * 0.01f));
    for (const Top& top : input.tops) {
        const auto& mask = top.mask->pixels;
        const auto* v = top.vertices;
        const float x0 = v[0].position[0], z0 = v[0].position[2], side = v[1].position[0] - x0, depth = v[2].position[2] - z0;
        if (!(side > 0.0f) || !(depth > 0.0f)) continue;
        // The two triangles can have different tangents. Quantize once per face,
        // with exact zero on flat ground and a bounded response at cliff edges.
        const auto gradient = [](float delta, float span) {
          return unsigned(128 + std::lround(127.0f * std::clamp(delta / span, -1.0f, 1.0f)));
        };
        const float y0 = v[0].position[1], y1 = v[1].position[1], y2 = v[2].position[1], y3 = v[3].position[1];
        const unsigned upperSlope = gradient(y1 - y0, side) | (gradient(y2 - y0, depth) << 8);
        const unsigned lowerSlope = gradient(y3 - y2, side) | (gradient(y3 - y1, depth) << 8);
        const int i0 = static_cast<int>(std::floor(x0 / half)), i1 = static_cast<int>(std::ceil((x0 + side) / half));
        const int j0 = static_cast<int>(std::floor(z0 / half)), j1 = static_cast<int>(std::ceil((z0 + depth) / half));
        for (int j = j0; j < j1; ++j)
          for (int i = i0; i < i1; ++i) {
            const auto& p = meadow.points[j & Meadow::mask][i & Meadow::mask];
            if (p.x == 0) continue;
            const float idx = static_cast<float>(i), idz = static_cast<float>(j);
            const float x = (idx + p.x) * half, z = (idz + p.z) * half;
            const float fx = (x - x0) / side, fz = (z - z0) / depth;
            if (fx < 0.0f || fx >= 1.0f || fz < 0.0f || fz >= 1.0f) continue;
            // The quad is drawn as the strip 0 1 2 3: its diagonal runs from corner 1 to corner 2.
            float y, u, t;
            if (fx + fz <= 1.0f) {
              y = v[0].position[1] + fx * (v[1].position[1] - v[0].position[1]) + fz * (v[2].position[1] - v[0].position[1]);
              u = v[0].u + fx * (v[1].u - v[0].u) + fz * (v[2].u - v[0].u);
              t = v[0].v + fx * (v[1].v - v[0].v) + fz * (v[2].v - v[0].v);
            } else {
              const float gx = 1.0f - fx, gz = 1.0f - fz;
              y = v[3].position[1] + gx * (v[2].position[1] - v[3].position[1]) + gz * (v[1].position[1] - v[3].position[1]);
              u = v[3].u + gx * (v[2].u - v[3].u) + gz * (v[1].u - v[3].u);
              t = v[3].v + gx * (v[2].v - v[3].v) + gz * (v[1].v - v[3].v);
            }
            if (y > waterTop) continue;  // under the water (up is -y)
            const int mu = std::clamp(static_cast<int>(Frac(u) * kMaskSide), 0, kMaskSide - 1);
            const int mv = std::clamp(static_cast<int>(Frac(t) * kMaskSide), 0, kMaskSide - 1);
            const auto& pixel = mask[mv * kMaskSide + mu];
            if (!pixel.coverage) continue;
            const float clump = ClumpAt(x, z);
            const bool flower = flowers > 0.0f && Hash12(idx + 31.7f, idz + 31.7f) < flowers && ValueNoise(x * 0.07f + 3.3f, z * 0.07f + 3.3f) > 0.56f;
            // Its height: lush meadow carpet everywhere, billowing taller in clumps.
            const float tall = (pixel.coverage / 255.0f) * (0.58f + 0.48f * Hash12(idx + 2.1f, idz + 2.1f)) *
                               (2.4f + 3.6f * clump * std::sqrt(clump)) * (flower ? 1.08f : 1.0f);
            const auto tallByte = static_cast<std::uint8_t>(std::clamp(std::lround(tall / kTallest * 255.0f), 1l, 255l));
            // Interpolate the same triangle's diffuse tint. Thinning uses chunk.keys, leaving 15 bits for RGB.
            const bool upper = fx + fz <= 1.0f;
            const float w = std::abs(1.0f - fx - fz);
            auto channel = [&](int k, unsigned value) {
              const float tint = w * v[upper ? 0 : 3].tint[k] + (upper ? fx : 1 - fz) * v[1].tint[k] +
                                 (upper ? fz : 1 - fx) * v[2].tint[k];
              return static_cast<std::uint32_t>(value * tint * (31.0f / (255.0f * 255.0f)) + 0.5f);
            };
            const auto rgb = channel(0, pixel.r) << 10 | channel(1, pixel.g) << 5 | channel(2, pixel.b);
            // Low six alpha bits are reserved for the expanded DX9 corner index.
            const auto look = (unsigned(pixel.coverage >> 6) << 30) | (flower ? 0x800000u : 0u) |
                              (rgb >> 8) << 16 | unsigned(tallByte) << 8 | (rgb & 255u);
            blades.push_back({Hash12(idx + 7.7f, idz + 7.7f), x, y, z, look, upper ? upperSlope : lowerSlope});
          }
      }
    if (blades.empty()) return nullptr;
    std::sort(blades.begin(), blades.end(), [](const Blade& a, const Blade& b) { return a.key < b.key; });
    auto chunk = std::make_shared<GrassChunk>();
    chunk->keys.reserve(blades.size());
    chunk->vertices.reserve(blades.size());
    float* box = chunk->box;
    box[0] = box[1] = box[2] = 1e30f;
    box[3] = box[4] = box[5] = -1e30f;
    for (const Blade& b : blades) {
      chunk->vertices.push_back({b.x, b.y, b.z, b.look, b.slope});
      chunk->keys.push_back(b.key);
      box[0] = std::min(box[0], b.x);
      box[1] = std::min(box[1], b.y);
      box[2] = std::min(box[2], b.z);
      box[3] = std::max(box[3], b.x);
      box[4] = std::max(box[4], b.y);
      box[5] = std::max(box[5], b.z);
    }
    box[0] -= kBladeMargin;
    box[2] -= kBladeMargin;
    box[3] += kBladeMargin;
    box[5] += kBladeMargin;
    box[1] -= kTallest * 1.5f;
    return chunk;
  }

  namespace {
    // Direct-mapped disk cache: 1024 slots of at most 256 KiB. A collision, a short write or a
    // concurrent writer is a miss. Never open a file from the game's thread.
    constexpr size_t kSlotBytes = 256 * 1024;
    struct Header {
      Key key, checksum;
      float box[6];
      std::uint32_t count;
    };
    constexpr size_t kRecord = sizeof(BladeVertex) + sizeof(float);
    constexpr size_t kMaxRecords = (kSlotBytes - sizeof(Header)) / kRecord;

    Key Checksum(const Header& h, const GrassChunk& chunk) {
      Key sum = Hash(h.key, h.box, sizeof h.box);
      sum = Hash(sum, chunk.keys.data(), h.count * sizeof(float));
      return Hash(sum, chunk.vertices.data(), h.count * sizeof(BladeVertex));
    }

    std::wstring CacheDirectory() {
      wchar_t base[MAX_PATH];
      const DWORD n = GetEnvironmentVariableW(L"LOCALAPPDATA", base, MAX_PATH);
      if (!n || n >= MAX_PATH) return {};
      std::wstring path(base, n);
      path += L"\\RagexeGrass";
      if (!CreateDirectoryW(path.c_str(), nullptr) && GetLastError() != ERROR_ALREADY_EXISTS) return {};
      return path;
    }

    bool Load(const wchar_t* path, Key key, std::shared_ptr<GrassChunk>& out) {
      std::unique_ptr<FILE, decltype(&fclose)> file(_wfsopen(path, L"rb", _SH_DENYWR), fclose);
      if (!file) return false;
      Header h;
      if (fread(&h, sizeof h, 1, file.get()) != 1 || h.key != key || h.count > kMaxRecords) return false;
      auto chunk = std::make_shared<GrassChunk>();
      chunk->keys.resize(h.count);
      chunk->vertices.resize(h.count);
      if (h.count && (fread(chunk->keys.data(), sizeof(float), h.count, file.get()) != h.count ||
                      fread(chunk->vertices.data(), sizeof(BladeVertex), h.count, file.get()) != h.count)) return false;
      if (fgetc(file.get()) != EOF || ferror(file.get()) || Checksum(h, *chunk) != h.checksum) return false;
      std::copy_n(h.box, 6, chunk->box);
      if (h.count) out = std::move(chunk);
      return true;
    }

    void Store(const wchar_t* path, Key key, const GrassChunk* chunk) {
      if (chunk && chunk->vertices.size() > kMaxRecords) return;
      std::unique_ptr<FILE, decltype(&fclose)> file(_wfsopen(path, L"wb", _SH_DENYRW), fclose);
      if (!file) return;
      Header h{};
      h.key = key;
      if (chunk) {
        std::copy_n(chunk->box, 6, h.box);
        h.count = static_cast<std::uint32_t>(chunk->vertices.size());
        h.checksum = Checksum(h, *chunk);
      } else {
        h.checksum = Hash(key, h.box, sizeof h.box);
      }
      if (fwrite(&h, sizeof h, 1, file.get()) != 1 || !chunk) return;
      if (fwrite(chunk->keys.data(), sizeof(float), h.count, file.get()) != h.count) return;
      fwrite(chunk->vertices.data(), sizeof(BladeVertex), h.count, file.get());
    }

    struct Request {
      Key key;
      std::shared_ptr<const Snapshot> snapshot;
      size_t index;
      int amount;
      float flowers, priority;
      bool wanted;
    };
    struct Entry {
      Key key;
      std::shared_ptr<const GrassChunk> chunk;
      size_t bytes;
    };
    struct Cache {
      std::mutex mutex;
      std::condition_variable wake;
      std::thread worker;
      bool stop = false, collecting = false;
      std::vector<Request> queue;
      const Snapshot* active = nullptr;
      Key activeKey = 0, serial = 0;
      std::list<Entry> recent;
      std::unordered_map<Key, std::list<Entry>::iterator> entries;
      GrassCacheStats stats{};
    } g_cache;

    void CancelRequests() {
      Cache& c = g_cache;
      std::lock_guard lock(c.mutex);
      c.stats.dropped += c.queue.size();
      c.queue.clear();
      c.active = nullptr;  // worker owns its snapshot until completion, but cannot publish it
      c.collecting = false;
    }

    void Remember(Key key, const std::shared_ptr<GrassChunk>& chunk) {
      constexpr size_t budget = 64 * 1024 * 1024;
      Cache& c = g_cache;
      size_t bytes = sizeof(Entry);
      if (chunk) bytes += sizeof(GrassChunk) + chunk->vertices.capacity() * sizeof(BladeVertex) + chunk->keys.capacity() * sizeof(float);
      while (!c.recent.empty() && (c.recent.size() >= 2048 || c.stats.memoryBytes + bytes > budget)) {
        c.stats.memoryBytes -= c.recent.back().bytes;
        c.entries.erase(c.recent.back().key);
        c.recent.pop_back();
      }
      c.recent.push_front({key, chunk, bytes});
      c.entries.emplace(key, c.recent.begin());
      c.stats.memoryBytes += bytes;
    }

    void Work() {
      const auto directory = CacheDirectory();
      Cache& c = g_cache;
      for (;;) {
        Request job;
        {
          std::unique_lock lock(c.mutex);
          c.wake.wait(lock, [&] { return c.stop || (!c.collecting && !c.queue.empty()); });
          if (c.stop) return;
          job = std::move(c.queue.back());
          c.queue.pop_back();
          c.active = job.snapshot.get();
          c.activeKey = job.key;
          c.stats.inFlight = 1;
        }
        wchar_t path[MAX_PATH];
        const bool disk = !directory.empty() && _snwprintf_s(path, MAX_PATH, _TRUNCATE, L"%ls\\%03x.grass", directory.c_str(),
                                                           static_cast<unsigned>((job.key >> 32) % 1024)) > 0;
        std::shared_ptr<GrassChunk> chunk;
        const bool loaded = disk && Load(path, job.key, chunk);
        if (!loaded) chunk = Build(job.snapshot->inputs[job.index], job.snapshot->waterTop, job.amount, job.flowers);
        {
          std::lock_guard lock(c.mutex);
          c.stats.inFlight = 0;
          if (!c.active) {
            ++c.stats.dropped;
            continue;
          }
          c.active = nullptr;
          if (loaded) ++c.stats.diskHits;
          else ++c.stats.built;
          if (chunk) chunk->serial = ++c.serial;
          Remember(job.key, chunk);
        }
        if (disk && !loaded) Store(path, job.key, chunk.get());
      }
    }
  }

  void GrassMapPrefetchBegin() {
    Cache& c = g_cache;
    std::lock_guard lock(c.mutex);
    c.collecting = true;
    for (auto& job : c.queue) job.wanted = false;
  }

  bool GrassMapFetch(int column, int row, float flowers, int amount, float priority, std::shared_ptr<const GrassChunk>& out) {
    out.reset();
    if (column < 0 || row < 0 || column >= g_map.across || row >= g_map.down) return true;
    const size_t index = static_cast<size_t>(row) * g_map.across + column;
    const Input& input = g_map.snapshot->inputs[index];
    if (input.tops.empty()) return true;
    const Key key = Hash(Hash(input.hash, &amount, sizeof amount), &flowers, sizeof flowers);
    Cache& c = g_cache;
    std::lock_guard lock(c.mutex);
    if (c.stop) return true;
    const auto found = c.entries.find(key);
    if (found != c.entries.end()) {
      ++c.stats.hits;
      c.recent.splice(c.recent.begin(), c.recent, found->second);
      out = found->second->chunk;
      return true;
    }
    if (c.active && c.activeKey == key) return false;
    for (auto& job : c.queue) {
      if (job.key != key) continue;
      job.priority = priority;
      job.wanted = true;
      return false;
    }
    ++c.stats.misses;
    c.queue.push_back({key, g_map.snapshot, index, amount, flowers, priority, true});
    return false;
  }

  void GrassMapPrefetchEnd() {
    Cache& c = g_cache;
    std::lock_guard lock(c.mutex);
    c.collecting = false;
    const auto end = std::remove_if(c.queue.begin(), c.queue.end(), [](const Request& job) { return !job.wanted; });
    c.stats.dropped += c.queue.end() - end;
    c.queue.erase(end, c.queue.end());
    if (c.queue.empty()) return;
    std::sort(c.queue.begin(), c.queue.end(), [](const Request& a, const Request& b) { return a.priority > b.priority; });
    if (!c.worker.joinable()) c.worker = std::thread(Work);
    c.wake.notify_one();
  }

  GrassCacheStats GrassMapStats() {
    std::lock_guard lock(g_cache.mutex);
    auto stats = g_cache.stats;
    stats.queued = g_cache.queue.size();
    return stats;
  }

  void GrassMapShutdown() {
    GrassMapUse(nullptr, 0.0f);
    Cache& c = g_cache;
    {
      std::lock_guard lock(c.mutex);
      c.stop = true;
    }
    c.wake.notify_one();
    if (c.worker.joinable()) c.worker.join();
    c.entries.clear();
    c.recent.clear();
    c.stats.memoryBytes = 0;
  }
}
