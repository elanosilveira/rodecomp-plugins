// Base plugin: one graphics interface for effect plugins, the same on every renderer (RenderLayerApi.h).
// It is ReShade's API layer (ThirdParty/reshade, compiled in: its per-API reshade::api implementations and its FX
// shader compiler, without its injection code or overlay), attached to the renderer in use. It draws nothing itself,
// and creates nothing on a device until a dependent registers a callback.
// - DirectX 9: LayerDX9's hooks on the game's renderer.
// - DirectX 12: RenderSystemHolder::CreateRenderer (hooked) runs once the render system is chosen and started, on
//   every backend; on backend 3 (RendererDX12's) LayerDX12 registers with its world stage then, since RendererDX12
//   may load after this plugin.
// - Another renderer (Direct3D 11, OpenGL, Vulkan: reshade::api has an implementation for each) is attached the
//   same way once a plugin provides that renderer: a Layer<Api>.cpp and its ThirdParty/reshade sources in plugin.toml.
//   DirectX 7 has no shaders and no reshade::api implementation.
#include "RoPlugin.h"

#include "Layer.h"

#include "Render/DeviceContext/DCSurface.h"

namespace {
  using renderlayer::kName;
  constexpr int kBackendDX12 = 3;  // RendererDX12's render system

  const RoHostApi* g_host;
  CRenderer* (RenderSystemHolder::*g_createRenderer)();
  bool g_dx12Tried;

  struct HolderHook : RenderSystemHolder {
    CRenderer* CreateRendererDetour() {
      if (!g_dx12Tried && this->Backend() == kBackendDX12) {
        g_dx12Tried = true;
        g_host->Log("%s: %s", kName,
                    renderlayer::RegisterLayerDX12(g_host) ? "registered with RendererDX12"
                                                           : "DirectX 12 needs RendererDX12's world stage, not found");
      }
      return (this->*g_createRenderer)();
    }
  };
}

RO_PLUGIN_EXPORT bool RoPlugin_Init(const RoHostApi* host) {
  g_host = host;
  return renderlayer::InstallLayerDX9(host) &&
         ro::Hook(host, &RenderSystemHolder::CreateRenderer, &HolderHook::CreateRendererDetour, g_createRenderer, kName);
}
