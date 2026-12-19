// Grass: blades grown out of the green ground of fields and towns. Two ways to draw them, both after the opaque world
// and before the characters:
//   - World (GrassWorld.cpp): real blades standing on the map's ground, generated once per chunk of ground cells from
//     the map's own data and kept on the GPU while the camera stays near; each frame draws only the chunks in view,
//     swayed by the wind in the vertex shader.
//   - Screen (GrassEffect.cpp): the original screen passes, for when the world blades cannot be drawn.
// Grass.cpp gathers what they need on the game's thread each frame and publishes it.
#ifndef RAGEXE_PLUGIN_GRASS_GRASS_H
#define RAGEXE_PLUGIN_GRASS_GRASS_H

#include "RenderLayerApi.h"

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <vector>

struct RoHostApi;
class GroundGeometry;

namespace grass {
  constexpr const char* kName = "Grass";
  extern const RoHostApi* g_host;

  enum class Mode { World, Screen };

  struct Settings {
    int amount;    // 0..100
    bool flowers, thin;
    Mode mode;
    int distance;  // World: ground cells around the camera's target the tufts reach
    bool shown = true;  // GameControl: hide the grass for this session
    bool profile = false;  // GRASS_PROFILE=1: game-thread time and chunk cache counters
  };
  extern Settings g_settings;
  // Drop the world blades kept so far: they are rebuilt with the current amount and flowers. Game thread.
  void RebuildGrass();

  // Set by the render side when the world blades cannot be drawn on this device: Screen from then on.
  extern std::atomic<bool> g_worldFailed;

  // The steps' hold on the blades in a grid over the ground around them (128 x 128, RGBA bytes: the push along x and z
  // halved and the share of the height left, each as 128 + a signed byte -127..127).
  struct TrampleGrid {
    static constexpr int kSide = 128;
    float originX = 0.0f, originZ = 0.0f;  // the world at texel (0, 0)'s outer corner
    float cell = 0.5f;                     // world units a texel's side
    std::shared_ptr<const std::vector<std::uint8_t>> texels;  // null: no step holds anything
    unsigned revision = 0;                 // changes only when texels or the grid's place change
  };

  // Each ground cell's lowest and highest y (two floats a cell, row by row; lowest > highest: no ground), at most
  // 256 cells a side about the camera.
  struct CellGrid {
    float originX = 0.0f, originZ = 0.0f, side = 0.0f;
    int width = 0, height = 0;
    std::vector<float> span;
    unsigned revision = 0;
  };

  // A world tuft: three crossed cards, each a picture of many thin blades (GrassWorld.cpp), six corners a card,
  // kTuftVertices corners drawn per tuft. A chunk keeps one BladeVertex per tuft (its root on the ground and its look);
  // the render side expands it to the corners, the vertex shader places each corner and reads the ground's colour
  // under the root from the picture, as the screen passes do.
  // look = flower << 16 | tall << 8 | key (the high byte zero; the corner 0-17 comes from the expansion);
  // flower 255 on a tuft with flowers; tall its height, 255 being kTallest units; key its thinning key (0-1 as 0-255). The rest (thinning, colour, lean) the shader
  // derives from the root's spot with hashes.
  constexpr float kTuftStep = 0.8f;    // a tuft or none every kTuftStep units each way
  constexpr float kTallest = 5.2f;     // world units
  constexpr std::uint32_t kTuftVertices = 18;
  struct BladeVertex {
    float x, y, z;
    std::uint32_t look;
  };

  // Thin draws a stable prefix of each chunk, independent of camera distance.
  constexpr int kChunkCells = 8;
  struct GrassChunk {
    std::uint64_t serial = 0;           // unique per built chunk for the plugin's life (kept by the cache's reuse)
    float box[6] = {};                  // lowest x, y, z; highest x, y, z (blades included)
    std::vector<float> keys;            // per tuft, ascending
    std::vector<BladeVertex> vertices;  // one per tuft, in keys' order
  };

  struct ChunkDraw {
    std::uint32_t chunk;     // index in GrassFrame::resident
    std::uint32_t vertices;  // the first expanded vertices drawn: tufts * kTuftVertices
  };

  // One frame's inputs, as the render callbacks read them.
  struct GrassFrame {
    bool valid = false;
    bool world = false;     // World blades; else the screen passes
    float toWorld[12];      // view -> world, row vectors (4 x 3)
    float fromWorld[12];    // world -> view, row vectors (4 x 3): the game's view matrix
    float f0, f1, cx, cy;   // the game's projection: view x, y per z -> game pixels; the screen's centre
    float nearZ, farScale;  // depth d -> view z: nearZ / (1 - d / farScale)
    int gameWidth, gameHeight;  // the game's picture in pixels
    float amount;           // 0..0.65: the share of spots with a blade
    float flowers;          // the share of blades that can be flowers (0: none)
    int palette;            // the flowers' colours
    float wind[2];          // the shared wind's way times its strength (0: none)
    float waterTop;         // no blades below it (up is -y)
    float time;             // seconds within the hour
    float keep;             // World: 1, or less with Thin
    float target[2];        // World: the camera's target (x, z), the field's thinning centre
    float reach;            // World: no tufts past it from the target (world units)
    bool thin;
    TrampleGrid trample;
    std::shared_ptr<const CellGrid> cells;
    // World: every chunk kept, in view or not (a new vector only when that changes), and the chunks in view, the
    // farthest first (the blades write no depth: drawn back to front). Screen: draws empty when no green ground is in
    // view, and the passes are skipped.
    std::shared_ptr<const std::vector<std::shared_ptr<const GrassChunk>>> resident;
    unsigned residentRevision = 0;
    std::vector<ChunkDraw> draws;
    bool inView = true;  // Screen: some green ground may be in view
  };

  // GrassMap.cpp, on the game's thread: which chunks of the current map's ground are green (from its own textures);
  // their blades are built off the game's thread from a snapshot of the map and cached.
  void GrassMapUse(const GroundGeometry* ground, float waterTop);  // null: forget the map (queued and in-flight dropped)
  int GrassMapAcross();
  int GrassMapDown();
  // The chunk's box (its ground, the blades' room above it); false: no green ground in it.
  bool GrassMapChunk(int column, int row, float box[6]);
  // Non-blocking. True: `out` is the chunk (null: no blades). False: queued or being built; asking again updates its
  // priority (lower sooner). `flowers`: the share of blades that can be flowers; `amount`: 0..100 percent.
  bool GrassMapFetch(int column, int row, float flowers, int amount, float priority, std::shared_ptr<const GrassChunk>& out);
  // Around one frame's fetches: a queued (not started) request not asked for again in between is dropped.
  void GrassMapPrefetchBegin();
  void GrassMapPrefetchEnd();
  struct GrassCacheStats {
    std::uint64_t hits, misses, diskHits, built, dropped;
    std::size_t memoryBytes, queued, inFlight;
  };
  GrassCacheStats GrassMapStats();
  void GrassMapShutdown();  // joins the workers; game thread

  bool InstallGrass(const RoHostApi* host);

  void DrawGrass(const RenderLayerFrame& frame, const GrassFrame& in);
  void ReleaseGrassEffect(reshade::api::device* device);
  void PrepareGrassEffect();

  void DrawGrassWorld(const RenderLayerFrame& frame, const GrassFrame& in);
  void ReleaseGrassWorld(reshade::api::device* device);
  void PrepareGrassWorld();
}

#endif
