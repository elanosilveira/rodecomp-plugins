// What a native renderer (RendererVulkan, RendererOpenGL) gives effect plugins: the world callbacks RendererDX12 has
// (RendererDX12World.h), for any NativeDevice. RenderLayer finds them with GetProcAddress in RendererCore.dll
// (RendererCore_NativeWorld), so it does not depend on a renderer.
//
// The queues call them at the same points as on DirectX 12 (Queues.cpp: stage 0 after the opaque models and ground,
// stage 1 after the alpha queues, world after the additive effects, draw before each command the game draws onto the
// scene). They run on the thread drawing the queues, inside its device lock; on OpenGL with the renderer's context
// current.
//
// Contract while a callback runs (NativeWorldContext):
// - The scene and its depth buffer are what the frame draws into. Vulkan: `list` is the frame's command buffer,
//   outside any render pass; `scene` is in COLOR_ATTACHMENT_OPTIMAL and must be left in it; `depth` is in *depthLayout
//   (a VkImageLayout): a callback that changes it writes the new layout there. OpenGL: the scene and depth are
//   textures (GLuint names), `sceneFramebuffer` the framebuffer holding both; rows are top-down, as the game's.
// - The callback may bind anything: the renderer binds its own state again afterwards.
// - Resources a callback uses must live until the GPU has finished the frame: `frameIndex` (0 to frameCount - 1) names
//   the frame slot being recorded; the renderer waits for a slot's previous use before recording into it again.
#pragma once

#include <cstdint>

enum NativeWorldApi : unsigned {
  NativeWorldApi_Vulkan = 1,
  NativeWorldApi_OpenGL = 2,
};

struct NativeWorldContext {
  NativeWorldApi api;
  unsigned width, height;
  unsigned frameIndex, frameCount;
  // Vulkan: VkInstance, VkPhysicalDevice, VkDevice, VkQueue, queue family, PFN_vkGetInstanceProcAddr, the frame's
  // VkCommandBuffer; scene and depth as VkImage and VkImageView with their VkFormat.
  // OpenGL: HDC and HGLRC in `instance` and `device`; scene and depth texture names, the framebuffer in `list`.
  std::uint64_t instance, physical, device, queue;
  unsigned queueFamily;
  void* getInstanceProcAddr;
  std::uint64_t list;
  std::uint64_t scene, sceneView;
  unsigned sceneFormat;
  std::uint64_t depth, depthView;
  unsigned depthFormat;
  unsigned* depthLayout;  // Vulkan only
  unsigned apiVersion;    // Vulkan: the version the device was created with
  // Vulkan: the device extensions it was created with.
  const char* const* extensions;
  unsigned extensionCount;
};

// One command the game draws: `command` is its RenderCommand; `texture` its stage-0 texture (a white 1x1 one when it
// has none) as VkImage/VkImageView (layout SHADER_READ_ONLY_OPTIMAL) or a GL texture name in both, of that size.
struct NativeWorldDraw {
  const void* command;
  std::uint64_t texture, textureView;
  bool continued;
  unsigned alphaTest, alphaFunction, alphaReference;
  unsigned textureWidth, textureHeight;
};

using NativeWorldCallback = void (*)(const NativeWorldContext& context, void* user);
using NativeStageCallback = void (*)(const NativeWorldContext& context, unsigned stage, void* user);
using NativeDrawCallback = bool (*)(const NativeWorldContext& context, const NativeWorldDraw& draw, void* user);
using NativeDrawFilter = bool (*)(const void* command, void* user);
// A frame is about to be drawn (its publish sequence), on the game's thread.
using NativePublishCallback = void (*)(unsigned sequence, void* user);
// Whether the layer has anything for the frame with this sequence: stage 0/1, 2 = world, 3 = draw callbacks.
using NativeDemand = bool (*)(unsigned sequence, unsigned stage);
// Vulkan: the renderer is about to destroy this image and/or view (either may be 0), which a callback context or
// NativeWorldDraw handed out; the GPU no longer uses them.
using NativeForgetCallback = void (*)(std::uint64_t image, std::uint64_t view, void* user);
// The renderer's device is about to be destroyed (still alive, its frames may still run on the GPU).
using NativeReleaseCallback = void (*)(void* user);

// One layer (RenderLayer) subscribes (RendererCore_SetNativeWorld); a second subscription replaces the first, null
// removes it.
struct NativeWorldLayer {
  NativeWorldCallback world;
  NativeStageCallback stage;
  NativeDrawCallback draw;
  NativeDrawFilter filter;
  NativePublishCallback publish;
  NativeDemand demand;
  void* user;
  NativeForgetCallback forget;
  NativeReleaseCallback release;
};

// RendererCore.dll's C exports:
//   bool RendererCore_SetNativeWorld(const NativeWorldLayer* layer);
//   unsigned RendererCore_NativeApi();   0 while the renderer in use is not a native one with world callbacks
//   unsigned RendererCore_DrawingSequence();   the frame whose queues are drawn
//   bool RendererCore_NativeTexture(const void* texture, std::uint64_t* image, std::uint64_t* view, unsigned* width,
//     unsigned* height);   inside a callback: a game CTexture* (null: white) ready to be sampled, and its size
//   void RendererCore_NativeImageDestroyed(std::uint64_t image, std::uint64_t view);   a native renderer, before it
//     destroys an image or view it handed out (NativeWorldLayer::forget)
//   bool RendererCore_NativeSubscribed();   a layer subscribes: a native renderer keeps the scene and depth it hands out
#ifdef RENDERERCORE_API
extern "C" RENDERERCORE_API void RendererCore_NativeImageDestroyed(std::uint64_t image, std::uint64_t view);
extern "C" RENDERERCORE_API bool RendererCore_NativeSubscribed();
#endif
// What a NativeDevice also derives from to offer them (RendererCore finds it with dynamic_cast, so a renderer built
// without it keeps working). All called under the device lock, on the thread drawing the queues.
struct NativeWorldDevice {
  virtual ~NativeWorldDevice() = default;
  // The scene and depth ready for a callback (any render pass ended, the scene as its target); false: none now.
  virtual bool BeginWorldCallback(NativeWorldContext& context) = 0;
  // A callback recorded work: the device binds its own state again before its next draw.
  virtual void EndWorldCallback() = 0;
  // A texture ready to be sampled by a callback (null: white).
  virtual bool CallbackTexture(struct GpuResource* texture, std::uint64_t& image, std::uint64_t& view) = 0;
  virtual NativeWorldApi WorldApi() const = 0;
};
