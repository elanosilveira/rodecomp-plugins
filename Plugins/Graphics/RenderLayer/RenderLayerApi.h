// RenderLayer's API for dependent plugins ([dependencies] RenderLayer = "^0.4.0"): one graphics interface for effects,
// the same on every renderer. An effect is ReShade FX source plus a few calls here; it names no graphics API.
// RenderLayer runs it natively on the renderer in use (ReShade's reshade::api implementation for that API) and
// compiles its shaders for that device. Each renderer is attached by one Layer<Api>.cpp here; effects need no change
// when one is added. RenderLayer draws nothing itself. A dependent also lists ReShade's headers in its plugin.toml:
//   [vendor]
//   includes = ["ThirdParty/reshade/include"]
//
// An effect:
//   1. registers a world callback (after the 3D world, before the interface), stage callbacks (at fixed points inside
//      the world: RenderLayerStage) and/or a draw callback (for each command the game draws in the world, in the
//      game's order: the callback may draw it itself instead), and a release callback;
//   2. in a callback, creates its program once per device (RenderLayer_CreateProgram) and its own resources through
//      frame.device, or RenderLayer's helpers for what differs between devices (targets, vertex buffers);
//   3. draws: RenderLayer_BindPass (or RenderLayer_BindPassTo its own target), then RenderLayer_Draw or
//      RenderLayer_DrawBuffer. RenderLayer_CopyTarget and RenderLayer_ReadDepth give it the picture so far and the
//      world's depth.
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
  // Moreover what it bound (RenderLayer_BindPass) is still bound: it may draw again right away, changing only what
  // differs (RenderLayer_BindTextures, uniforms through RenderLayer_BindPass).
  bool bound;
  // The game's alpha test for this command, in 0..255 alpha (inclusive; min > max: nothing passes): pipelines have
  // none, so a callback that draws the command clips to it, or a command the game draws in two passes is drawn twice.
  float alphaMin, alphaMax;
};

// Runs once per frame when the world is finished, in registration order.
using RenderLayerWorldCallback = void (*)(const RenderLayerFrame& frame, void* user);
// Points inside the world's drawing where stage callbacks run, the same on every renderer.
enum RenderLayerStage : unsigned {
  // The opaque world is drawn (map models, ground and the game's lightmapped extras), nothing translucent yet: no
  // sprites, water or effects.
  RenderLayerStage_Opaque = 0,
  // The alpha queues are drawn too (sprites, water); additive effects and the interface are not.
  RenderLayerStage_Alpha = 1,
};
using RenderLayerStageCallback = void (*)(const RenderLayerFrame& frame, RenderLayerStage stage, void* user);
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
RENDERLAYER_API bool RenderLayer_AddStageCallback(RenderLayerStageCallback callback, void* user);
RENDERLAYER_API void RenderLayer_RemoveStageCallback(RenderLayerStageCallback callback, void* user);

// RenderLayer draws on the renderer in use (DirectX 9, or DirectX 12 with RendererDX12); false on DirectX 7 or before
// a renderer is chosen.
RENDERLAYER_API bool RenderLayer_Active();
// This frame's world needs a readable depth buffer (RenderLayer_ReadDepth, RenderLayer_BindPassDepth,
// RenderLayer_WorldDepth): call it every frame that does, before the world is drawn. Direct3D 9 then draws the world
// into a depth texture (INTZ) instead of the game's depth buffer, which costs nothing per pixel but is not free on
// every card; other renderers always have one.
RENDERLAYER_API void RenderLayer_RequestDepth();
// The readable world depth while the requested frame's world is drawn, outside any callback (a post-processing pass of
// the Direct3D 9 renderer, run before its interface): 0 otherwise and on renderers whose frames RenderLayer does not
// draw outside callbacks. On Direct3D 9 the handle is the IDirect3DBaseTexture9*.
RENDERLAYER_API reshade::api::resource_view RenderLayer_WorldDepth();

// An effect's shaders and their states, from ReShade FX source with one technique: each of its passes gives a
// pipeline (its VertexShader, PixelShader, blend states, stencil states and PrimitiveTopology; no culling) that draws
// where it is bound (RenderLayer_BindPass and its variants below decide the target and the depth test), from vertices
// laid out as `inputs` (vertex buffer 0). Pixel shaders get the pixel position as SV_Position; colour vertex inputs
// (b8g8r8a8_unorm) use TEXCOORD semantics, as COLOR is reserved for shader outputs. Textures declared without a
// semantic are the effect's, bound by name; Format = R32F for depth. `targetFormat` is the frame's.
// The preprocessor defines RENDERLAYER_PIXEL_OFFSET: what to add to SV_Position.xy for the pixel centre (0.5 on Direct3D 9,
// 0 elsewhere); and a vertex shader that places game vertices given in Direct3D 9 screen pixels maps x to clip space as
// (x + 0.5) * 2 / width - 1 on every device (RenderLayer shifts it back on Direct3D 9). Clip-space positions land on
// the same pixels on every device.
// `technique` names the technique to build when the source has several (one per vertex layout); null: the only one.
// Null with the compiler's or the device's messages in `errors`.
struct RenderLayerProgram;
RENDERLAYER_API RenderLayerProgram* RenderLayer_CreateProgram(reshade::api::device* device, reshade::api::format targetFormat,
                                                              const char* source, const reshade::api::input_element* inputs,
                                                              unsigned inputCount, std::string& errors, const char* technique = nullptr);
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
// As RenderLayer_BindPass, with the world's depth buffer bound: depth tested (less or equal), never written; the pass's
// stencil states apply to its stencil, which is 0 when the world starts and belongs to the effects (RenderLayer_RequestDepth
// on Direct3D 9). False when the renderer has none: nothing was bound.
RENDERLAYER_API bool RenderLayer_BindPassDepth(const RenderLayerProgram* program, const RenderLayerFrame& frame, unsigned pass,
                                               const void* uniforms, const reshade::api::resource_view* textures);
