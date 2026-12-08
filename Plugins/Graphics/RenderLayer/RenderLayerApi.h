// RenderLayer's API for dependent plugins ([dependencies] RenderLayer = "^0.1.0"): one graphics interface for effects,
// the same on every renderer. An effect is written once against reshade::api (ReShade's device, command list,
// pipelines and resources) with its shaders in ReShade FX, and names no graphics API: RenderLayer runs it natively on
// the renderer in use and compiles its shaders for that device. Each renderer is attached by one Layer<Api>.cpp
// here; effects need no change when one is added. RenderLayer draws nothing itself. A dependent also lists ReShade's
// headers in its plugin.toml:
//   [vendor]
//   includes = ["ThirdParty/reshade/include"]
#ifndef RAGEXE_PLUGIN_RENDERLAYER_RENDERLAYERAPI_H
#define RAGEXE_PLUGIN_RENDERLAYER_RENDERLAYERAPI_H

#ifdef RENDERLAYER_EXPORTS
#define RENDERLAYER_API __declspec(dllexport)
#else
#define RENDERLAYER_API __declspec(dllimport)
#endif

#include <reshade_api_device.hpp>

#include <string>

// The world stage of a frame: the 3D world is drawn, the interface is not yet.
struct RenderLayerFrame {
  reshade::api::device* device;
  reshade::api::command_list* list;  // draws recorded here land in the frame, in order
  reshade::api::resource_view target;  // the picture so far, as a render target
  reshade::api::format format;         // of target
  unsigned width, height;
};

// Runs once per frame at the world stage, in registration order. On return the callback may leave any state it set:
// RenderLayer puts the renderer's own back (Direct3D 9: a full state block around all callbacks). `target` must be
// left a render target. Objects created on frame.device are the callback's to destroy, in a release callback.
using RenderLayerWorldCallback = void (*)(const RenderLayerFrame& frame, void* user);
// Runs before `device` goes away (the game closes its Direct3D 9 device, RendererDX12 hands out another): destroy
// everything created on it.
using RenderLayerReleaseCallback = void (*)(reshade::api::device* device, void* user);

// A null callback or a (callback, user) pair already added returns false.
RENDERLAYER_API bool RenderLayer_AddWorldCallback(RenderLayerWorldCallback callback, void* user);
RENDERLAYER_API void RenderLayer_RemoveWorldCallback(RenderLayerWorldCallback callback, void* user);
RENDERLAYER_API bool RenderLayer_AddReleaseCallback(RenderLayerReleaseCallback callback, void* user);
RENDERLAYER_API void RenderLayer_RemoveReleaseCallback(RenderLayerReleaseCallback callback, void* user);

// Compiles ReShade FX source (one source for every renderer) to the shader code `device` takes, as ReShade does:
// Direct3D bytecode (shader model 3 on Direct3D 9, 4 and 4.1 on 10, 5 on 11 and 12), GLSL on OpenGL, SPIR-V on
// Vulkan. code[i] is the function entryPoints[i], to give to device->create_pipeline as it is. False with the
// compiler's messages in `errors`.
// One thing differs on Direct3D 9, where the generated code follows ReShade's conventions: uniforms are float
// registers from c0 (push_constants), and a vertex shader with an SV_Position output expects (-1/width, 1/height) of
// the viewport in c255.
RENDERLAYER_API bool RenderLayer_CompileFx(reshade::api::device* device, const char* source,
                                           const char* const* entryPoints, unsigned count, std::string* code,
                                           std::string& errors);

#endif
