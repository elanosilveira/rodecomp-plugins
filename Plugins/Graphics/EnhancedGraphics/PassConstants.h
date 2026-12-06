// The shader constants of each pass (float4 k[11], c0-c10 on Direct3D 9, root constants on Direct3D 12):
//   k[0] 1/width, 1/height, width, height of the pass's render target
//   k[1] sharpen, diffusion, unused, vignette
//   k[2] gray, seconds, tilt-shift, view depth of the tilt-shift's focus (its unit of distance)
//   k[3] fog colour rgb, fog amount
//   k[4] sampling step (u, v) (the source's texel), bloom scatter (merge passes), ground depth coefficient u
//   k[5], k[6] w: ground depth coefficient v, ground depth constant
//   k[8] sun position (u, v), light shafts, depth buffer decode: offset
//   k[9] player centre (u, v), radius in screen heights, depth buffer decode: scale (0: no depth buffer to read, set
//        by the pass that binds one)
//   k[10] tilt-shift focus plane: view depth * dot((u, v, 1), xyz) + w = distance along the ground from it
#ifndef RAGEXE_PLUGIN_ENHANCEDGRAPHICS_PASSCONSTANTS_H
#define RAGEXE_PLUGIN_ENHANCEDGRAPHICS_PASSCONSTANTS_H

namespace enhanced {
  struct Constants {
    float k[11][4];
  };
  constexpr unsigned ConstantCount = 11;

  // Light diffusion (bloom): this many levels, the first half the screen's size, each next one half the previous.
  constexpr unsigned BloomLevels = 6;
  constexpr unsigned BloomLevelSize(unsigned size, unsigned level) {
    const unsigned scaled = (size + (2u << level) - 1) >> (level + 1);
    return scaled ? scaled : 1;
  }
  // How much of each wider level's light reaches the next one up (UE5's bloom scatter): more spreads the glow further.
  constexpr float BloomScatter = 0.7f;

  // A bloom pass: its target size and the step it samples its source with.
  void FillPassConstants(Constants& constants, unsigned width, unsigned height, float stepU, float stepV);
  // The final pass on the width x height world image, from the settings and g_frame.
  void FillFinalConstants(Constants& constants, unsigned width, unsigned height);
}

#endif
