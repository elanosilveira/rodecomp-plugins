// RenderLayer's API for dependent plugins ([dependencies] RenderLayer = "^0.7.0"): one graphics interface for effects,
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
  // (0.5.0) The publish (RenderLayer_AddPublishCallback) whose frame this is: read the state published then.
  unsigned publishedIndex;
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
// An optional drawing-thread predicate. Inspect only data in this publication slot.
using RenderLayerDemand = bool (*)(unsigned published, unsigned stage);
RENDERLAYER_API void RenderLayer_SetStageDemand(RenderLayerStageCallback callback, RenderLayerDemand demand);
RENDERLAYER_API void RenderLayer_SetWorldDemand(RenderLayerWorldCallback callback, RenderLayerDemand demand);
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
// (0.8.1) Whether the draw callback has anything to draw in the frame of this publication slot (`stage` is unused).
// A frame where no draw callback has any lets the renderer keep its fast paths (sprite batching): set it whenever the
// filter can only accept commands of frames that published something.
RENDERLAYER_API void RenderLayer_SetDrawDemand(RenderLayerDrawCallback callback, RenderLayerDemand demand);
RENDERLAYER_API bool RenderLayer_AddReleaseCallback(RenderLayerReleaseCallback callback, void* user);
RENDERLAYER_API void RenderLayer_RemoveReleaseCallback(RenderLayerReleaseCallback callback, void* user);
RENDERLAYER_API bool RenderLayer_AddStageCallback(RenderLayerStageCallback callback, void* user);
RENDERLAYER_API void RenderLayer_RemoveStageCallback(RenderLayerStageCallback callback, void* user);
// (0.7.5) A stage callback that runs after every one added with RenderLayer_AddStageCallback, whatever the plugins'
// load order: for a pass over the whole picture of the stage (antialiasing). RenderLayer_SetStageDemand applies to it
// too, and it is removed with RenderLayer_RemoveStageCallback.
RENDERLAYER_API bool RenderLayer_AddLateStageCallback(RenderLayerStageCallback callback, void* user);

