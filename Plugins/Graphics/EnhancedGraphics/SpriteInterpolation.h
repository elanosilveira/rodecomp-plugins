// Smooth sprite animation: monsters, NPCs and players are drawn with generated in-between images between the frames
// of their animation, so a 4-frame walk moves in 16 steps (SpriteMorph.h makes the images).
#ifndef RAGEXE_PLUGIN_ENHANCEDGRAPHICS_SPRITEINTERPOLATION_H
#define RAGEXE_PLUGIN_ENHANCEDGRAPHICS_SPRITEINTERPOLATION_H

struct RoHostApi;

namespace enhanced {
  // Hooks CRenderObject::DrawSprite (single-sprite actors), SpriteLayerRenderer::Render and DrawLayer (players' body,
  // head and equipment layers, one step for all) and CSprRes::Unload (forgets a sprite being freed).
  bool InstallSpriteInterpolation(const RoHostApi* host);
  // The map is being unloaded: the game is about to free unused sprites.
  void ForgetSpriteInterpolation();
}

#endif
