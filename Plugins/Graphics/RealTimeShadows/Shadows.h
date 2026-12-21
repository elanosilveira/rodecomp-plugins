// Real-time shadows on every renderer RenderLayer draws on (DirectX 9 and 12): the map's ground and models and this
// frame's character and monster sprites are drawn from the map's sun into a depth map, and the world's pixels the sun
// does not reach are darkened, sprites included (ShadowEffect.h).
// This file is the game side: it gathers the casters and runs the passes at the right point of the game's frame.
// Settings: shadows (how dark, 0 keeps the game's picture) and shadowSoftness. The game's Shadow Display setting turns
// them on and off. The game's own shadows are not drawn with them: the round one under actors, and those painted on
// the ground of a map loaded while they are in use. DirectX 7 keeps the game's.
#ifndef RAGEXE_PLUGIN_REALTIMESHADOWS_SHADOWS_H
#define RAGEXE_PLUGIN_REALTIMESHADOWS_SHADOWS_H

struct RoHostApi;

class CView;
struct RenderCommand;

namespace enhanced {
  constexpr const char* kName = "RealTimeShadows";
  extern const RoHostApi* g_host;
  extern float g_opacity, g_softness, g_contact;
  extern float g_radius;
  extern bool g_verify;  // rebuild the sprite cards the plain way each frame and log differences
  // Hooks CRenderObject::DrawQuad (which sprite is being drawn) and DrawShadow (the game's round shadow) and
  // CGndRes::Lightmap (the painted ground shadows); registers with RenderLayer's stages (the shadow passes once the
  // ground and the models are drawn, the shadows on the sprites once they are) and publishes each frame's casters.
  bool InstallShadows(const RoHostApi* host);
  // From CView::Render on DirectX 9 or 12, before the world is submitted: starts gathering this frame's sprites.
  void BeginShadowFrame();
  // After the world is submitted: adds the ground and the map models published since, and readies the frame's
  // casters and camera for publication.
  void FinishShadowFrame(const CView& view, const float towards[3], float strength);
  // Called by the shared CRenderer::Submit hook, before the original, for world draws.
  void OnShadowSubmit(RenderCommand* command, int flags);
  // The map is being unloaded: discard its geometry from the frame being built.
  void ForgetShadowWorld();
}

#endif
