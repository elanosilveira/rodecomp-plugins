// The post-processing passes, on every renderer RenderLayer runs on (DirectX 9 and 12), on the finished world before
// the interface is drawn: sharpening, light diffusion (bloom), a tilt-shift lens, the weather / time-of-day look and
// colour grade (two 3D colour transforms, ColorLut), vignette and the grey screen. The world callback copies the
// picture, builds the bloom levels in its own targets, then draws the final pass over the picture.
// One ReShade FX source; RenderLayer compiles it for the device and draws it. It reads the settings and the frame's
// constants (PassConstants, FrameState) each frame.
#ifndef RAGEXE_PLUGIN_ENHANCEDGRAPHICS_POSTEFFECT_H
#define RAGEXE_PLUGIN_ENHANCEDGRAPHICS_POSTEFFECT_H

namespace enhanced {
  // Registers the passes as a RenderLayer world callback, with a release callback for their resources.
  bool InstallPostEffect();
}

#endif
