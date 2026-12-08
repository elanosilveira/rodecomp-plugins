// RenderLayer's API for dependent plugins ([dependencies] RenderLayer = "^0.2.0"): one graphics interface for effects,
// the same on every renderer. An effect is ReShade FX source plus a few calls here; it names no graphics API.
// RenderLayer runs it natively on the renderer in use (ReShade's reshade::api implementation for that API) and
// compiles its shaders for that device. Each renderer is attached by one Layer<Api>.cpp here; effects need no change
// when one is added. RenderLayer draws nothing itself. A dependent also lists ReShade's headers in its plugin.toml:
//   [vendor]
//   includes = ["ThirdParty/reshade/include"]
//
// An effect:
//   1. registers a world callback (after the 3D world, before the interface) and/or a draw callback (for each command
//      the game draws in the world, in the game's order: the callback may draw it itself instead), and a release
//      callback;
//   2. in a callback, creates its program once per device (RenderLayer_CreateProgram) and its own resources through
//      frame.device;
//   3. draws: RenderLayer_BindPass, then RenderLayer_Draw. RenderLayer_CopyTarget and RenderLayer_ReadDepth give it the
//      picture so far and the world's depth.
// The renderer's own state is put back by RenderLayer after the callbacks.
#ifndef RAGEXE_PLUGIN_RENDERLAYER_RENDERLAYERAPI_H
#define RAGEXE_PLUGIN_RENDERLAYER_RENDERLAYERAPI_H

#ifdef RENDERLAYER_EXPORTS
#define RENDERLAYER_API __declspec(dllexport)
#else
#define RENDERLAYER_API __declspec(dllimport)
#endif

#include <reshade_api_device.hpp>

#include <string>

struct RenderLayerBackend;

// Where an effect draws: the world's picture as it is now.
struct RenderLayerFrame {
  reshade::api::device* device;
  reshade::api::command_list* list;       // draws recorded here land in the frame, in order
  reshade::api::resource_view target;     // the picture, as a render target
  reshade::api::resource targetResource;
  reshade::api::format format;            // of target
  unsigned width, height;
  const RenderLayerBackend* backend;      // RenderLayer's, for the functions below
  const void* backendData;
};

// One command the game is about to draw in the world.
struct RenderLayerDraw {
  const RenderLayerFrame* frame;
  const void* command;                     // its RenderCommand (Render/Primitives/RenderPrimitive.h)
  reshade::api::resource_view texture;     // the texture it is drawn with, as a shader resource; 0 for none
  // The previous command was drawn by this same callback and nothing was drawn since: a copy of the picture it took
  // (RenderLayer_CopyTarget) is still current.
  bool continued;
  // Moreover what it bound (RenderLayer_BindPass) is still bound: it may draw again right away. Never on Direct3D 9,
  // where the game's state is put back after every callback.
  bool bound;
  // The game's alpha test for this command, in 0..255 alpha (inclusive; min > max: nothing passes): pipelines have
  // none, so a callback that draws the command clips to it, or a command the game draws in two passes is drawn twice.
  float alphaMin, alphaMax;
};

// Runs once per frame when the world is finished, in registration order.
using RenderLayerWorldCallback = void (*)(const RenderLayerFrame& frame, void* user);
// Runs for each command the game draws in the world, in registration order, until one returns true: that one drew the
// command itself and the game's draw is skipped. False: it recorded nothing.
using RenderLayerDrawCallback = bool (*)(const RenderLayerDraw& draw, void* user);
using RenderLayerDrawFilter = bool (*)(const void* command, void* user);
// Runs before `device` goes away: destroy everything created on it (programs included).
using RenderLayerReleaseCallback = void (*)(reshade::api::device* device, void* user);

