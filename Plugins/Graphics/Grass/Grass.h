// Grass.cpp publishes visible terrain chunks for GrassWorld.cpp to draw before the sprites.
#ifndef RAGEXE_PLUGIN_GRASS_GRASS_H
#define RAGEXE_PLUGIN_GRASS_GRASS_H

#include "RenderLayerApi.h"

#include <cstddef>
#include <cstdint>
#include <memory>
#include <vector>

struct RoHostApi;
class GroundGeometry;

namespace grass {
  constexpr const char* kName = "Grass";
  extern const RoHostApi* g_host;


  struct Settings {
    int amount;    // 0..100
    bool flowers, thin;
    int distance;  // World: ground cells around the camera's target the tufts reach
    bool shown = true;  // GameControl: hide the grass for this session
    int diagnostic = 0;
    bool profile = false;  // GRASS_PROFILE=1: game-thread time and chunk cache counters
  };
  extern Settings g_settings;
  // Drop the world blades kept so far: they are rebuilt with the current amount and flowers. Game thread.
  void RebuildGrass();


  // The steps' hold on the blades in a grid over the ground around them (128 x 128, RGBA bytes: the push along x and z
  // halved and the share of the height left, each as 128 + a signed byte -127..127).
  struct TrampleGrid {
    static constexpr int kSide = 128;
    float originX = 0.0f, originZ = 0.0f;  // the world at texel (0, 0)'s outer corner
    float cell = 0.5f;                     // world units a texel's side
    std::shared_ptr<const std::vector<std::uint8_t>> texels;  // null: no step holds anything
    unsigned revision = 0;                 // changes only when texels or the grid's place change
  };

  // A world tuft: three crossed curved cards, each a picture of many soft feathery blades (GrassWorld.cpp),
  // two vertical segments (twelve corners) per card, kTuftVertices corners drawn per tuft. A chunk keeps one
  // BladeVertex per tuft (its root on the ground and its look); the render side expands it to the corners, the vertex
  // shader places each corner. BGRA bytes: RGB555 low, height, RGB555 high with flower flag in bit 7,
  // and coverage in the high two alpha bits above the DX9 corner index. Thinning keys are separate.
  constexpr float kTuftStep = 0.92f;   // a tuft or none every kTuftStep units each way
  constexpr float kTallest = 5.6f;     // world units
  constexpr float kBladeMargin = 4.0f;  // XZ expansion from root bounds to card bounds
  constexpr std::uint32_t kTuftVertices = 36;
  struct BladeVertex {
    float x, y, z;
    std::uint32_t look;
    std::uint32_t slope;  // X and Z gradients in the low two bytes
  };

  // Thin draws a stable prefix of each chunk, independent of camera distance.
  // Smaller spatial batches keep off-screen tufts out of the vertex and foot passes.
  constexpr int kChunkCells = 4;
  struct GrassChunk {
    std::uint64_t serial = 0;           // unique per built chunk for the plugin's life (kept by the cache's reuse)
    float box[6] = {};                  // lowest x, y, z; highest x, y, z (blades included)
    std::vector<float> keys;            // per tuft, ascending
    std::vector<BladeVertex> vertices;  // one per tuft, in keys' order
  };

  constexpr float kEdgeReach = 35.0f;  // full geometry and soft tips through this distance
  struct ChunkDraw {
    std::uint32_t chunk;     // index in GrassFrame::resident
    std::uint32_t tufts;  // stable prefix selected by density
    bool distant;
  };

  // One frame's inputs, as the render callbacks read them.
  struct GrassFrame {
    bool valid = false;
    int diagnostic = 0;
    float fromWorld[12];    // world -> view, row vectors (4 x 3): the game's view matrix
    float f0, f1, cx, cy;   // the game's projection: view x, y per z -> game pixels; the screen's centre
    float nearZ, farScale;  // depth d -> view z: nearZ / (1 - d / farScale)
    int gameWidth, gameHeight;  // the game's picture in pixels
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
    // World: every chunk kept, in view or not (a new vector only when that changes), and the chunks in view, the
    // farthest first. The depth-writing core draws in reverse order, then near edges blend back to front.
    std::shared_ptr<const std::vector<std::shared_ptr<const GrassChunk>>> resident;
    unsigned residentRevision = 0;
    std::vector<ChunkDraw> draws;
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


  void DrawGrassWorld(const RenderLayerFrame& frame, const GrassFrame& in);
  void ReleaseGrassWorld(reshade::api::device* device);
  void PrepareGrassWorld();
}

#endif
