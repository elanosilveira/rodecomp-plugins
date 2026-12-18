#include "WorldFrame.h"

#include "FrameState.h"
#include "Contents/World/World.h"
#include "Settings.h"
#include "Sun.h"
#include "WindowIntegration.h"

#include "RenderLayerApi.h"

#include "RoPlugin.h"

#include "Contents/Camera/Camera.h"
#include "Render/DeviceContext/DCSurface.h"

namespace enhanced {
  namespace {
    // The plugin renderers' render systems (RendererCoreApi.h): 3 DirectX 12, 4 OpenGL, 5 Vulkan.
    constexpr int kFirstPluginBackend = 3, kLastPluginBackend = 5;

    RenderSystemHolder* (*g_holder)();
    void (CView::*g_render)();
    bool g_inWorld;
    void (*g_weather)(const CView&);
    void (CWorld::*g_exit)();
    void (*g_cleanup[32])();
    int g_cleanupCount;

    struct WorldHook : CWorld {
      void OnExitFrameDetour() {
        if (g_shadows.forget) g_shadows.forget();
        ForgetWindows();
        for (int i = 0; i < g_cleanupCount; ++i) g_cleanup[i]();
        (this->*g_exit)();
      }
    };

    int Backend() {
      return g_holder()->Backend();
    }

    struct ViewHook : CView {
      void RenderDetour() {
        const int backend = Backend();
        g_inWorld = backend == RENDER_BACKEND_DX9 || (backend >= kFirstPluginBackend && backend <= kLastPluginBackend);
        // First: every feature below reads this frame's time of day.
        UpdateSky(g_inWorld);
        if (g_inWorld) {
          auto& s=g_settings;
          const auto now=GetTickCount64();
          const bool weather=s.weatherMix.Step(s.weather,s.weatherStrength,now);
          const bool grade=s.gradeMix.Step(s.grade,s.gradeStrength,now);
          if(grade) {
            if(s.gradeMix.progress==0) s.previousNightFade=s.visibleNightFade;
            s.visibleNightFade=s.previousNightFade+(s.gradeNightFade-s.previousNightFade)*s.gradeMix.progress;
          }
          if(weather || grade) ++g_settingsRevision;
        }
        // Read each frame: the panel turns effects on and off while the game runs.
        const bool post = g_inWorld && g_settings.PostProcessing();
        if (post || (g_inWorld && HasGrayProvider())) MeasureFrame(*this);
        const bool effects = g_inWorld && RenderLayer_Active();
        if (effects && g_shadows.begin) g_shadows.begin();
        (this->*g_render)();
        if (effects && g_shadows.finish) {
          float towards[3];
          GraphicsCore_SunTowards(towards, SkyActive() ? -0.55f : -0.34f);
          g_shadows.finish(*this, towards, SunShadowScale());
        }
        if (effects) PrepareWindows(*this);
        if (g_inWorld && g_weather) g_weather(*this);
        g_frame.pending = post || (g_inWorld && g_frame.gray > 0.0f);
        // The tilt-shift reads the world's depth in the post-processing pass (PostEffect).
        if (post && g_settings.tiltShift > 0.0f) RenderLayer_RequestDepth();
        g_inWorld = false;
      }
    };
  }

  bool GraphicsCore_RegisterCleanup(void (*forget)()) {
    if (!forget || g_cleanupCount == _countof(g_cleanup)) return false;
    g_cleanup[g_cleanupCount++] = forget;
    return true;
  }

  bool GraphicsCore_RegisterWeather(void (*draw)(const CView&)) {
    if (g_weather || !draw) return false;
    g_weather = draw;
    return true;
  }

  bool GraphicsCore_InWorldRender() {
    return g_inWorld;
  }

  ShadowCallbacks g_shadows;

  extern "C" GRAPHICSCORE_API bool GraphicsCore_RegisterShadows(const ShadowCallbacks& callbacks) {
    if (g_shadows.begin || !callbacks.begin || !callbacks.submit || !callbacks.finish || !callbacks.forget) return false;
    g_shadows = callbacks;
    return true;
  }

  bool InstallWorldFrame(const RoHostApi* host) {
    // The exe's GetRenderSystemHolder: the header's inline copy would have its own empty static in this DLL.
    g_holder = reinterpret_cast<RenderSystemHolder* (*)()>(host->Resolve("?GetRenderSystemHolder@@YAPAURenderSystemHolder@@XZ"));
    if (!g_holder) {
      host->Log("%s: GetRenderSystemHolder not found", kName);
      return false;
    }
    return ro::Hook(host, &CWorld::OnExitFrame, &WorldHook::OnExitFrameDetour, g_exit, kName) &&
           ro::HookVirtual<&CView::Render>(host, &ViewHook::RenderDetour, g_render, kName);
  }
}
