// The 3D world of the current frame on a supported renderer (DirectX 9, or DirectX 12 through RendererDX12):
// CView::Render is hooked to scope it. World features act only inside it, so the login screen, character previews
// and the DirectX 7 renderer keep the game's look.
#ifndef RAGEXE_PLUGIN_ENHANCEDGRAPHICS_WORLDFRAME_H
#define RAGEXE_PLUGIN_ENHANCEDGRAPHICS_WORLDFRAME_H

struct RoHostApi;

namespace enhanced {
  // True only while CView::Render draws the world on DirectX 9 or 12.
  bool InWorldRender();
  // The active renderer is one RenderLayer draws on (DirectX 9, or 12 with RendererDX12): the real-time shadows' ones.
  bool ShadowBackend();
  // Hooks CView::Render; postProcessing: measure the frame and hand it to the post-processing passes.
  bool InstallWorldFrame(const RoHostApi* host);
}

#endif
