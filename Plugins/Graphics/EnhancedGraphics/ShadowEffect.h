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
#ifndef RAGEXE_PLUGIN_ENHANCEDGRAPHICS_SHADOWEFFECT_H
#define RAGEXE_PLUGIN_ENHANCEDGRAPHICS_SHADOWEFFECT_H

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

  struct ShadowCasters {
    // The map: uploaded to the GPU again only when `fixedRevision` changes. Texture coordinates repeat.
    std::vector<ShadowVertex> fixed;
    std::vector<ShadowBatch> fixedBatches;
    unsigned fixedRevision = 0;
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
    float softness;         // penumbra scale; 1 is natural
  };

  // RenderLayerStage_Opaque, with this frame's readable depth requested: draws the shadows onto frame.target. False
  // when the device cannot (no readable depth buffer, or the passes failed; logged): nothing was drawn.
  bool DrawShadows(const RenderLayerFrame& frame, const ShadowView& view, const ShadowCasters& casters);
  // RenderLayerStage_Alpha, after DrawShadows drew this frame: darkens the sprites' pixels the sun does not reach
  // through the map and its models.
  void DrawSpriteShadows(const RenderLayerFrame& frame, const ShadowView& view, const ShadowCasters& casters);
  // Destroys what the passes created on `device`.
  void ReleaseShadowEffect(reshade::api::device* device);
}

#endif
