#include "Lightmap.h"

#include "RoPlugin.h"

#include "TorchCore.h"
#include "TorchPass.h"

#include "Client/Mode/CGameMode.h"
#include "Client/Mode/ModeMessage.h"
#include "Client/Mode/ModeMgr.h"
#include "Contents/Effects/Core/EffectTypes.h"
#include "Contents/Ground/GroundGeometry.h"
#include "Render/Textures/Texture.h"
#include "Resource/ResourceMgr.h"
#include "Resource/World/GroundResource.h"
#include "Resource/World/WorldResource.h"
#include "Utility/Threading/CSyncObject.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <cstdint>
#include <unordered_set>
#include <vector>

namespace torchfire {
  namespace {
    // The pass's light (TorchPass.cpp): reach 45 units, f^2 / (1 + d^2 / (0.2 reach^2)) with f = 1 - d^2 / reach^2,
    // half its strength about 15 units away (a character's height).
    constexpr float kReach = 45.0f;
    constexpr float kColour[3] = {1.0f, 0.58f, 0.28f};  // as the pass's
    constexpr float kPeak = 72.0f;                      // added to the lightmap's colour (0-255) under the flame, at Light 100 %
    constexpr int kTile = 8, kTilesPerAtlas = 1024, kAtlasSide = 256;

    void (GroundGeometry::*g_build)(CGndRes&, const float*, const float*, const float*);
    std::atomic<bool> g_baked{false};

    struct Torch {
      float x, y, z;
    };

    std::vector<Torch> MapTorches() {
      std::vector<Torch> torches;
      CGameMode* mode = g_modeMgr.GetGameMode();
      if (!mode) return torches;
      const char* rsw = reinterpret_cast<const char*>(mode->SendMsg(MM_QUERYRSWNAME, 0, 0, 0, 0));
      if (!rsw || !*rsw) return torches;
      ResourceMgr& resources = ResourceMgr::Instance();
      CSyncObject lock(&resources.m_lock);
      const auto* world = static_cast<C3dWorldRes*>(resources.Load(rsw));
      if (!world) return torches;
      std::unordered_set<uint32_t> seen;  // the game's pair of effects of a torch: one light
      for (const WorldEffectRecord* record : world->effects) {
        if (!record || record->id != EF_TORCH) continue;
        if (!seen.insert(SeedAt(record->position.x, record->position.z)).second) continue;
        torches.push_back({record->position.x, record->position.y, record->position.z});
      }
      return torches;
    }

    // How much a torch lights a point (0-1), as the pass's falloff.
    float Amount(const Torch& t, const float p[3]) {
      const float dx = t.x - p[0], dy = t.y - p[1], dz = t.z - p[2];
      const float d2 = dx * dx + dy * dy + dz * dz, r2 = kReach * kReach;
      if (d2 >= r2) return 0.0f;
      const float f = 1.0f - d2 / r2;
      return f * f / (1.0f + d2 / (0.2f * r2));
    }

