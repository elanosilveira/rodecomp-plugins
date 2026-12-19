// The world stage of RendererDX12: callbacks that record their own Direct3D 12 work on the world image (the 3D scene
// and its effects), before the interface is drawn over it. Plain C types only, so a plugin can use it without
// depending on RendererDX12: it looks the C exports up in RendererDX12.dll and stays optional.
//
//   extern "C" bool RendererDX12_AddWorldCallback(RendererDX12WorldCallback callback, void* user);
//   extern "C" void RendererDX12_RemoveWorldCallback(RendererDX12WorldCallback callback, void* user);
//   extern "C" bool RendererDX12_AddDrawCallback(RendererDX12DrawCallback callback, void* user);
//   extern "C" void RendererDX12_RemoveDrawCallback(RendererDX12DrawCallback callback, void* user);
//   extern "C" bool RendererDX12_AddStageCallback(RendererDX12StageCallback callback, void* user);   (1.6.0)
//   extern "C" void RendererDX12_RemoveStageCallback(RendererDX12StageCallback callback, void* user);
//   extern "C" bool RendererDX12_TextureSrv(const void* texture, D3D12_CPU_DESCRIPTOR_HANDLE* srv);   (1.6.0)
//
// RendererDX12_TextureSrv, inside a callback: a game texture (CTexture*, as RenderCommand::texture holds it; null for a
// white one) as a shader resource, transitioned to D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE on `list`.
//
// A world callback runs once per frame when the world is finished. A draw callback runs for each command the game
// draws onto the scene (CRendererDX12::DrawPrimitive, in the game's order among its queues), before it is drawn: it
// returns true when it drew the command itself, and RendererDX12 then skips it; false means it recorded nothing.
// A stage callback runs at a fixed point inside the world's queues (RendererDX12Stage), as the game's Direct3D 9
// renderer orders them.
//
// Contract for both:
// - `list` is open and records this frame; `scene` is in D3D12_RESOURCE_STATE_RENDER_TARGET and must be left in it
//   (it may be copied in between). `depth` is in *depthState: a callback that transitions it (e.g. to DEPTH_READ |
//   PIXEL_SHADER_RESOURCE to read it through `depthSrv`) writes the new state there; RendererDX12 transitions it back
//   when it draws with it again.
// - The callback may set its own root signature, pipeline, descriptor heaps, viewport and render targets:
//   RendererDX12 binds its own again afterwards.
// - Resources the callback references must live until the GPU has finished the frame: `frameIndex` (0 to
//   frameCount - 1) names the frame slot being recorded; RendererDX12 waits for a slot's previous use before reusing it,
//   so data written per slot (descriptors, constants) is safe, and anything released must wait frameCount frames.
// - The descriptor handles are in non-shader-visible heaps, to copy into the callback's own shader-visible heap.
#ifndef RAGEXE_PLUGIN_RENDERERDX12_RENDERERDX12WORLD_H
#define RAGEXE_PLUGIN_RENDERERDX12_RENDERERDX12WORLD_H

#include <d3d12.h>

struct RendererDX12WorldContext {
  ID3D12Device* device;
  ID3D12GraphicsCommandList* list;
  ID3D12Resource* scene;
  D3D12_CPU_DESCRIPTOR_HANDLE sceneRtv;
  UINT width;
  UINT height;
  DXGI_FORMAT format;
  UINT frameIndex;
  UINT frameCount;
  // The world's depth buffer: 0 is near, 1 far (cleared to 1), the same values the game's Direct3D 9 renderer writes.
  // Its stencil is cleared to 0 with it and only callbacks use it.
  ID3D12Resource* depth;                // DXGI_FORMAT_R32G8X24_TYPELESS, width x height
  D3D12_CPU_DESCRIPTOR_HANDLE depthDsv;   // DXGI_FORMAT_D32_FLOAT_S8X24_UINT
  D3D12_CPU_DESCRIPTOR_HANDLE depthSrv;   // DXGI_FORMAT_R32_FLOAT_X8X24_TYPELESS (depth in red)
  D3D12_RESOURCE_STATES* depthState;
};

// One command the game draws: `command` is its RenderCommand (Render/Primitives/RenderPrimitive.h); `texture` is
// the texture on its stage 0 (a 1x1 white one when it has none), in D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE.
// `continued`: the previous command was drawn by a draw callback and nothing was recorded since, so what that callback
// bound (pipeline, root signature, heaps, targets) is still bound. alphaTest/alphaFunction/alphaReference: the game's
// D3DRS_ALPHATESTENABLE, D3DRS_ALPHAFUNC and D3DRS_ALPHAREF for this draw.
struct RendererDX12Draw {
  const void* command;
  ID3D12Resource* texture;
  D3D12_CPU_DESCRIPTOR_HANDLE textureSrv;
  bool continued;
  UINT alphaTest;
  UINT alphaFunction;
  UINT alphaReference;
};

using RendererDX12WorldCallback = void (*)(const RendererDX12WorldContext& context, void* user);
// Where stage callbacks run in CRendererDX12::DrawQueues.
enum RendererDX12Stage : unsigned {
  RendererDX12Stage_Opaque = 0,  // after DrawAuxiliaryQueue: the opaque models and the ground, nothing translucent yet
  RendererDX12Stage_Alpha = 1,   // after DrawAlphaQueues: the sprites and water too
};
using RendererDX12StageCallback = void (*)(const RendererDX12WorldContext& context, unsigned stage, void* user);
using RendererDX12DrawCallback = bool (*)(const RendererDX12WorldContext& context, const RendererDX12Draw& draw, void* user);
using RendererDX12DrawFilter = bool (*)(const void* command, void* user);

#endif