// Fills a texture an effect created (frame.device->create_resource, usage copy_dest | shader_resource, kept in the
// shader_resource state, one mip level; 2D or 3D) with `data`: rows of `rowPitch` bytes, slices of `slicePitch`,
// 8-bit four-channel formats as RGBA bytes on every device. Recorded on frame.list, so draws recorded after it see it;
// `data` is copied before it returns. Use this rather than create_resource's initial data, which Direct3D 12 drops here.
RENDERLAYER_API bool RenderLayer_UpdateTexture(const RenderLayerFrame& frame, reshade::api::resource texture, const void* data,
                                               unsigned rowPitch, unsigned slicePitch);
// An effect's own render target: a texture to draw into and read, with its own depth buffer when asked.
struct RenderLayerTarget;
// Null when the device cannot create it. Destroy it in the release callback.
RENDERLAYER_API RenderLayerTarget* RenderLayer_CreateTarget(reshade::api::device* device, unsigned width, unsigned height,
                                                            reshade::api::format format, bool depth);
RENDERLAYER_API void RenderLayer_DestroyTarget(reshade::api::device* device, RenderLayerTarget* target);
// Clears the target to `color`, and its depth buffer to `depth`.
RENDERLAYER_API void RenderLayer_ClearTarget(const RenderLayerFrame& frame, RenderLayerTarget* target, const float color[4], float depth);
// As RenderLayer_BindPass, drawing into `target` (a viewport covering it): with its depth buffer, when it has one,
// tested (less or equal) and written.
RENDERLAYER_API void RenderLayer_BindPassTo(const RenderLayerProgram* program, const RenderLayerFrame& frame, unsigned pass,
                                            RenderLayerTarget* target, const void* uniforms, const reshade::api::resource_view* textures);
// The target as a shader resource, to read from the next draw on (it stops being a render target until bound again).
RENDERLAYER_API reshade::api::resource_view RenderLayer_TargetTexture(const RenderLayerFrame& frame, RenderLayerTarget* target);
// Copies `source`'s picture into `destination`, both the same size and format.
RENDERLAYER_API void RenderLayer_CopyTargetTo(const RenderLayerFrame& frame, RenderLayerTarget* source, RenderLayerTarget* destination);
// Changes the bound pass's textures only.
RENDERLAYER_API void RenderLayer_BindTextures(const RenderLayerProgram* program, const RenderLayerFrame& frame, unsigned pass,
                                              const reshade::api::resource_view* textures);
// A game texture (CTexture*, as RenderCommand::texture holds it) as a shader resource; 0 for none.
RENDERLAYER_API reshade::api::resource_view RenderLayer_GameTexture(const RenderLayerFrame& frame, const void* texture);
// Draws `vertexCount` vertices of `stride` bytes with the bound pass; RenderLayer uploads them.
RENDERLAYER_API bool RenderLayer_Draw(const RenderLayerFrame& frame, const void* vertices, unsigned vertexCount, unsigned stride);

// A vertex buffer kept on the GPU: uploaded once, drawn from many times (geometry that changes rarely).
struct RenderLayerBuffer;
RENDERLAYER_API RenderLayerBuffer* RenderLayer_CreateBuffer(reshade::api::device* device);
// Destroy it in the release callback.
RENDERLAYER_API void RenderLayer_DestroyBuffer(reshade::api::device* device, RenderLayerBuffer* buffer);
// Replaces its contents with `bytes` bytes (draws recorded before still see the old ones). False when it could not.
RENDERLAYER_API bool RenderLayer_UploadBuffer(const RenderLayerFrame& frame, RenderLayerBuffer* buffer, const void* data, size_t bytes);
// Draws `vertexCount` of its vertices of `stride` bytes from `firstVertex` with the bound pass.
RENDERLAYER_API void RenderLayer_DrawBuffer(const RenderLayerFrame& frame, const RenderLayerBuffer* buffer, unsigned stride,
                                            unsigned firstVertex, unsigned vertexCount);

// Copies the picture so far into `destination`: a texture the size and format of the target, created with
// copy_dest | shader_resource usage and kept in the shader_resource state.
RENDERLAYER_API bool RenderLayer_CopyTarget(const RenderLayerFrame& frame, reshade::api::resource destination);
// The world's depth buffer as a shader resource for this callback (its red channel: 0 near, 1 far, as the game's
// renderer writes it), or 0 when the renderer has none that can be read. While it is read it is not bound as a depth
// buffer: RenderLayer_BindPass draws without one.
RENDERLAYER_API reshade::api::resource_view RenderLayer_ReadDepth(const RenderLayerFrame& frame);

#endif
