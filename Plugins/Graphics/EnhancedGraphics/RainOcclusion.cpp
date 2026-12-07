#include "RainOcclusion.h"

#include "ModelTriangles.h"
#include "Settings.h"
#include "Shadows.h"
#include "SpriteInterpolation.h"

#include "RoPlugin.h"

#include "Contents/Ground/GroundGeometry.h"
#include "Contents/World/World.h"
#include "Resource/World/TerrainResource.h"

#include <algorithm>
#include <cfloat>
#include <cmath>
#include <vector>

namespace enhanced {
  namespace {
    constexpr int kTexelsPerCell = 4;  // a ground cell is 10 units: 2.5 units per texel, about 6 cm
    constexpr int kBlockShift = RainCeilings::BlockShift;
    constexpr int kBlockTexels = 1 << kBlockShift;

    struct State {
      const GroundGeometry* ground = nullptr;  // the map the height map was built for
      const C3dAttr* terrain = nullptr;
      int columns = 0, rows = 0;               // ground cells
      int width = 0, height = 0;               // texels
      float originX = 0.0f, originZ = 0.0f;    // world position of texel (0, 0)'s corner
      float texel = 1.0f;
      bool water = false;
      int built = 0;                           // world.models[0, built) are in the map
      std::vector<float> heights;              // highest model surface per texel (smallest y); FLT_MAX: none
      std::vector<vector3d> scratch;
      // RainCeilings: per block, the highest (smallest y) of the terrain and the water, of the models, and of both.
      const C3dAttr* ceilingTerrain = nullptr;  // the terrain baseCeiling was built from
      int blockColumns = 0, blockRows = 0;
      std::vector<float> baseCeiling;
      std::vector<float> modelCeiling;
      std::vector<float> ceiling;
      RainCeilings ceilings;
    } g_state;

    void (CWorld::*g_onExitFrame)();

    // Lowers the texels under one triangle to its surface (top-down rasterisation, sampled at texel centres).
    void AddTriangle(const vector3d& a, const vector3d& b, const vector3d& c) {
      const State& s = g_state;
      const float inv = 1.0f / s.texel;
      const float ax = (a.x - s.originX) * inv, az = (a.z - s.originZ) * inv;
      const float bx = (b.x - s.originX) * inv, bz = (b.z - s.originZ) * inv;
      const float cx = (c.x - s.originX) * inv, cz = (c.z - s.originZ) * inv;
      const float area = (bx - ax) * (cz - az) - (bz - az) * (cx - ax);
      if (std::fabs(area) < 1e-4f) return;  // a wall seen from above: no area, the roof over it covers it
      const int x0 = std::max(0, static_cast<int>(std::floor(std::min({ax, bx, cx}) - 0.5f)));
      const int z0 = std::max(0, static_cast<int>(std::floor(std::min({az, bz, cz}) - 0.5f)));
      const int x1 = std::min(s.width - 1, static_cast<int>(std::ceil(std::max({ax, bx, cx}) - 0.5f)));
      const int z1 = std::min(s.height - 1, static_cast<int>(std::ceil(std::max({az, bz, cz}) - 0.5f)));
      const float scale = 1.0f / area;
      // No texel of the triangle is above its highest corner.
      if (x0 <= x1 && z0 <= z1) {
        const float top = std::min({a.y, b.y, c.y});
        for (int bz = z0 >> kBlockShift; bz <= z1 >> kBlockShift; ++bz) {
          for (int bx = x0 >> kBlockShift; bx <= x1 >> kBlockShift; ++bx) {
            const std::size_t block = static_cast<std::size_t>(bz) * s.blockColumns + bx;
            if (top < g_state.modelCeiling[block]) {
              g_state.modelCeiling[block] = top;
              g_state.ceiling[block] = std::min(g_state.ceiling[block], top);
            }
          }
        }
      }
      for (int z = z0; z <= z1; ++z) {
        const float pz = z + 0.5f;
        float* row = &g_state.heights[static_cast<std::size_t>(z) * s.width];
        for (int x = x0; x <= x1; ++x) {
          const float px = x + 0.5f;
          const float wa = ((bx - px) * (cz - pz) - (bz - pz) * (cx - px)) * scale;
          const float wb = ((cx - px) * (az - pz) - (cz - pz) * (ax - px)) * scale;
          const float wc = 1.0f - wa - wb;
          if (wa < 0.0f || wb < 0.0f || wc < 0.0f) continue;
          const float y = wa * a.y + wb * b.y + wc * c.y;
          if (y < row[x]) row[x] = y;
        }
      }
    }

