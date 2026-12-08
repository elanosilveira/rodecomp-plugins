// The map's water: continuous waves on every renderer, and on DirectX 9 and 12 a water pass (WaterEffect.h, through
// RenderLayer) that draws the game's water quads with depth, refraction, reflections and shore foam, keeping the
// game's water texture.
// Setting: water (0 keeps the game's water).
#ifndef RAGEXE_PLUGIN_ENHANCEDGRAPHICS_WATER_H
#define RAGEXE_PLUGIN_ENHANCEDGRAPHICS_WATER_H

struct RoHostApi;
class CRenderer;
struct RenderCommand;

namespace enhanced {
  // Hooks GroundGeometry::UpdateWater and DrawWaterCell (the waves and the quads) and registers with RenderLayer's
  // draw callbacks (drawing them).
  bool InstallWater(const RoHostApi* host);
  // Called by the shared CRenderer::Submit hook, before the original, for world draws.
  void OnWaterSubmit(CRenderer& renderer, RenderCommand* command, int flags);
  // This frame has water for the pass, which on DirectX 9 needs the world's readable depth buffer bound while the
  // renderer draws its queues.
  bool WaterPending();
}

#endif