// A null callback or a (callback, user) pair already added returns false.
RENDERLAYER_API bool RenderLayer_AddWorldCallback(RenderLayerWorldCallback callback, void* user);
RENDERLAYER_API void RenderLayer_RemoveWorldCallback(RenderLayerWorldCallback callback, void* user);
RENDERLAYER_API bool RenderLayer_AddDrawCallback(RenderLayerDrawCallback callback, void* user, RenderLayerDrawFilter filter = nullptr);
RENDERLAYER_API void RenderLayer_RemoveDrawCallback(RenderLayerDrawCallback callback, void* user);
RENDERLAYER_API bool RenderLayer_AddReleaseCallback(RenderLayerReleaseCallback callback, void* user);
RENDERLAYER_API void RenderLayer_RemoveReleaseCallback(RenderLayerReleaseCallback callback, void* user);

// An effect's shaders and their states, from ReShade FX source with one technique: each of its passes gives a
// pipeline (its VertexShader, PixelShader, blend states and PrimitiveTopology; never a depth buffer, no culling) that
// draws onto a target of `targetFormat`, from vertices laid out as `inputs` (vertex buffer 0). Pixel shaders get the
// pixel position as SV_Position; colour vertex inputs (b8g8r8a8_unorm) use TEXCOORD semantics, as COLOR is reserved
// for shader outputs. Textures declared without a semantic are the effect's, bound by name; Format = R32F for depth.
// The preprocessor defines RENDERLAYER_PIXEL_OFFSET: what to add to SV_Position.xy for the pixel centre (0.5 on Direct3D 9,
// 0 elsewhere); and a vertex shader that places game vertices given in Direct3D 9 screen pixels maps x to clip space as
// (x + 0.5) * 2 / width - 1 on every device (RenderLayer shifts it back on Direct3D 9).
// Null with the compiler's or the device's messages in `errors`.
struct RenderLayerProgram;
RENDERLAYER_API RenderLayerProgram* RenderLayer_CreateProgram(reshade::api::device* device, reshade::api::format targetFormat,
                                                              const char* source, const reshade::api::input_element* inputs,
                                                              unsigned inputCount, std::string& errors);
RENDERLAYER_API void RenderLayer_DestroyProgram(RenderLayerProgram* program);
// The program's uniforms are one block of RenderLayer_UniformSize bytes: RenderLayer_Uniform gives where the uniform
// `name` starts in it (-1 when there is none). The layout differs between devices: always ask.
RENDERLAYER_API unsigned RenderLayer_UniformSize(const RenderLayerProgram* program);
RENDERLAYER_API int RenderLayer_Uniform(const RenderLayerProgram* program, const char* name);
// The index of the texture `name` in the `textures` arrays below; -1 when there is none.
RENDERLAYER_API int RenderLayer_Texture(const RenderLayerProgram* program, const char* name);

// Draws with pass `pass` from now on: its pipeline, frame.target (no depth buffer) and a viewport covering it, the
// uniforms (RenderLayer_UniformSize bytes) and the textures (one shader resource view per texture index).
RENDERLAYER_API void RenderLayer_BindPass(const RenderLayerProgram* program, const RenderLayerFrame& frame, unsigned pass,
                                          const void* uniforms, const reshade::api::resource_view* textures);
// Changes the bound pass's textures only.
RENDERLAYER_API void RenderLayer_BindTextures(const RenderLayerProgram* program, const RenderLayerFrame& frame, unsigned pass,
                                              const reshade::api::resource_view* textures);
// Draws `vertexCount` vertices of `stride` bytes with the bound pass; RenderLayer uploads them.
RENDERLAYER_API bool RenderLayer_Draw(const RenderLayerFrame& frame, const void* vertices, unsigned vertexCount, unsigned stride);

// Copies the picture so far into `destination`: a texture the size and format of the target, created with
// copy_dest | shader_resource usage and kept in the shader_resource state.
RENDERLAYER_API bool RenderLayer_CopyTarget(const RenderLayerFrame& frame, reshade::api::resource destination);
// The world's depth buffer as a shader resource for this callback (its red channel: 0 near, 1 far, as the game's
// renderer writes it), or 0 when the renderer has none that can be read. While it is read it is not bound as a depth
// buffer: RenderLayer_BindPass draws without one.
RENDERLAYER_API reshade::api::resource_view RenderLayer_ReadDepth(const RenderLayerFrame& frame);

#endif
