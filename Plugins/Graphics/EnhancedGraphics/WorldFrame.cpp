#include "WorldFrame.h"

#include "FrameState.h"
#include "Post.h"
#include "Precipitation.h"
#include "Settings.h"
#include "Shadows.h"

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
        // The shadow passes are Direct3D 9: the DirectX 12 renderer keeps the game's shadows.
        const bool shadows = g_inWorld && backend == RENDER_BACKEND_DX9;
        if (shadows) BeginShadowFrame();
        (this->*g_render)();
        if (shadows) FinishShadowFrame(*this);
        if (g_inWorld) DrawPrecipitation(*this);
        g_frame.pending = post;
        g_inWorld = false;
      }
    };
  }

  bool InWorldRender() {
    return g_inWorld;
  }

  bool ShadowBackend() {
    return Backend() == RENDER_BACKEND_DX9;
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