    void AddModel(C3dActor& model) {
      VisitModelFaces(model, g_state.scratch, [](const C3dNode&, int, const vector3d& a, const vector3d& b, const vector3d& c) { AddTriangle(a, b, c); });
    }

    // The terrain's and the water's part of the bound. C3dAttr::Height interpolates between the four corners of the
    // terrain cell under the point and answers 0 where there is none, so a block's bound is the smallest of those
    // over every cell a point of the block can fall in (one texel of slack on each side for rounding), less a margin
    // for the interpolation's own rounding.
    void BuildBaseCeiling(const C3dAttr& terrain) {
      State& s = g_state;
      const float size = static_cast<float>(terrain.cellSize);
      const float halfX = static_cast<float>(terrain.width) * size * 0.5f, halfZ = static_cast<float>(terrain.height) * size * 0.5f;
      const float block = s.texel * kBlockTexels;
      float water = FLT_MAX;
      if (s.water) {
        for (const float level : s.ground->waterLevels) water = std::min(water, level);
        // GroundGeometry::WaterLevel answers 0 past the end of the list.
        if (s.ground->waterLevels.size() < static_cast<std::size_t>(s.ground->waterColumns) * s.ground->waterRows) water = std::min(water, 0.0f);
      }
      for (int bz = 0; bz < s.blockRows; ++bz) {
        // In the terrain's own coordinates (Height: gridZ = height * size / 2 + z).
        const float lowZ = halfZ + s.originZ + static_cast<float>(bz) * block - s.texel, highZ = lowZ + block + 2.0f * s.texel;
        for (int bx = 0; bx < s.blockColumns; ++bx) {
          const float lowX = halfX + s.originX + static_cast<float>(bx) * block - s.texel, highX = lowX + block + 2.0f * s.texel;
          float top = water;
          // Left of the terrain's first cell Height extrapolates from it: no bound there.
          if (size <= 0.0f || lowX + s.texel < -0.001f || lowZ + s.texel < -0.001f) {
            top = -FLT_MAX;
          } else {
            const int c0 = static_cast<int>(std::max(lowX, 0.0f) / size), c1 = static_cast<int>(highX / size);
            const int r0 = static_cast<int>(std::max(lowZ, 0.0f) / size), r1 = static_cast<int>(highZ / size);
            for (int row = r0; row <= r1; ++row) {
              for (int column = c0; column <= c1; ++column) {
                if (const TerrainHeightCell* cell = terrain.CellAt(column, row)) {
                  top = std::min({top, cell->heights[0], cell->heights[1], cell->heights[2], cell->heights[3]});
                } else {
                  top = std::min(top, 0.0f);
                }
              }
            }
            top -= 0.05f;
          }
          const std::size_t index = static_cast<std::size_t>(bz) * s.blockColumns + bx;
          s.baseCeiling[index] = top;
          s.ceiling[index] = std::min(top, s.modelCeiling[index]);
        }
      }
      s.ceilingTerrain = &terrain;
    }

    struct WorldHook : CWorld {
      // The map is being unloaded: its ground and models are about to be deleted.
      void OnExitFrameDetour() {
        g_state.ground = nullptr;
        g_state.terrain = nullptr;
        ForgetShadowWorld();
        ForgetSpriteInterpolation();
        (this->*g_onExitFrame)();
      }
    };
  }