// (0.5.0) Frame publishing. The callbacks above may run on another thread than the game's, while the game already
// builds the next frame (RendererDX12's RenderThread setting): they must only read state handed over by a publish
// callback. A publish callback runs on the game's thread once per frame the renderer draws (DirectX 12: each
// CRendererDX12::Draw; DirectX 9: each CRendererDX9::DrawQueues; login and loading frames included), after the game
// queued everything for that frame and before any callback of that frame runs. The previous frame's callbacks may
// still be running meanwhile: keep two published copies and pick one by index parity.
// Indices are 0-based: the first publish is 0, each publish adds 1, and they never reset (not on a device or renderer
// change). RenderLayerFrame::publishedIndex is the index of the frame being drawn.
using RenderLayerPublishCallback = void (*)(void* user);
RENDERLAYER_API bool RenderLayer_AddPublishCallback(RenderLayerPublishCallback callback, void* user);
RENDERLAYER_API void RenderLayer_RemovePublishCallback(RenderLayerPublishCallback callback, void* user);
// Inside a publish callback: the index being published. Elsewhere: the index the next publish will get.
RENDERLAYER_API unsigned RenderLayer_PublishIndex();
// Inside a world, stage or draw callback or a draw filter: the published index of the frame being drawn (the same as
// RenderLayerFrame::publishedIndex). Draw filters and draw callbacks run only for the commands of a published frame's
// queues, never for the renderer's immediate draws (render-to-texture, screenshots).
RENDERLAYER_API unsigned RenderLayer_DrawingIndex();
// The game's RenderCommand a draw callback's or filter's command was copied from: with RendererDX12's RenderThread
// the renderer draws copies made when the frame was published. Otherwise (and for anything not a copy) `command`.
RENDERLAYER_API const void* RenderLayer_OriginalCommand(const void* command);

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
// (0.6.0) Names a program the effect will create (the same `source` and `technique` it will pass to
// RenderLayer_CreateProgram), from RoPlugin_Init on: once the renderer is created its shaders are compiled on a
// worker thread, so creating the program in a frame does not compile there. Compiled shaders are also kept on disk
// (plugins\RenderLayer.shadercache) for the next start. The program and its shaders are the same either way.
// `source` is copied. Nothing happens with /optimize off.
RENDERLAYER_API void RenderLayer_PrepareProgram(const char* source, const char* technique = nullptr);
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
// (0.7.0) As RenderLayer_BindPassDepth, with depth written too: for a draw callback that draws an opaque command of the
// world in the game's place (its depth must hide what is drawn after it). False when the renderer has none.
RENDERLAYER_API bool RenderLayer_BindPassDepthWrite(const RenderLayerProgram* program, const RenderLayerFrame& frame, unsigned pass,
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
// Copies `source`'s picture into `destination`, both the same size and format. (0.6.1) Also copies depth when both
// targets have one of the same size and format, except on Direct3D 9 (its depth surfaces cannot be copied: skipped).
RENDERLAYER_API void RenderLayer_CopyTargetTo(const RenderLayerFrame& frame, RenderLayerTarget* source, RenderLayerTarget* destination);
// (0.4.5) A named GPU timestamp for the renderer's frame timing (Direct3D 12 with RENDERERDX12_GPUTIME=1); nothing
// otherwise. `point` must stay valid (a string literal). (0.7.2) A mark with no GPU work recorded since the previous
// one (by RenderLayer, or by the renderer before the callback started) is skipped: it would time nothing. An effect
// marks where it starts ("before <effect>") and where it ends ("<effect>"); the first is dropped when it directly
// follows another effect's end.
RENDERLAYER_API void RenderLayer_MarkGpu(const RenderLayerFrame& frame, const char* point);
// (0.7.2) Vertex shaders may read textures on every device (Direct3D 9: the first four sampler slots).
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
// (0.8.4) Instanced drawing where RENDERLAYER_INSTANCING is 1 (Direct3D 12, Vulkan, OpenGL; the preprocessor defines
// it 0 elsewhere, and on Direct3D 9 this draws nothing: draw the expanded vertices with RenderLayer_DrawBuffer).
// Draws `instances` instances of `verticesPerInstance` vertices with the bound pass, instance i reading element i of
// the buffer (`stride` bytes each, from the first): the program's inputs read it per instance (input_element
// instance_step_rate = 1), and the vertex shader tells the vertices of an instance apart by SV_VertexID
// (0..verticesPerInstance-1 on every device). SV_InstanceID is not available (reshadefx has no GLSL/SPIR-V builtin
// for it): put what an instance needs in its element.
RENDERLAYER_API void RenderLayer_DrawInstances(const RenderLayerFrame& frame, const RenderLayerBuffer* buffer, unsigned stride,
                                               unsigned verticesPerInstance, unsigned instances);

// Copies the picture so far into `destination`: a texture the size and format of the target, created with
// copy_dest | shader_resource usage and kept in the shader_resource state.
RENDERLAYER_API bool RenderLayer_CopyTarget(const RenderLayerFrame& frame, reshade::api::resource destination);
// The world's depth buffer as a shader resource for this callback (its red channel: 0 near, 1 far, as the game's
// renderer writes it), or 0 when the renderer has none that can be read. While it is read it is not bound as a depth
// buffer: RenderLayer_BindPass draws without one.
RENDERLAYER_API reshade::api::resource_view RenderLayer_ReadDepth(const RenderLayerFrame& frame);

// (0.8.6) Screen-aligned shadow mask from the opaque stage. Later receivers multiply RGB by
// 1 - attenuation * mask.r. Borrowed until the end of this frame; absent when no pass supplied it.
struct RenderLayerShadowMask {
  reshade::api::resource_view texture;
  float attenuation[3];
};
RENDERLAYER_API void RenderLayer_SetShadowMask(const RenderLayerFrame& frame, const RenderLayerShadowMask& mask);
RENDERLAYER_API RenderLayerShadowMask RenderLayer_GetShadowMask(const RenderLayerFrame& frame);
// (0.8.11) The sun's depth map behind that mask, for effects that test points in the air (light shafts).
// A view-space point p (z forward) maps to uv = (dot(mapU, p1), dot(mapV, p1)) and depth dot(mapZ, p1),
// p1 = (p, 1). It is lit where depth - bias <= the R32F texel. Borrowed until the end of this frame.
struct RenderLayerShadowMap {
  reshade::api::resource_view texture;
  float mapU[4], mapV[4], mapZ[4];
  float bias;
};
RENDERLAYER_API void RenderLayer_SetShadowMap(const RenderLayerFrame& frame, const RenderLayerShadowMap& map);
RENDERLAYER_API RenderLayerShadowMap RenderLayer_GetShadowMap(const RenderLayerFrame& frame);

#endif
