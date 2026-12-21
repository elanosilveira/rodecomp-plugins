// Shadow mapping on every renderer RenderLayer runs on (DirectX 9 and 12), as shipped engines do it (a depth map
// rendered from the sun, compared per pixel with percentage-closer soft shadows):
//   1. the world's depth buffer is readable (RenderLayer_RequestDepth), so the world's pixels can be placed back in the
//      world;
//   2. the casters (the map's terrain and models, and this frame's sprites) are drawn from the sun into a depth map
//      that follows the camera and moves in whole texels, so shadow edges do not shimmer;
//   3. one full-screen pass darkens the world's pixels the sun does not reach: a blocker search, a penumbra that widens
//      with the distance to the caster (contact hardening), and a Vogel-disc filter;
//   4. the sprites are drawn after that pass, so they are darkened one by one: each is placed in the world as a card,
//      and compared with the depth map as it was before the sprites were drawn into it (a sprite never shades itself);
//      the stencil lets each pixel be darkened once however many sprites cover it.
// One ReShade FX source; RenderLayer compiles it for the device and draws it. Independent of the game: it takes plain
// vertices, game textures and matrices.
#ifndef RAGEXE_PLUGIN_GRAPHICSCORE_SHADOWEFFECT_H
#define RAGEXE_PLUGIN_GRAPHICSCORE_SHADOWEFFECT_H

#include "RenderLayerApi.h"

#include <vector>

namespace enhanced {
  struct ShadowVertex {
    float x, y, z;  // world
    float u, v;
  };

  // `count` vertices from `first`, a triangle list. texture (a CTexture*): its alpha cuts the caster out (sprites,
  // foliage); null: solid.
  struct ShadowBatch {
    const void* texture;
    unsigned first, count;
  };

  // A sprite as it was drawn (screen position, depth, rhw, texture coordinates), with where that corner is in the
  // world. Triangle lists, like the casters.
  struct ShadowReceiverVertex {
    float x, y, z, rhw;
    float u, v;
    float worldX, worldY, worldZ;
  };

  // The map: immutable while a published frame holds it, and uploaded to the GPU when its revision changes.
  // Its batch textures repeat; which batches to draw depends on the frame's view.
  struct ShadowGeometry {
    unsigned revision = 0;
    std::vector<ShadowVertex> vertices;
  };

  struct ShadowCasters {
    // This frame's sprites; their texture coordinates are clamped.
    std::vector<ShadowVertex> moving;
    std::vector<ShadowBatch> movingBatches;
    // This frame's sprites as receivers; the batches' textures cut them out.
    std::vector<ShadowReceiverVertex> receivers;
    std::vector<ShadowBatch> receiverBatches;
  };

  // The camera the world was drawn with, as the game projects (CRenderer::Project):
  //   view = world * `view` (12 floats, rotation then translation), depth = view z,
  //   screen x = view x * numerator / depth * scaleX + centerX (y alike), device z = (depth - offset) * 1.0067114 * numerator / depth.
  struct ShadowView {
    float view[12];
    float scaleX, scaleY, centerX, centerY;
    float numerator, offset;
    float towardsLight[3];  // unit, world
    float focus[3];         // world point the depth map is centred on
    float radius;           // world half-size of the area that receives shadows
    float opacity;          // 0..1
    float shade[3];         // ambient light left when the direct light is blocked
    float contact;          // reduce receiver bias on faces toward the light
    float softness;         // penumbra scale; 1 is natural
    float normalRadius;     // terrain receiver normal footprint, zero without SmoothTerrain
  };

  // RenderLayerStage_Opaque, with this frame's readable depth requested: draws the shadows onto frame.target. False
  // when the device cannot (no readable depth buffer, or the passes failed; logged): nothing was drawn.
  bool DrawShadows(const RenderLayerFrame& frame, const ShadowView& view, const ShadowCasters& casters,
                   const ShadowGeometry& fixed, const std::vector<ShadowBatch>& fixedBatches);
  // RenderLayerStage_Alpha, after DrawShadows drew this frame: darkens the sprites' pixels the sun does not reach
  // through the map and its models.
  void DrawSpriteShadows(const RenderLayerFrame& frame, const ShadowView& view, const ShadowCasters& casters);
  // Destroys what the passes created on `device`.
  void ReleaseShadowEffect(reshade::api::device* device);
  // Has RenderLayer compile the passes' shaders ahead of their first draw (plugin start).
  // ShadowQuality: 0 High (as before), 1 Medium, 2 Low. Before PrepareShadowEffect.
  void SetShadowQuality(int quality);
  void PrepareShadowEffect();
}

#endif