    struct GroundHook : GroundGeometry {
      void BuildDetour(CGndRes& resource, const float* direction, const float* diffuse, const float* ambient) {
        (this->*g_build)(resource, direction, diffuse, ambient);
        g_baked = false;
        if (g_settings.light <= 0 || !RenderLayer_Active()) return;
        const std::vector<Torch> torches = MapTorches();
        GroundLightmapSet& set = this->lightmapSet;
        if (torches.empty() || set.lightmaps.empty()) return;
        const float strength = kPeak * std::clamp(g_settings.light, 0, 200) / 100.0f;

        // A lightmap several tiles share (a map's identical tiles stored once) is left as it is: lit for one, it would
        // light the others wherever they are.
        std::vector<uint8_t> uses(set.lightmaps.size(), 0);
        for (const GroundQuad& quad : this->tiles)
          if (quad.lightmap) {
            uint8_t& n = uses[static_cast<size_t>(quad.lightmap - set.lightmaps.data())];
            n = static_cast<uint8_t>(std::min(n + 1, 2));
          }

        // Each lit texel's added colour, by lightmap.
        std::vector<std::array<float, kTile * kTile>> added;
        std::vector<int> lit;  // lightmap index of added[i]
        int shared = 0;
        for (const GroundQuad& quad : this->tiles) {
          if (!quad.lightmap) continue;
          float lo[3], hi[3];
          for (int a = 0; a < 3; ++a) {
            lo[a] = hi[a] = quad.vertices[0].position[a];
            for (int c = 1; c < 4; ++c) {
              lo[a] = std::min(lo[a], quad.vertices[c].position[a]);
              hi[a] = std::max(hi[a], quad.vertices[c].position[a]);
            }
          }
          std::array<float, kTile * kTile> sum{};
          bool any = false;
          for (const Torch& t : torches) {
            const float closest[3] = {std::clamp(t.x, lo[0], hi[0]), std::clamp(t.y, lo[1], hi[1]), std::clamp(t.z, lo[2], hi[2])};
            if (Amount(t, closest) <= 0.0f) continue;
            // Texel (x, y) of the 8x8 tile: the quad's corners sit on texels 1 and 7 (GroundLightmapSet::Build's UVs),
            // the border texels only feed the filter.
            for (int y = 0; y < kTile; ++y)
              for (int x = 0; x < kTile; ++x) {
                const float u = std::clamp((x - 0.5f) / 6.0f, 0.0f, 1.0f), v = std::clamp((y - 0.5f) / 6.0f, 0.0f, 1.0f);
                float p[3];
                for (int a = 0; a < 3; ++a) {
                  const float top = quad.vertices[0].position[a] + (quad.vertices[1].position[a] - quad.vertices[0].position[a]) * u;
                  const float bottom = quad.vertices[2].position[a] + (quad.vertices[3].position[a] - quad.vertices[2].position[a]) * u;
                  p[a] = top + (bottom - top) * v;
                }
                const float amount = Amount(t, p);
                if (amount <= 0.0f) continue;
                sum[y * kTile + x] += amount;
                any = true;
              }
          }
          if (!any) continue;
          const int index = static_cast<int>(quad.lightmap - set.lightmaps.data());
          if (uses[index] > 1) {
            ++shared;
            continue;
          }
          added.push_back(sum);
          lit.push_back(index);
        }
        if (lit.empty()) {
          g_host->Log("%s: %zu torches, no lightmap tile in their reach (%d shared, left as they are)", kName, torches.size(), shared);
          return;
        }

        // Each atlas holding a lit tile is decoded and uploaded again as GroundLightmapSet::Build does, with the light
        // added to its colour (the lightmap's rgb is added to the ground; its alpha is the shadow).
        std::vector<int> order(lit.size());
        for (size_t i = 0; i < order.size(); ++i) order[i] = static_cast<int>(i);
        std::sort(order.begin(), order.end(), [&](int a, int b) { return lit[a] < lit[b]; });
        std::vector<uint32_t> pixels(kAtlasSide * kAtlasSide);
        std::array<unsigned char, 256> decoded;
        int atlases = 0;
        for (size_t k = 0; k < order.size();) {
          const int atlas = lit[order[k]] / kTilesPerAtlas;
          const int first = atlas * kTilesPerAtlas, count = std::min(kTilesPerAtlas, set.lightmapCount - first);
          size_t next = k;
          for (int tile = 0; tile < count; ++tile) {
            resource.Lightmap(first + tile, decoded.data());
            const float* add = nullptr;
            if (next < order.size() && lit[order[next]] == first + tile) add = added[order[next++]].data();
            const int column = tile % 32, row = tile / 32;
            for (int pixel = 0; pixel < kTile * kTile; ++pixel) {
              unsigned char* rgb = &decoded[64 + pixel * 3];
              if (add)
                for (int c = 0; c < 3; ++c)
                  rgb[c] = static_cast<unsigned char>(std::min(255.0f, rgb[c] + strength * kColour[c] * add[pixel] + 0.5f));
              pixels[(row * kTile + pixel / kTile) * kAtlasSide + column * kTile + pixel % kTile] =
                (uint32_t(decoded[pixel]) << 24) | (uint32_t(rgb[0]) << 16) | (uint32_t(rgb[1]) << 8) | rgb[2];
            }
            if (!add) continue;
            // The colours the game reads off a tile (the models' light, GroundGeometry::LightmapSample) follow.
            GroundLightmap& map = set.lightmaps[first + tile];
            std::copy_n(&decoded[172], 3, map.color);
            const unsigned samples[4] = {9, 13, 41, 45};
            for (int corner = 0; corner < 4; ++corner) {
              map.cornerColors[corner].r = decoded[64 + samples[corner] * 3];
              map.cornerColors[corner].g = decoded[65 + samples[corner] * 3];
              map.cornerColors[corner].b = decoded[66 + samples[corner] * 3];
            }
          }
          k = next;
          if (atlas < static_cast<int>(set.lightmapTextures.size()) && set.lightmapTextures[atlas]) {
            // As TextureCache::Upload fills it when the map loads (option 0).
            set.lightmapTextures[atlas]->Upload(0, 0, kAtlasSide, kAtlasSide, pixels.data(), 0, 0);
            ++atlases;
          }
        }
        // A cell's colour is its top tile's lightmap colour doubled (GroundGeometry::Build).
        for (GroundCell& cell : this->cells)
          if (cell.top && cell.top->lightmap)
            for (int c = 0; c < 3; ++c) cell.color[c] = static_cast<unsigned char>(std::min(255u, 2u * cell.top->lightmap->color[c]));
        g_baked = true;
        g_host->Log("%s: %zu torches lit %zu lightmap tiles in %d atlases (%d shared tiles left as they are)", kName, torches.size(),
                    lit.size(), atlases, shared);
      }
    };
  }

  bool InstallLightmap(const RoHostApi* host) {
    return ro::HookVirtual<&GroundGeometry::Build>(host, &GroundHook::BuildDetour, g_build, kName);
  }

  bool TorchesBaked() {
    return g_baked;
  }
}
