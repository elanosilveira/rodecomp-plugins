#include "WorldFrame.h"

#include "FrameState.h"
#include "Post.h"
#include "Precipitation.h"
#include "Settings.h"
#include "Shadows.h"

#include "RenderLayerApi.h"

#include "RoPlugin.h"

#include "Contents/Camera/Camera.h"
#include "Render/DeviceContext/DCSurface.h"

namespace enhanced {
  namespace {
    constexpr int kBackendDX12 = 3;  // RendererDX12's render system

    RenderSystemHolder* (*g_holder)();
    void (CView::*g_render)();
    bool g_inWorld;
    bool g_dx12Tried;

    int Backend() {
      return g_holder()->Backend();
    }

    // RendererDX12 may load after this plugin: its world callback is registered on the first DirectX 12 world frame.
    void RegisterDX12Once() {
      if (g_dx12Tried) return;
      g_dx12Tried = true;
      g_host->Log("%s: %s", kName, InstallPostDX12() ? "post-processing registered with RendererDX12" : "post-processing on DirectX 12 needs RendererDX12 1.3.0 or later");
    }

    struct ViewHook : CView {
      void RenderDetour() {
        const int backend = Backend();
        g_inWorld = backend == RENDER_BACKEND_DX9 || backend == kBackendDX12;
        // Read each frame: the panel turns effects on and off while the game runs.
        const bool post = g_inWorld && g_settings.PostProcessing();
        if (post) {
          MeasureFrame(*this);
          if (backend == kBackendDX12) RegisterDX12Once();
        }
        // The shadows draw through RenderLayer, on both.
        const bool shadows = g_inWorld && RenderLayer_Active();
        if (shadows) BeginShadowFrame();
        (this->*g_render)();
        if (shadows) FinishShadowFrame(*this);
        if (g_inWorld) DrawPrecipitation(*this);
        g_frame.pending = post;
        // The tilt-shift reads the world's depth in the Direct3D 9 post-processing pass.
        if (post && g_settings.tiltShift > 0.0f) RenderLayer_RequestDepth();
        g_inWorld = false;
      }
    };
  }

  bool InWorldRender() {
    return g_inWorld;
  }

  bool ShadowBackend() {
    return RenderLayer_Active();
  }

  bool InstallWorldFrame(const RoHostApi* host) {
    // The exe's GetRenderSystemHolder: the header's inline copy would have its own empty static in this DLL.
    g_holder = reinterpret_cast<RenderSystemHolder* (*)()>(host->Resolve("?GetRenderSystemHolder@@YAPAURenderSystemHolder@@XZ"));
    if (!g_holder) {
      host->Log("%s: GetRenderSystemHolder not found", kName);
      return false;
    }
    return ro::HookVirtual<&CView::Render>(host, &ViewHook::RenderDetour, g_render, kName);
  }
}
