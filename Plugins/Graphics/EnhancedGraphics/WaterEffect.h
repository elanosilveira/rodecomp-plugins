// The water pass, on every renderer RenderLayer runs on (DirectX 9 and 12): each quad of the game's water surface is
// drawn by a pixel shader instead of as a flat translucent texture. The game's water texture stays the surface's colour
// and the source of its fine ripples. Per pixel:
//   - how deep the water is there, from the world's depth buffer: clear in the shallows, the texture's colour in the
//     deep, a soft edge at the shore;
//   - the bottom seen through it, bent by the waves (a copy of the picture so far) and darkened as water absorbs light,
//     with caustics in the shallows;
//   - moving waves (four summed directional waves, and the texture's own relief drifting two ways) that reflect the
//     sky at grazing angles and glint in the sun;
//   - foam lapping where the water meets the land.
// One ReShade FX source; RenderLayer compiles it for the device and draws it. Independent of the game: it takes plain
// vertices and numbers.
#ifndef RAGEXE_PLUGIN_ENHANCEDGRAPHICS_WATEREFFECT_H
#define RAGEXE_PLUGIN_ENHANCEDGRAPHICS_WATEREFFECT_H

#include "RenderLayerApi.h"

namespace enhanced {
  // A corner as the game draws it (screen position in pixels, depth, rhw, colours, texture coordinates), with where it
  // is in the world.
  struct WaterVertex {
    float x, y, z, rhw;
    unsigned long diffuse, specular;  // specular's alpha: the game's fog factor (255: no fog)
    float u, v;
    float worldX, worldY, worldZ;
  };

  struct WaterFrame {
    float eye[3];            // the camera, world
    float towardsLight[3];   // unit, world
    float numerator;         // view depth = numerator / rhw (CRenderer::Project)
    float depthDecode[2];    // a depth buffer value z to a view depth: [0] / (1 - z / [1])
    float seconds;
    float strength;          // 0..1: waves, reflections, foam and caustics
    float tile;              // world units one repeat of the water texture covers
    float sky[3], sun[3];    // what the surface reflects
    float fogColor[3];
    bool fog;
  };

  // Draws one game water quad (4 vertices, a triangle strip) from a RenderLayer draw callback, in place of the game's
  // draw. `frame` is read only when the run starts (!draw.continued): the picture is copied then. False when the device
  // cannot do it (nothing was recorded: the game draws its own water).
  bool DrawWaterQuad(const RenderLayerDraw& draw, const WaterFrame& frame, const WaterVertex* quad);
  // The pass cannot run on the current device (its shader or copy failed); logged once.
  bool WaterEffectFailed();
  // Destroys what the pass created on `device`.
  void ReleaseWaterEffect(reshade::api::device* device);
}

#endif