  bool InstallRainOcclusion(const RoHostApi* host) {
    return ro::Hook(host, &CWorld::OnExitFrame, &WorldHook::OnExitFrameDetour, g_onExitFrame, kName);
  }

  void PrepareRainOcclusion(CWorld& world) {
    State& s = g_state;
    const GroundGeometry* ground = world.ground;
    if (!ground || !world.terrain || ground->width <= 0 || ground->height <= 0) {
      s.ground = nullptr;
      s.terrain = nullptr;
      s.ceilings = {};
      return;
    }
    if (s.ground != ground) {
      s.ground = ground;
      s.columns = ground->width;
      s.rows = ground->height;
      s.width = s.columns * kTexelsPerCell;
      s.height = s.rows * kTexelsPerCell;
      s.texel = ground->cellSize / kTexelsPerCell;
      // GroundBase::SpatialCell: column = floor(x / cellSize) + width / 2.
      s.originX = -static_cast<float>(s.columns / 2) * ground->cellSize;
      s.originZ = -static_cast<float>(s.rows / 2) * ground->cellSize;
      // GroundGeometry::WaterLevel divides by these.
      s.water = ground->waterColumns > 0 && ground->waterRows > 0 && s.columns >= ground->waterColumns && s.rows >= ground->waterRows;
      s.heights.assign(static_cast<std::size_t>(s.width) * s.height, FLT_MAX);
      s.built = 0;
      s.blockColumns = (s.width + kBlockTexels - 1) >> kBlockShift;
      s.blockRows = (s.height + kBlockTexels - 1) >> kBlockShift;
      const std::size_t blocks = static_cast<std::size_t>(s.blockColumns) * s.blockRows;
      s.modelCeiling.assign(blocks, FLT_MAX);
      s.baseCeiling.assign(blocks, -FLT_MAX);
      s.ceiling.assign(blocks, -FLT_MAX);
      s.ceilingTerrain = nullptr;
    }
    s.terrain = world.terrain;
    if (s.ceilingTerrain != s.terrain) BuildBaseCeiling(*s.terrain);
    // Models load on a worker thread; the game publishes them in order (CWorld::OnProcess), and only those are safe.
    const int published = std::min(world.published, static_cast<int>(world.models.size()));
    for (; s.built < published; ++s.built) {
      if (C3dActor* model = world.models[s.built]) AddModel(*model);
    }
    s.ceilings = {s.ceiling.data(), s.blockColumns, s.width, s.height, s.originX, s.originZ, s.texel};
  }

  RainHit RainSurface(float x, float z) {
    const State& s = g_state;
    RainHit hit{0.0f, Surface::Ground};
    if (!s.ground) return hit;
    hit.height = s.terrain->Height(x, z);
    const float fx = (x - s.originX) / s.texel, fz = (z - s.originZ) / s.texel;
    if (fx < 0.0f || fz < 0.0f || fx >= static_cast<float>(s.width) || fz >= static_cast<float>(s.height)) return hit;
    const int tx = static_cast<int>(fx), tz = static_cast<int>(fz);
    if (s.water) {
      // The game draws water over a cell whose ground is below the water level (BuildWaterPrimitive).
      const int column = tx / kTexelsPerCell, row = tz / kTexelsPerCell;
      const std::size_t index = static_cast<std::size_t>(column) + static_cast<std::size_t>(row) * s.columns;
      if (index < s.ground->cells.size() && s.ground->cells[index].top) {
        const float level = s.ground->WaterLevel(column, row);
        if (hit.height > level) hit = {level, Surface::Water};
      }
    }
    const float model = s.heights[static_cast<std::size_t>(tz) * s.width + tx];
    if (model < hit.height) hit = {model, Surface::Model};
    return hit;
  }

  const RainCeilings& RainCeilingMap() {
    return g_state.ceilings;
  }
}
