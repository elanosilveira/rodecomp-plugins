// What rain lands on: a top-down height map of the map, the technique shipped engines use to keep rain from falling
// through roofs and trees (Remember Me's depth map from above, Alan Wake 2's world height buffer).
// Each texel holds the highest model surface above that spot: every triangle of the map's static models (buildings,
// trees, bridges) is rasterised into it once, as the game publishes the model. A drop ends at the first of that
// surface, the water's surface and the terrain.
#ifndef RAGEXE_PLUGIN_ENHANCEDGRAPHICS_RAINOCCLUSION_H
#define RAGEXE_PLUGIN_ENHANCEDGRAPHICS_RAINOCCLUSION_H

#include <cfloat>

class CWorld;
struct RoHostApi;

namespace enhanced {
  enum class Surface { Ground, Model, Water };

  struct RainHit {
    float height;  // world y of the first surface a falling drop meets; y grows downwards
    Surface surface;
  };

  // A coarse bound of RainSurface: the map in square blocks of texels, each holding a y that no surface of the block
  // is above (y grows downwards, so RainSurface(x, z).height >= At(x, z)). A drop above it has not landed.
  struct RainCeilings {
    // A block is 8 x 8 texels (20 x 20 world units, two ground cells): fine enough that a drop over open ground is
    // seldom in a block that also holds a roof or a slope rising above it, which is what sends it to RainSurface.
    static constexpr int BlockShift = 3;

    const float* blocks = nullptr;         // rows of `columns` blocks
    int columns = 0;
    int width = 0, height = 0;             // texels; 0: no map
    float originX = 0.0f, originZ = 0.0f;  // as RainSurface's
    float texel = 1.0f;

    // The bound at (x, z); -FLT_MAX where there is none (outside the map), so that the caller asks RainSurface.
    float At(float x, float z) const {
      const float fx = (x - originX) / texel, fz = (z - originZ) / texel;
      if (!(fx >= 0.0f && fz >= 0.0f && fx < static_cast<float>(width) && fz < static_cast<float>(height))) return -FLT_MAX;
      return blocks[(static_cast<int>(fz) >> BlockShift) * columns + (static_cast<int>(fx) >> BlockShift)];
    }
  };

  // CWorld::OnExitFrame (hooked): forgets the map being unloaded, here, in the shadows and in the sprite in-betweens.
  bool InstallRainOcclusion(const RoHostApi* host);
  // Once per frame: starts the map of a new world, and adds the models published since the last call.
  void PrepareRainOcclusion(CWorld& world);
  // The surface under (x, z), after PrepareRainOcclusion this frame.
  RainHit RainSurface(float x, float z);
  // The bound of RainSurface, after PrepareRainOcclusion this frame and until the next.
  const RainCeilings& RainCeilingMap();
}

#endif
