// What the world pass needs to know about this frame, measured from the camera in CView::Render: how far the ground is (fog), where the player is (motion blur leaves
// the followed character sharp; the tilt-shift is focused at its distance) and how grey the picture is.
#ifndef RAGEXE_PLUGIN_ENHANCEDGRAPHICS_FRAMESTATE_H
#define RAGEXE_PLUGIN_ENHANCEDGRAPHICS_FRAMESTATE_H

class CView;

namespace enhanced {
  struct FrameState {
    // dot(float3(u, v, 1), groundDepth) = 1 / view depth of the ground plane at screen (u, v).
    float groundDepth[3] = {0.0f, 0.0f, 1.0f / 300.0f};
    // The player's character: centre (u, v) and radius in screen heights; radius 0 when there is none on screen.
    float focus[3] = {};
    // View depth of what the tilt-shift is focused on: the player's character, or the camera's target without one.
    float focusDepth = 300.0f;
    // The tilt-shift's focus plane, upright through that point and across the view: for what is drawn at screen
    // (u, v) at view depth d, d * dot((u, v, 1), focusAlong.xyz) + focusAlong.w is how far along the ground it is
    // behind the plane (before it when negative). All zero when the camera looks straight down.
    float focusAlong[4] = {};
    // A depth buffer value z to a view depth: depthDecode[0] / (1 - z / depthDecode[1]) (CRenderer::Project).
    float depthDecode[2] = {};
    // 0 colour to 1 grey (Gray setting, eased with the player's death).
    float gray = 0.0f;
    // The world was drawn this frame and the post-processing passes have not run on it yet.
    bool pending = false;
  };

  extern FrameState g_frame;

  // From CView::Render, before the world is drawn (FrameMeasure.cpp).
  void MeasureFrame(const CView& view);
}

#endif
