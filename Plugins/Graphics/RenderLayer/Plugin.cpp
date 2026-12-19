// Base plugin: one graphics interface for effect plugins, the same on every renderer (RenderLayerApi.h).
// It is ReShade's API layer (ThirdParty/reshade, compiled in: its per-API reshade::api implementations and its FX
// shader compiler, without its injection code or overlay), attached to the renderer in use. It draws nothing itself,
// and creates nothing on a device until a dependent registers a callback.
// - DirectX 9: LayerDX9's hooks on the game's renderer.
// RenderLayer_Active: the renderer last created is DirectX 9, DirectX 12 with RendererDX12 registered, or Vulkan with
// RendererVulkan's device able to draw effects, or OpenGL with RendererOpenGL's context.
// - DirectX 12: RenderSystemHolder::CreateRenderer (hooked) runs once the render system is chosen and started, on
//   every backend; on backend 3 (RendererDX12's) LayerDX12 registers with its world stage then, since RendererDX12
//   may load after this plugin.
// - Vulkan: on backend 5 (RendererVulkan's) LayerVulkan subscribes to RendererCore's native world callbacks
//   (RendererCore/NativeWorld.h), the same points as RendererDX12's.
// - OpenGL: on backend 4 (RendererOpenGL's) LayerOpenGL subscribes to the same native world callbacks.
// - Another renderer (Direct3D 11: reshade::api has an implementation) is attached the same way once a plugin provides
//   that renderer: a Layer<Api>.cpp and its ThirdParty/reshade sources in plugin.toml.
//   DirectX 7 has no shaders and no reshade::api implementation.
// - Shader compiles: ShaderCache.cpp (bytecode cache, programs prepared on a worker once the renderer is created).
#include "RoPlugin.h"

#include "Layer.h"

#include "Render/DeviceContext/DCSurface.h"

namespace {
  using renderlayer::kName;
  constexpr int kBackendDX12 = 3;  // RendererDX12's render system
  constexpr int kBackendOpenGL = 4;  // RendererOpenGL's (RendererCoreApi.h BackendOpenGL)
  constexpr int kBackendVulkan = 5;  // RendererVulkan's (RendererCoreApi.h BackendVulkan)

  const RoHostApi* g_host;
  CRenderer* (RenderSystemHolder::*g_createRenderer)();
  bool g_dx12Tried;
  bool g_dx12Registered;
  bool g_vulkanTried;
  bool g_vulkanRegistered;
  bool g_openglTried;
  bool g_openglRegistered;
  int g_backend;  // of the renderer last created

  struct HolderHook : RenderSystemHolder {
    CRenderer* CreateRendererDetour() {
      g_backend = this->Backend();
      if (!g_dx12Tried && g_backend == kBackendDX12) {
        g_dx12Tried = true;
        g_dx12Registered = renderlayer::RegisterLayerDX12(g_host);
        g_host->Log("%s: %s", kName,
                    g_dx12Registered ? "registered with RendererDX12" : "DirectX 12 needs RendererDX12 1.6.0's world stage, not found");
      }
      if (!g_vulkanTried && g_backend == kBackendVulkan) {
        g_vulkanTried = true;
        g_vulkanRegistered = renderlayer::RegisterLayerVulkan(g_host);
        g_host->Log("%s: %s", kName,
                    g_vulkanRegistered ? "registered with RendererCore's native world" : "Vulkan needs RendererCore 4.1.0's native world, not found");
      }
      if (!g_openglTried && g_backend == kBackendOpenGL) {
        g_openglTried = true;
        g_openglRegistered = renderlayer::RegisterLayerOpenGL(g_host);
        g_host->Log("%s: %s", kName,
                    g_openglRegistered ? "registered with RendererCore's native world" : "OpenGL needs RendererCore 4.1.0's native world, not found");
      }
      CRenderer* renderer = (this->*g_createRenderer)();
      if (renderlayer::Active())
        renderlayer::WarmFor(g_backend == RENDER_BACKEND_DX9 ? reshade::api::device_api::d3d9
                             : g_backend == kBackendVulkan  ? reshade::api::device_api::vulkan
                             : g_backend == kBackendOpenGL  ? reshade::api::device_api::opengl
                                                            : reshade::api::device_api::d3d12);
      return renderer;
    }
  };
}

bool renderlayer::Active() {
  return g_backend == RENDER_BACKEND_DX9 || (g_backend == kBackendDX12 && g_dx12Registered) ||
         (g_backend == kBackendVulkan && g_vulkanRegistered && renderlayer::ActiveVulkan()) ||
         (g_backend == kBackendOpenGL && g_openglRegistered && renderlayer::ActiveOpenGL());
}

RO_PLUGIN_EXPORT bool RoPlugin_Init(const RoHostApi* host) {
  g_host = host;
  return renderlayer::InstallShaderCache(host) && renderlayer::InstallLayerDX9(host) &&
         ro::Hook(host, &RenderSystemHolder::CreateRenderer, &HolderHook::CreateRendererDetour, g_createRenderer, kName);
}
