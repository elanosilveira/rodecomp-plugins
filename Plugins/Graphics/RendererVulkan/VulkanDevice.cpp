#include "VulkanDevice.h"
#include "RendererCoreApi.h"
#include "FastDraw.h"
#include "NativeWorld.h"
#include "FastShadersSPIRV.h"
#include "NativeShadersSPIRV.h"

// Khronos' headers (vulkan/), no SDK: vulkan-1.dll, installed with every Vulkan driver, is loaded at run time.
#define VK_NO_PROTOTYPES
#define VK_USE_PLATFORM_WIN32_KHR
#include "vulkan/vulkan_core.h"
#include "vulkan/vulkan_win32.h"

#include <algorithm>
#include <cstring>
#include <fstream>
#include <iterator>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <dxgi.h>
#include <wrl/client.h>

using Microsoft::WRL::ComPtr;

namespace {
  constexpr UINT FrameCount = 3;
  constexpr VkFormat colorFormat = VK_FORMAT_B8G8R8A8_UNORM;
  constexpr VkDeviceSize blockSize = 32u << 20;  // device-local memory suballocated for images
  constexpr VkDeviceSize pageSize = 4u << 20;    // host-visible stream memory: vertices, indices, uploads
  constexpr uint32_t setsPerPool = 1024;
  constexpr VkDeviceSize instanceRange = 64u << 10;  // bytes one dynamic storage descriptor shows: sprites
  constexpr uint32_t instanceSetsPerPool = 64;
  constexpr std::uint32_t cacheMagic = 0x43505652;  // "RVPC": pipeline keys, then the driver's pipeline cache
  constexpr std::uint32_t cacheVersion = 2;
  constexpr std::uint32_t cacheKeyLimit = 4096;

  enum class Kind : std::uint64_t { Native, Sprite };

  // Sprites as the sprite vertex shader reads them (std430).
  struct GpuSprite {
    SpriteQuad::Vertex vertices[4];
    std::uint32_t texture[4];
  };
  static_assert(sizeof(GpuSprite) == 144 && sizeof(SpriteQuad::Vertex) == 32);

  using Ranges = std::vector<std::pair<VkDeviceSize, VkDeviceSize>>;  // free (offset, size), by offset

  // First fit: the aligned start of `size` units carved from `free`.
  bool TakeRange(Ranges& free, VkDeviceSize size, VkDeviceSize alignment, VkDeviceSize& out) {
    for (std::size_t k = 0; k < free.size(); ++k) {
      const VkDeviceSize begin = free[k].first, end = begin + free[k].second;
      const VkDeviceSize start = (begin + alignment - 1) / alignment * alignment;
      if (start + size > end) continue;
      const std::pair<VkDeviceSize, VkDeviceSize> before = {begin, start - begin};
      const std::pair<VkDeviceSize, VkDeviceSize> after = {start + size, end - start - size};
      free.erase(free.begin() + k);
      if (after.second) free.insert(free.begin() + k, after);
      if (before.second) free.insert(free.begin() + k, before);
      out = start;
      return true;
    }
    return false;
  }

  void ReturnRange(Ranges& free, VkDeviceSize offset, VkDeviceSize size) {
    auto at = std::lower_bound(free.begin(), free.end(), std::make_pair(offset, VkDeviceSize(0)));
    at = free.insert(at, {offset, size});
    if (at + 1 != free.end() && at->first + at->second == (at + 1)->first) {
      at->second += (at + 1)->second;
      free.erase(at + 1);
    }
    if (at != free.begin() && (at - 1)->first + (at - 1)->second == at->first) {
      (at - 1)->second += at->second;
      free.erase(at);
    }
  }

#define VK_GLOBAL(X) \
  X(vkCreateInstance) \
  X(vkEnumerateInstanceExtensionProperties)

#define VK_INSTANCE(X) \
  X(vkDestroyInstance) \
  X(vkEnumeratePhysicalDevices) \
  X(vkGetPhysicalDeviceProperties) \
  X(vkGetPhysicalDeviceFeatures) \
  X(vkGetPhysicalDeviceQueueFamilyProperties) \
  X(vkGetPhysicalDeviceMemoryProperties) \
  X(vkGetPhysicalDeviceFormatProperties) \
  X(vkEnumerateDeviceExtensionProperties) \
  X(vkCreateDevice) \
  X(vkGetDeviceProcAddr) \
  X(vkDestroySurfaceKHR) \
  X(vkGetPhysicalDeviceSurfaceSupportKHR) \
  X(vkGetPhysicalDeviceSurfaceCapabilitiesKHR) \
  X(vkGetPhysicalDeviceSurfaceFormatsKHR) \
  X(vkGetPhysicalDeviceSurfacePresentModesKHR) \
  X(vkCreateWin32SurfaceKHR)

#define VK_DEVICE(X) \
  X(vkDestroyDevice) \
  X(vkGetDeviceQueue) \
  X(vkDeviceWaitIdle) \
  X(vkQueueSubmit) \
  X(vkCreateSwapchainKHR) \
  X(vkDestroySwapchainKHR) \
  X(vkGetSwapchainImagesKHR) \
  X(vkAcquireNextImageKHR) \
  X(vkQueuePresentKHR) \
  X(vkAllocateMemory) \
  X(vkFreeMemory) \
  X(vkMapMemory) \
  X(vkInvalidateMappedMemoryRanges) \
  X(vkCreateBuffer) \
  X(vkDestroyBuffer) \
  X(vkGetBufferMemoryRequirements) \
  X(vkBindBufferMemory) \
  X(vkCreateImage) \
  X(vkDestroyImage) \
  X(vkGetImageMemoryRequirements) \
  X(vkBindImageMemory) \
  X(vkCreateImageView) \
  X(vkDestroyImageView) \
  X(vkCreateSampler) \
  X(vkDestroySampler) \
  X(vkCreateShaderModule) \
  X(vkDestroyShaderModule) \
  X(vkCreateRenderPass) \
  X(vkDestroyRenderPass) \
  X(vkCreateFramebuffer) \
  X(vkDestroyFramebuffer) \
  X(vkCreateDescriptorSetLayout) \
  X(vkDestroyDescriptorSetLayout) \
  X(vkCreatePipelineLayout) \
  X(vkDestroyPipelineLayout) \
  X(vkCreateGraphicsPipelines) \
  X(vkDestroyPipeline) \
  X(vkCreateDescriptorPool) \
  X(vkDestroyDescriptorPool) \
  X(vkAllocateDescriptorSets) \
  X(vkFreeDescriptorSets) \
  X(vkCreatePipelineCache) \
  X(vkDestroyPipelineCache) \
  X(vkGetPipelineCacheData) \
  X(vkUpdateDescriptorSets) \
  X(vkCreateCommandPool) \
  X(vkDestroyCommandPool) \
  X(vkResetCommandPool) \
  X(vkAllocateCommandBuffers) \
  X(vkBeginCommandBuffer) \
  X(vkEndCommandBuffer) \
  X(vkCreateFence) \
  X(vkDestroyFence) \
  X(vkWaitForFences) \
  X(vkResetFences) \
  X(vkCreateSemaphore) \
  X(vkDestroySemaphore) \
  X(vkCmdPipelineBarrier) \
  X(vkCmdBeginRenderPass) \
  X(vkCmdEndRenderPass) \
  X(vkCmdBindPipeline) \
  X(vkCmdBindDescriptorSets) \
  X(vkCmdBindVertexBuffers) \
  X(vkCmdBindIndexBuffer) \
  X(vkCmdPushConstants) \
  X(vkCmdSetViewport) \
  X(vkCmdSetScissor) \
  X(vkCmdDraw) \
  X(vkCmdDrawIndexed) \
  X(vkCmdClearAttachments) \
  X(vkCmdClearColorImage) \
  X(vkCmdCopyBufferToImage) \
  X(vkCmdCopyImageToBuffer) \
  X(vkCmdCopyImage) \
  X(vkCmdBlitImage)

  VkDeviceSize Align(VkDeviceSize value, VkDeviceSize alignment) {
    return (value + alignment - 1) / alignment * alignment;
  }

  VkBlendFactor Blend(DWORD factor, bool source, bool textureTarget) {
    factor = OpaqueBlend(factor, textureTarget);
    switch (factor) {
      case 0: return source ? VK_BLEND_FACTOR_ONE : VK_BLEND_FACTOR_ZERO;
      case D3DBLEND_ZERO: return VK_BLEND_FACTOR_ZERO;
      case D3DBLEND_ONE: return VK_BLEND_FACTOR_ONE;
      case D3DBLEND_SRCCOLOR: return VK_BLEND_FACTOR_SRC_COLOR;
      case D3DBLEND_INVSRCCOLOR: return VK_BLEND_FACTOR_ONE_MINUS_SRC_COLOR;
      case D3DBLEND_SRCALPHA: return VK_BLEND_FACTOR_SRC_ALPHA;
      case D3DBLEND_INVSRCALPHA: return VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA;
      case D3DBLEND_DESTALPHA: return VK_BLEND_FACTOR_DST_ALPHA;
      case D3DBLEND_INVDESTALPHA: return VK_BLEND_FACTOR_ONE_MINUS_DST_ALPHA;
      case D3DBLEND_DESTCOLOR: return VK_BLEND_FACTOR_DST_COLOR;
      case D3DBLEND_INVDESTCOLOR: return VK_BLEND_FACTOR_ONE_MINUS_DST_COLOR;
      case D3DBLEND_SRCALPHASAT: return VK_BLEND_FACTOR_SRC_ALPHA_SATURATE;
      case D3DBLEND_BOTHSRCALPHA: return source ? VK_BLEND_FACTOR_SRC_ALPHA : VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA;
      case D3DBLEND_BOTHINVSRCALPHA: return source ? VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA : VK_BLEND_FACTOR_SRC_ALPHA;
      case D3DBLEND_BLENDFACTOR: return VK_BLEND_FACTOR_CONSTANT_COLOR;
      case D3DBLEND_INVBLENDFACTOR: return VK_BLEND_FACTOR_ONE_MINUS_CONSTANT_COLOR;
      default: return source ? VK_BLEND_FACTOR_ONE : VK_BLEND_FACTOR_ZERO;
    }
  }

  // The alpha channel blends with the alpha counterpart of each color factor.
  VkBlendFactor AlphaFactor(VkBlendFactor factor) {
    switch (factor) {
      case VK_BLEND_FACTOR_SRC_COLOR: return VK_BLEND_FACTOR_SRC_ALPHA;
      case VK_BLEND_FACTOR_ONE_MINUS_SRC_COLOR: return VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA;
      case VK_BLEND_FACTOR_DST_COLOR: return VK_BLEND_FACTOR_DST_ALPHA;
      case VK_BLEND_FACTOR_ONE_MINUS_DST_COLOR: return VK_BLEND_FACTOR_ONE_MINUS_DST_ALPHA;
      default: return factor;
    }
  }

  struct Scope {
    VkPipelineStageFlags stage;
    VkAccessFlags access;
  };
  Scope LayoutScope(VkImageLayout layout, bool destination) {
    switch (layout) {
      case VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL: return {VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_TRANSFER_WRITE_BIT};
      case VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL: return {VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_TRANSFER_READ_BIT};
      // World callbacks' vertex shaders read textures and the depth too.
      case VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL:
        return {VK_PIPELINE_STAGE_VERTEX_SHADER_BIT | VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT, VK_ACCESS_SHADER_READ_BIT};
      case VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL:
        return {VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT, VK_ACCESS_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT};
      case VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL:
        return {VK_PIPELINE_STAGE_EARLY_FRAGMENT_TESTS_BIT | VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT,
                VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_READ_BIT | VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT};
      case VK_IMAGE_LAYOUT_PRESENT_SRC_KHR: return {VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, 0};
      default: return {VkPipelineStageFlags(destination ? VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT : VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT), 0};
    }
  }

  // The DXGI adapter LUID driving the GDI display `name` ("\\.\DISPLAY1"), to pick the same GPU in Vulkan.
  bool DisplayLuid(const char* name, LUID& luid) {
    if (!name || !*name) return false;
    ComPtr<IDXGIFactory1> factory;
    if (FAILED(CreateDXGIFactory1(IID_PPV_ARGS(&factory)))) return false;
    ComPtr<IDXGIAdapter1> adapter;
    for (UINT a = 0; factory->EnumAdapters1(a, &adapter) != DXGI_ERROR_NOT_FOUND; ++a) {
      ComPtr<IDXGIOutput> output;
      for (UINT o = 0; adapter->EnumOutputs(o, &output) != DXGI_ERROR_NOT_FOUND; ++o) {
        DXGI_OUTPUT_DESC desc;
        char device[64];
        if (SUCCEEDED(output->GetDesc(&desc)) &&
            WideCharToMultiByte(CP_ACP, 0, desc.DeviceName, -1, device, sizeof(device), nullptr, nullptr) && _stricmp(device, name) == 0) {
          DXGI_ADAPTER_DESC1 adapterDesc;
          if (FAILED(adapter->GetDesc1(&adapterDesc))) return false;
          luid = adapterDesc.AdapterLuid;
          return true;
        }
      }
    }
    return false;
  }

  struct Allocation {
    VkDeviceMemory memory = VK_NULL_HANDLE;
    VkDeviceSize offset = 0, size = 0;
    int block = -1;  // index into VulkanDevice::blocks, -1 for a dedicated allocation
  };

  struct Image {
    VkImage image = VK_NULL_HANDLE;
    VkImageView view = VK_NULL_HANDLE;
    VkFramebuffer framebuffer = VK_NULL_HANDLE;  // render-target textures and the scene
    Allocation memory;
    VkImageLayout layout = VK_IMAGE_LAYOUT_UNDEFINED;
    VkImageAspectFlags aspect = VK_IMAGE_ASPECT_COLOR_BIT;
    UINT width = 0, height = 0;
    int slot = -1;  // index in the sprite texture array, -1 until a sprite samples it
    bool presentable = false;  // a swapchain image: its first barrier after an acquire waits for the acquire
  };

  struct SetKey {
    VkImageView view0;
    VkSampler sampler0;
    VkImageView view1;
    VkSampler sampler1;
    bool operator==(const SetKey& other) const { return std::memcmp(this, &other, sizeof(*this)) == 0; }
  };
  struct SetKeyHash {
    std::size_t operator()(const SetKey& key) const {
      std::uint64_t h = 1469598103934665603ull;
      for (std::uint64_t value : {std::uint64_t(key.view0), std::uint64_t(key.sampler0), std::uint64_t(key.view1), std::uint64_t(key.sampler1)})
        h = (h ^ value) * 1099511628211ull;
      return std::size_t(h ^ (h >> 32));
    }
  };

  static_assert(sizeof(VkImageLayout) == sizeof(unsigned));

  bool active = false;
  bool requestReadback = false;
  // World callbacks (NativeWorld.h): RenderLayer draws effects into the frame's command buffer, between the queues.
  // It wraps the device in ReShade's Vulkan layer, which needs private data (Vulkan 1.3 or VK_EXT_private_data),
  // push descriptors, dynamic rendering and a dynamic vertex stride: the device enables what the GPU has of those,
  // and RenderLayer decides from apiVersion and the extensions whether it can draw.
  struct VulkanDevice final : NativeDevice, FastDraw, NativeWorldDevice {
    HMODULE library = nullptr;
    PFN_vkGetInstanceProcAddr vkGetInstanceProcAddr = nullptr;
#define DECLARE_VK(name) PFN_##name name = nullptr;
    VK_GLOBAL(DECLARE_VK)
    VK_INSTANCE(DECLARE_VK)
    VK_DEVICE(DECLARE_VK)
#undef DECLARE_VK
    PFN_vkGetPhysicalDeviceProperties2 vkGetPhysicalDeviceProperties2 = nullptr;  // Vulkan 1.1, for the adapter LUID
    PFN_vkGetPhysicalDeviceFeatures2 vkGetPhysicalDeviceFeatures2 = nullptr;      // Vulkan 1.1, for descriptor indexing

    // Settings (RendererVulkan.toml).
    bool directEnabled = true, cacheEnabled = true;
    unsigned presentRate = 0, groupLimit = 1, grouped = 0;
    LONGLONG period = 0, nextPresent = 0;
    unsigned completed = 0, presented = 0;
    bool lastPresentSucceeded = false;
    ULONGLONG windowStart = 0;

    HWND window = nullptr;
    VkInstance instance = VK_NULL_HANDLE;
    VkSurfaceKHR surface = VK_NULL_HANDLE;
    VkPhysicalDevice physical = VK_NULL_HANDLE;
    VkPhysicalDeviceMemoryProperties memoryProperties = {};
    uint32_t instanceVersion = VK_API_VERSION_1_0;
    uint32_t deviceVersion = VK_API_VERSION_1_0;      // what the device was created with
    std::vector<const char*> deviceExtensions;         // enabled at creation (literals)
    bool depthSampled = false;                         // the depth format can be read by shaders
    bool worldFeatures = false;                        // private data, dynamic rendering and state, push descriptors
    VkDevice device = VK_NULL_HANDLE;
    VkQueue queue = VK_NULL_HANDLE;
    uint32_t queueFamily = 0;
    bool lost = false;

    VkSwapchainKHR swapchain = VK_NULL_HANDLE;
    std::vector<VkSemaphore> swapDone;  // per swapchain image: its blit finished, it can be presented
    VkExtent2D swapExtent = {};
    VkFormat swapFormat = VK_FORMAT_UNDEFINED;
    bool swapDirty = true;
    bool uncapped = false;
    // Direct presentation: a frame whose first scene operation clears its color draws straight into the acquired
    // swapchain image (the scene's depth beside it), without the scene and its copy. Other frames use the scene.
    bool directCapable = false;     // the swapchain is a B8G8R8A8 color attachment that can also be read back
    std::vector<Image> swapTargets;  // per swapchain image: its view and framebuffer with the scene's depth
    bool sceneDecided = false;       // this frame chose its scene image (at its first scene operation)
    Image* sceneTarget = nullptr;    // the chosen image: &scene or a swap target
    bool swapHeld = false;           // swapTargets[heldIndex] is acquired and drawn into, until presented
    uint32_t heldIndex = 0;
    bool sceneStale = false;  // the last presented frame went straight to the swapchain: the scene lacks it
    UINT sceneHold = 0;       // frames left that keep the scene: after a readback or a frame building on the last
    VkSemaphore pendingWait = VK_NULL_HANDLE;  // an acquire the next submission waits for

    // ReadScene's host-cached readback buffer, kept for the next read.
    VkBuffer readBuffer = VK_NULL_HANDLE;
    VkDeviceMemory readMemory = VK_NULL_HANDLE;
    void* readMapped = nullptr;
    VkDeviceSize readSize = 0;

    VkPipelineCache pipelineCache = VK_NULL_HANDLE;
    std::wstring cachePath;  // next to RendererVulkan.dll

    VkFormat depthFormat = VK_FORMAT_UNDEFINED;
    VkRenderPass scenePass = VK_NULL_HANDLE;    // color and depth, both loaded
    VkRenderPass texturePass = VK_NULL_HANDLE;  // color only, loaded
    // Compatible variants clearing at load instead of reading the old contents: [color | depth << 1] - 1.
    VkRenderPass sceneClearPasses[3] = {};
    VkRenderPass textureClearPass = VK_NULL_HANDLE;
    VkDescriptorSetLayout setLayout = VK_NULL_HANDLE;
    VkPipelineLayout pipelineLayout = VK_NULL_HANDLE;
    VkShaderModule vertexModule = VK_NULL_HANDLE, fragmentModule = VK_NULL_HANDLE;
    VkSampler samplers[6] = {};  // {point, linear} x {wrap, clamp, border}
    std::unordered_map<std::uint64_t, VkPipeline> pipelines;

    Image scene, depth, white;
    UINT width = 0, height = 0;
    std::unordered_set<Image*> textures;  // live, for teardown

    struct Block {
      VkDeviceMemory memory;
      uint32_t type;
      Ranges free;
    };
    std::vector<Block> blocks;

    struct Page {
      VkBuffer buffer = VK_NULL_HANDLE;
      VkDeviceMemory memory = VK_NULL_HANDLE;
      std::uint8_t* cpu = nullptr;
      VkDeviceSize size = 0, used = 0;
    };
    struct Frame {
      unsigned renders = 0; // full renders credited on actual successful slot fence wait
      VkCommandPool pool = VK_NULL_HANDLE;
      VkCommandBuffer commands = VK_NULL_HANDLE;
      VkFence fence = VK_NULL_HANDLE;
      VkSemaphore acquired = VK_NULL_HANDLE;
      std::vector<Page> pages;
      std::vector<Image*> retired;  // released while this frame recorded: destroyed once its fence passes
    };
    Frame frames[FrameCount];
    UINT frameIndex = 0;
    bool recording = false;

    // Texture descriptor sets persist across frames; a set is freed when one of its views is destroyed.
    struct CachedSet {
      VkDescriptorSet set;
      VkDescriptorPool pool;
    };
    std::unordered_map<SetKey, CachedSet, SetKeyHash> sets;
    std::unordered_map<VkImageView, std::vector<SetKey>> setsByView;
    std::vector<VkDescriptorPool> descriptorPools;

    // ---- FastDraw state ----
    // Capabilities, found at device creation.
    bool descriptorIndexing = false; // non-uniform, update-after-bind sampled image arrays for sprites
    VkDeviceSize storageAlignment = 16;
    bool spritesReady = false;

    VkDescriptorSetLayout instanceLayout = VK_NULL_HANDLE;  // dynamic storage buffer: sprites
    VkDescriptorSetLayout bindlessLayout = VK_NULL_HANDLE;  // samplers[6], textures[SpriteTextureSlots]
    VkPipelineLayout spriteLayout = VK_NULL_HANDLE;
    VkShaderModule spriteVertexModule = VK_NULL_HANDLE, spriteFragmentModule = VK_NULL_HANDLE;
    std::vector<VkDescriptorPool> instancePools;
    std::unordered_map<VkBuffer, VkDescriptorSet> instanceSets;  // one per stream page, for the page's lifetime
    VkDescriptorPool bindlessPool = VK_NULL_HANDLE;
    VkDescriptorSet bindlessSet = VK_NULL_HANDLE;
    std::vector<int> freeSlots;
    int nextSlot = 0;

    // This frame's current instance chunk: 2 x instanceRange bytes of stream memory. A run of instances starts
    // at an aligned cursor no further than instanceRange and spans at most instanceRange bytes, so the dynamic
    // descriptor window (instanceRange bytes from the run's start) stays inside the chunk.
    struct Chunk {
      VkBuffer buffer = VK_NULL_HANDLE;
      VkDescriptorSet set = VK_NULL_HANDLE;
      std::uint8_t* cpu = nullptr;
      VkDeviceSize offset = 0, cursor = 2 * instanceRange;
    } chunk;

    // What the command buffer has bound or open since it began.
    bool passOpen = false;
    Image* passTarget = nullptr;  // null: the scene
    VkPipeline boundPipeline = VK_NULL_HANDLE;
    VkDescriptorSet boundSet = VK_NULL_HANDLE;
    DrawConstants pushed = {};
    bool constantsPushed = false;

    ~VulkanDevice() override {
      active = requestReadback = false;
      if (device) {
        vkDeviceWaitIdle(device);
        SavePipelineCache();
        for (Image* texture : textures) {
          DestroyImage(*texture);
          delete texture;
        }
        for (Frame& frame : frames) {
          for (Image* texture : frame.retired) {
            DestroyImage(*texture);
            delete texture;
          }
          for (Page& page : frame.pages) DestroyPage(page);
          if (frame.pool) vkDestroyCommandPool(device, frame.pool, nullptr);
          if (frame.fence) vkDestroyFence(device, frame.fence, nullptr);
          if (frame.acquired) vkDestroySemaphore(device, frame.acquired, nullptr);
        }
        DestroySwapchain(swapchain);  // its framebuffers hold the depth view
        swapchain = VK_NULL_HANDLE;
        DestroyImage(scene);
        DestroyImage(depth);
        DestroyImage(white);
        if (readBuffer) vkDestroyBuffer(device, readBuffer, nullptr);
        if (readMemory) vkFreeMemory(device, readMemory, nullptr);
        for (VkDescriptorPool pool : descriptorPools) vkDestroyDescriptorPool(device, pool, nullptr);
        if (pipelineCache) vkDestroyPipelineCache(device, pipelineCache, nullptr);
        for (VkDescriptorPool pool : instancePools) vkDestroyDescriptorPool(device, pool, nullptr);
        if (bindlessPool) vkDestroyDescriptorPool(device, bindlessPool, nullptr);
        for (VkShaderModule module : {spriteVertexModule, spriteFragmentModule})
          if (module) vkDestroyShaderModule(device, module, nullptr);
        if (spriteLayout) vkDestroyPipelineLayout(device, spriteLayout, nullptr);
        if (instanceLayout) vkDestroyDescriptorSetLayout(device, instanceLayout, nullptr);
        if (bindlessLayout) vkDestroyDescriptorSetLayout(device, bindlessLayout, nullptr);
        for (auto& pipeline : pipelines) if (pipeline.second) vkDestroyPipeline(device, pipeline.second, nullptr);
        for (VkSampler sampler : samplers) if (sampler) vkDestroySampler(device, sampler, nullptr);
        if (vertexModule) vkDestroyShaderModule(device, vertexModule, nullptr);
        if (fragmentModule) vkDestroyShaderModule(device, fragmentModule, nullptr);
        if (pipelineLayout) vkDestroyPipelineLayout(device, pipelineLayout, nullptr);
        if (setLayout) vkDestroyDescriptorSetLayout(device, setLayout, nullptr);
        if (scenePass) vkDestroyRenderPass(device, scenePass, nullptr);
        if (texturePass) vkDestroyRenderPass(device, texturePass, nullptr);
        for (VkRenderPass pass : sceneClearPasses) if (pass) vkDestroyRenderPass(device, pass, nullptr);
        if (textureClearPass) vkDestroyRenderPass(device, textureClearPass, nullptr);
        for (Block& block : blocks) vkFreeMemory(device, block.memory, nullptr);
        vkDestroyDevice(device, nullptr);
      }
      if (surface) vkDestroySurfaceKHR(instance, surface, nullptr);
      if (instance) vkDestroyInstance(instance, nullptr);
      if (library) FreeLibrary(library);
    }

    bool Check(VkResult result, const char* what) {
      if (result >= 0) return true;
      if (!lost) {
        g_host->Log("%s: Vulkan failed %s (%d)%s", kName, what, int(result),
                result == VK_ERROR_DEVICE_LOST ? "; the GPU stopped answering, nothing more is drawn, restart the game" : "");
      }
      if (result == VK_ERROR_DEVICE_LOST) lost = true;
      return false;
    }

    // ---- Initialization ----

    bool LoadInstance() {
      library = LoadLibraryExA("vulkan-1.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
      if (!library) {
        g_host->Log("%s: vulkan-1.dll not found; install a Vulkan driver", kName);
        return false;
      }
      vkGetInstanceProcAddr = reinterpret_cast<PFN_vkGetInstanceProcAddr>(GetProcAddress(library, "vkGetInstanceProcAddr"));
      if (!vkGetInstanceProcAddr) return false;
      bool ok = true;
#define LOAD_GLOBAL(name) \
      if (!(name = reinterpret_cast<PFN_##name>(vkGetInstanceProcAddr(VK_NULL_HANDLE, #name)))) { g_host->Log("%s: Vulkan missing %s", kName, #name); ok = false; }
      VK_GLOBAL(LOAD_GLOBAL)
#undef LOAD_GLOBAL
      if (!ok) return false;

      uint32_t count = 0;
      vkEnumerateInstanceExtensionProperties(nullptr, &count, nullptr);
      std::vector<VkExtensionProperties> available(count);
      vkEnumerateInstanceExtensionProperties(nullptr, &count, available.data());
      const char* extensions[] = {VK_KHR_SURFACE_EXTENSION_NAME, VK_KHR_WIN32_SURFACE_EXTENSION_NAME};
      for (const char* extension : extensions) {
        if (std::none_of(available.begin(), available.end(), [&](const VkExtensionProperties& p) { return std::strcmp(p.extensionName, extension) == 0; })) {
          g_host->Log("%s: the Vulkan driver lacks %s", kName, extension);
          return false;
        }
      }

      // Up to 1.3 when the loader has it: 1.1 reads the adapter LUIDs, 1.3 gives RenderLayer its device features. The
      // renderer itself needs 1.0.
      auto enumerateVersion = reinterpret_cast<PFN_vkEnumerateInstanceVersion>(vkGetInstanceProcAddr(VK_NULL_HANDLE, "vkEnumerateInstanceVersion"));
      uint32_t version = VK_API_VERSION_1_0;
      if (!enumerateVersion || enumerateVersion(&version) != VK_SUCCESS) version = VK_API_VERSION_1_0;
      version = version >= VK_API_VERSION_1_3 ? VK_API_VERSION_1_3 : version >= VK_API_VERSION_1_1 ? VK_API_VERSION_1_1 : VK_API_VERSION_1_0;
      instanceVersion = version;

      VkApplicationInfo app = {VK_STRUCTURE_TYPE_APPLICATION_INFO};
      app.pApplicationName = "Ragnarok";
      app.pEngineName = kName;
      app.apiVersion = version;
      VkInstanceCreateInfo info = {VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO};
      info.pApplicationInfo = &app;
      info.enabledExtensionCount = 2;
      info.ppEnabledExtensionNames = extensions;
      if (!Check(vkCreateInstance(&info, nullptr, &instance), "creating the instance")) return false;

#define LOAD_INSTANCE(name) \
      if (!(name = reinterpret_cast<PFN_##name>(vkGetInstanceProcAddr(instance, #name)))) { g_host->Log("%s: Vulkan missing %s", kName, #name); ok = false; }
      VK_INSTANCE(LOAD_INSTANCE)
#undef LOAD_INSTANCE
      if (version >= VK_API_VERSION_1_1) {
        vkGetPhysicalDeviceProperties2 = reinterpret_cast<PFN_vkGetPhysicalDeviceProperties2>(vkGetInstanceProcAddr(instance, "vkGetPhysicalDeviceProperties2"));
        vkGetPhysicalDeviceFeatures2 = reinterpret_cast<PFN_vkGetPhysicalDeviceFeatures2>(vkGetInstanceProcAddr(instance, "vkGetPhysicalDeviceFeatures2"));
      }
      return ok;
    }

    bool HasExtension(VkPhysicalDevice candidate, const char* name) {
      uint32_t count = 0;
      vkEnumerateDeviceExtensionProperties(candidate, nullptr, &count, nullptr);
      std::vector<VkExtensionProperties> available(count);
      vkEnumerateDeviceExtensionProperties(candidate, nullptr, &count, available.data());
      return std::any_of(available.begin(), available.end(), [&](const VkExtensionProperties& p) { return std::strcmp(p.extensionName, name) == 0; });
    }

    // The GPU driving the selected display, else a discrete one, else any that can draw and present to the window.
    bool PickDevice(const char* displayDevice) {
      LUID luid = {};
      const bool haveLuid = DisplayLuid(displayDevice, luid);
      uint32_t count = 0;
      vkEnumeratePhysicalDevices(instance, &count, nullptr);
      std::vector<VkPhysicalDevice> candidates(count);
      vkEnumeratePhysicalDevices(instance, &count, candidates.data());
      int best = -1;
      for (VkPhysicalDevice candidate : candidates) {
        VkPhysicalDeviceProperties properties;
        vkGetPhysicalDeviceProperties(candidate, &properties);
        if (!HasExtension(candidate, VK_KHR_SWAPCHAIN_EXTENSION_NAME)) continue;
        uint32_t families = 0;
        vkGetPhysicalDeviceQueueFamilyProperties(candidate, &families, nullptr);
        std::vector<VkQueueFamilyProperties> familyProperties(families);
        vkGetPhysicalDeviceQueueFamilyProperties(candidate, &families, familyProperties.data());
        int family = -1;
        for (uint32_t i = 0; i < families && family < 0; ++i) {
          VkBool32 present = VK_FALSE;
          vkGetPhysicalDeviceSurfaceSupportKHR(candidate, i, surface, &present);
          if ((familyProperties[i].queueFlags & VK_QUEUE_GRAPHICS_BIT) && present) family = int(i);
        }
        if (family < 0) continue;
        int score = properties.deviceType == VK_PHYSICAL_DEVICE_TYPE_DISCRETE_GPU ? 100
                    : properties.deviceType == VK_PHYSICAL_DEVICE_TYPE_INTEGRATED_GPU ? 50 : 1;
        if (haveLuid && vkGetPhysicalDeviceProperties2 && properties.apiVersion >= VK_API_VERSION_1_1) {
          VkPhysicalDeviceIDProperties id = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ID_PROPERTIES};
          VkPhysicalDeviceProperties2 properties2 = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2};
          properties2.pNext = &id;
          vkGetPhysicalDeviceProperties2(candidate, &properties2);
          if (id.deviceLUIDValid && std::memcmp(id.deviceLUID, &luid, sizeof(luid)) == 0) score += 1000;
        }
        if (score > best) {
          best = score;
          physical = candidate;
          queueFamily = uint32_t(family);
        }
      }
      if (!physical) {
        g_host->Log("%s: no Vulkan GPU can draw to this window", kName);
        return false;
      }
      VkPhysicalDeviceProperties properties;
      vkGetPhysicalDeviceProperties(physical, &properties);
      g_host->Log("%s: Vulkan %u.%u.%u on %s", kName, VK_API_VERSION_MAJOR(properties.apiVersion), VK_API_VERSION_MINOR(properties.apiVersion),
              VK_API_VERSION_PATCH(properties.apiVersion), properties.deviceName);
      vkGetPhysicalDeviceMemoryProperties(physical, &memoryProperties);
      return true;
    }

    bool CreateDevice() {
      const float priority = 1.0f;
      VkDeviceQueueCreateInfo queueInfo = {VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO};
      queueInfo.queueFamilyIndex = queueFamily;
      queueInfo.queueCount = 1;
      queueInfo.pQueuePriorities = &priority;
      VkPhysicalDeviceProperties properties;
      vkGetPhysicalDeviceProperties(physical, &properties);
      VkPhysicalDeviceFeatures supported;
      vkGetPhysicalDeviceFeatures(physical, &supported);
      storageAlignment = std::max<VkDeviceSize>(16, properties.limits.minStorageBufferOffsetAlignment);
      VkPhysicalDeviceFeatures enabled = {};

      // Sprite texture arrays: Vulkan 1.1 with VK_EXT_descriptor_indexing (maintenance3 is core there).
      VkPhysicalDeviceDescriptorIndexingFeaturesEXT indexing = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DESCRIPTOR_INDEXING_FEATURES_EXT};
      if (fastEnabled && vkGetPhysicalDeviceFeatures2 && vkGetPhysicalDeviceProperties2 && properties.apiVersion >= VK_API_VERSION_1_1 &&
          HasExtension(physical, VK_EXT_DESCRIPTOR_INDEXING_EXTENSION_NAME)) {
        VkPhysicalDeviceFeatures2 features2 = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2};
        features2.pNext = &indexing;
        vkGetPhysicalDeviceFeatures2(physical, &features2);
        VkPhysicalDeviceDescriptorIndexingPropertiesEXT limits = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DESCRIPTOR_INDEXING_PROPERTIES_EXT};
        VkPhysicalDeviceProperties2 properties2 = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2};
        properties2.pNext = &limits;
        vkGetPhysicalDeviceProperties2(physical, &properties2);
        descriptorIndexing = supported.shaderSampledImageArrayDynamicIndexing && indexing.shaderSampledImageArrayNonUniformIndexing &&
                             indexing.descriptorBindingSampledImageUpdateAfterBind &&
                             indexing.descriptorBindingPartiallyBound && indexing.descriptorBindingUpdateUnusedWhilePending &&
                             limits.maxPerStageDescriptorUpdateAfterBindSampledImages >= SpriteTextureSlots &&
                             limits.maxDescriptorSetUpdateAfterBindSampledImages >= SpriteTextureSlots &&
                             limits.maxPerStageUpdateAfterBindResources >= SpriteTextureSlots + 16;
      }
      VkPhysicalDeviceDescriptorIndexingFeaturesEXT wanted = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DESCRIPTOR_INDEXING_FEATURES_EXT};
      wanted.shaderSampledImageArrayNonUniformIndexing = wanted.descriptorBindingSampledImageUpdateAfterBind = VK_TRUE;
      wanted.descriptorBindingPartiallyBound = wanted.descriptorBindingUpdateUnusedWhilePending = VK_TRUE;
      VkPhysicalDeviceFeatures2 enabled2 = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2};
      enabled.shaderSampledImageArrayDynamicIndexing = descriptorIndexing ? VK_TRUE : VK_FALSE;
      enabled2.features = enabled;
      void** chain = &enabled2.pNext;
      const auto link = [&](auto& feature) {
        *chain = &feature;
        chain = &feature.pNext;
      };
      if (descriptorIndexing) link(wanted);

      deviceExtensions = {VK_KHR_SWAPCHAIN_EXTENSION_NAME};
      if (descriptorIndexing) deviceExtensions.push_back(VK_EXT_DESCRIPTOR_INDEXING_EXTENSION_NAME);

      // RenderLayer's needs (see the struct's comment): the core 1.3 features, else their extensions.
      deviceVersion = std::min(instanceVersion, VK_MAKE_API_VERSION(0, VK_API_VERSION_MAJOR(properties.apiVersion),
                                                                    VK_API_VERSION_MINOR(properties.apiVersion), 0));
      VkPhysicalDeviceVulkan13Features core13 = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES};
      VkPhysicalDevicePrivateDataFeatures privateData = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PRIVATE_DATA_FEATURES};
      VkPhysicalDeviceDynamicRenderingFeatures dynamicRendering = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DYNAMIC_RENDERING_FEATURES};
      VkPhysicalDeviceExtendedDynamicStateFeaturesEXT dynamicState = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_EXTENDED_DYNAMIC_STATE_FEATURES_EXT};
      bool extended = false;
      if (vkGetPhysicalDeviceFeatures2 && deviceVersion >= VK_API_VERSION_1_3) {
        VkPhysicalDeviceFeatures2 query = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2};
        query.pNext = &core13;
        vkGetPhysicalDeviceFeatures2(physical, &query);
        const VkBool32 have = core13.privateData && core13.dynamicRendering;
        core13 = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES};
        if (have) {
          core13.privateData = core13.dynamicRendering = VK_TRUE;
          link(core13);
          extended = true;
        }
      } else if (vkGetPhysicalDeviceFeatures2 && deviceVersion >= VK_API_VERSION_1_1) {
        const bool dynamicRenderingDeps = deviceVersion >= VK_API_VERSION_1_2 ||
            (HasExtension(physical, VK_KHR_DEPTH_STENCIL_RESOLVE_EXTENSION_NAME) && HasExtension(physical, VK_KHR_CREATE_RENDERPASS_2_EXTENSION_NAME));
        if (HasExtension(physical, VK_EXT_PRIVATE_DATA_EXTENSION_NAME) && HasExtension(physical, VK_EXT_EXTENDED_DYNAMIC_STATE_EXTENSION_NAME) &&
            HasExtension(physical, VK_KHR_DYNAMIC_RENDERING_EXTENSION_NAME) && dynamicRenderingDeps) {
          VkPhysicalDeviceFeatures2 query = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2};
          query.pNext = &privateData;
          privateData.pNext = &dynamicRendering;
          dynamicRendering.pNext = &dynamicState;
          vkGetPhysicalDeviceFeatures2(physical, &query);
          if (privateData.privateData && dynamicRendering.dynamicRendering && dynamicState.extendedDynamicState) {
            privateData = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PRIVATE_DATA_FEATURES};
            dynamicRendering = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DYNAMIC_RENDERING_FEATURES};
            dynamicState = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_EXTENDED_DYNAMIC_STATE_FEATURES_EXT};
            privateData.privateData = dynamicRendering.dynamicRendering = dynamicState.extendedDynamicState = VK_TRUE;
            link(privateData);
            link(dynamicRendering);
            link(dynamicState);
            deviceExtensions.push_back(VK_EXT_PRIVATE_DATA_EXTENSION_NAME);
            deviceExtensions.push_back(VK_EXT_EXTENDED_DYNAMIC_STATE_EXTENSION_NAME);
            deviceExtensions.push_back(VK_KHR_DYNAMIC_RENDERING_EXTENSION_NAME);
            if (deviceVersion < VK_API_VERSION_1_2) {
              deviceExtensions.push_back(VK_KHR_DEPTH_STENCIL_RESOLVE_EXTENSION_NAME);
              deviceExtensions.push_back(VK_KHR_CREATE_RENDERPASS_2_EXTENSION_NAME);
            }
            extended = true;
          }
        }
      }
      worldFeatures = extended && HasExtension(physical, VK_KHR_PUSH_DESCRIPTOR_EXTENSION_NAME);
      if (worldFeatures) deviceExtensions.push_back(VK_KHR_PUSH_DESCRIPTOR_EXTENSION_NAME);
      else
        g_host->Log("%s: this GPU lacks Vulkan 1.3's private data and dynamic rendering (or their extensions) or push descriptors; "
                    "no graphics effects", kName);

      VkDeviceCreateInfo info = {VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO};
      info.queueCreateInfoCount = 1;
      info.pQueueCreateInfos = &queueInfo;
      info.enabledExtensionCount = uint32_t(deviceExtensions.size());
      info.ppEnabledExtensionNames = deviceExtensions.data();
      if (enabled2.pNext) info.pNext = &enabled2;
      else info.pEnabledFeatures = &enabled;
      if (!Check(vkCreateDevice(physical, &info, nullptr, &device), "creating the device")) return false;
      bool ok = true;
#define LOAD_DEVICE(name) \
      if (!(name = reinterpret_cast<PFN_##name>(vkGetDeviceProcAddr(device, #name)))) { g_host->Log("%s: Vulkan missing %s", kName, #name); ok = false; }
      VK_DEVICE(LOAD_DEVICE)
#undef LOAD_DEVICE
      if (!ok) {
        if (vkDestroyDevice) vkDestroyDevice(device, nullptr);
        device = VK_NULL_HANDLE;
        return false;
      }
      vkGetDeviceQueue(device, queueFamily, 0, &queue);
      return true;
    }

    // The first format shaders can also read (world callbacks read the depth), else the first that is only a depth
    // buffer (no callbacks then).
    bool PickDepthFormat() {
      for (const VkFormatFeatureFlags needed : {VkFormatFeatureFlags(VK_FORMAT_FEATURE_DEPTH_STENCIL_ATTACHMENT_BIT | VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT),
                                                VkFormatFeatureFlags(VK_FORMAT_FEATURE_DEPTH_STENCIL_ATTACHMENT_BIT)}) {
        for (VkFormat format : {VK_FORMAT_D32_SFLOAT_S8_UINT, VK_FORMAT_D24_UNORM_S8_UINT, VK_FORMAT_D32_SFLOAT, VK_FORMAT_X8_D24_UNORM_PACK32}) {
          VkFormatProperties properties;
          vkGetPhysicalDeviceFormatProperties(physical, format, &properties);
          if ((properties.optimalTilingFeatures & needed) == needed) {
            depthFormat = format;
            depthSampled = (needed & VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT) != 0;
            return true;
          }
        }
      }
      g_host->Log("%s: no Vulkan depth format", kName);
      return false;
    }

    VkImageAspectFlags DepthAspect() const {
      const bool stencil = depthFormat == VK_FORMAT_D24_UNORM_S8_UINT || depthFormat == VK_FORMAT_D32_SFLOAT_S8_UINT;
      return VK_IMAGE_ASPECT_DEPTH_BIT | (stencil ? VK_IMAGE_ASPECT_STENCIL_BIT : 0);
    }

    // Every pass stores its contents and leaves its attachments in the layouts BeginPass set. The loading and
    // clearing variants differ only in load operations, so they share framebuffers and pipelines.
    bool CreateRenderPass(bool withDepth, bool clearColor, bool clearDepth, VkRenderPass& out) {
      VkAttachmentDescription attachments[2] = {};
      attachments[0].format = colorFormat;
      attachments[0].samples = VK_SAMPLE_COUNT_1_BIT;
      attachments[0].loadOp = clearColor ? VK_ATTACHMENT_LOAD_OP_CLEAR : VK_ATTACHMENT_LOAD_OP_LOAD;
      attachments[0].storeOp = VK_ATTACHMENT_STORE_OP_STORE;
      attachments[0].stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
      attachments[0].stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE;
      attachments[0].initialLayout = attachments[0].finalLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
      attachments[1] = attachments[0];
      attachments[1].format = depthFormat;
      attachments[1].loadOp = clearDepth ? VK_ATTACHMENT_LOAD_OP_CLEAR : VK_ATTACHMENT_LOAD_OP_LOAD;
      attachments[1].stencilLoadOp = attachments[1].loadOp;
      attachments[1].stencilStoreOp = VK_ATTACHMENT_STORE_OP_STORE;
      attachments[1].initialLayout = attachments[1].finalLayout = VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL;
      const VkAttachmentReference colorReference = {0, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL};
      const VkAttachmentReference depthReference = {1, VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL};
      VkSubpassDescription subpass = {};
      subpass.pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS;
      subpass.colorAttachmentCount = 1;
      subpass.pColorAttachments = &colorReference;
      if (withDepth) subpass.pDepthStencilAttachment = &depthReference;
      VkRenderPassCreateInfo info = {VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO};
      info.attachmentCount = withDepth ? 2 : 1;
      info.pAttachments = attachments;
      info.subpassCount = 1;
      info.pSubpasses = &subpass;
      return Check(vkCreateRenderPass(device, &info, nullptr, &out), "creating a render pass");
    }

    bool CreateRenderPasses() {
      return CreateRenderPass(false, false, false, texturePass) && CreateRenderPass(false, true, false, textureClearPass) &&
             CreateRenderPass(true, false, false, scenePass) && CreateRenderPass(true, true, false, sceneClearPasses[0]) &&
             CreateRenderPass(true, false, true, sceneClearPasses[1]) && CreateRenderPass(true, true, true, sceneClearPasses[2]);
    }

    // ---- Pipeline cache ----
    // <dll>.pipelines: a header naming the GPU and driver, the state keys of every pipeline built, then the
    // driver's cache data. The keys are built again at start-up, from the driver's cache, before the first frame.
    struct CacheHeader {
      std::uint32_t magic, version, vendor, deviceId, driver, keys;
      std::uint8_t uuid[VK_UUID_SIZE];
    };

    CacheHeader ThisCacheHeader(std::uint32_t keys) const {
      VkPhysicalDeviceProperties properties;
      vkGetPhysicalDeviceProperties(physical, &properties);
      CacheHeader header = {cacheMagic, cacheVersion, properties.vendorID, properties.deviceID, properties.driverVersion, keys, {}};
      std::memcpy(header.uuid, properties.pipelineCacheUUID, VK_UUID_SIZE);
      return header;
    }

    // The pipeline cache, primed from the file when it matches this GPU and driver; the keys to build again.
    std::vector<std::uint64_t> LoadPipelineCache() {
      std::vector<std::uint64_t> keys;
      std::vector<char> data;
      if (cacheEnabled) {
        HMODULE module = nullptr;
        wchar_t path[MAX_PATH];
        if (GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                               reinterpret_cast<LPCWSTR>(&CreateVulkanDevice), &module) &&
            GetModuleFileNameW(module, path, MAX_PATH) < MAX_PATH) {
          cachePath = path;
          const std::size_t dot = cachePath.find_last_of(L'.');
          cachePath = cachePath.substr(0, dot) + L".pipelines";
          std::ifstream file(cachePath, std::ios::binary);
          CacheHeader header;
          if (file.read(reinterpret_cast<char*>(&header), sizeof(header)) && header.keys <= cacheKeyLimit) {
            const CacheHeader expected = ThisCacheHeader(header.keys);
            if (std::memcmp(&header, &expected, sizeof(header)) != 0) header.keys = 0;
            keys.resize(header.keys);
            if (header.keys && file.read(reinterpret_cast<char*>(keys.data()), std::streamsize(keys.size() * sizeof(std::uint64_t)))) {
              data.assign(std::istreambuf_iterator<char>(file), std::istreambuf_iterator<char>());
            } else {
              keys.clear();
            }
          }
        }
      }
      VkPipelineCacheCreateInfo info = {VK_STRUCTURE_TYPE_PIPELINE_CACHE_CREATE_INFO};
      info.initialDataSize = data.size();
      info.pInitialData = data.empty() ? nullptr : data.data();
      if (vkCreatePipelineCache(device, &info, nullptr, &pipelineCache) != VK_SUCCESS) {
        // The driver rejected the data: start empty.
        info.initialDataSize = 0;
        info.pInitialData = nullptr;
        keys.clear();
        if (vkCreatePipelineCache(device, &info, nullptr, &pipelineCache) != VK_SUCCESS) pipelineCache = VK_NULL_HANDLE;
      }
      return keys;
    }

    void SavePipelineCache() {
      if (!pipelineCache || cachePath.empty()) return;
      std::vector<std::uint64_t> keys;
      for (const auto& pipeline : pipelines)
        if (pipeline.second && keys.size() < cacheKeyLimit) keys.push_back(pipeline.first);
      std::size_t size = 0;
      if (vkGetPipelineCacheData(device, pipelineCache, &size, nullptr) != VK_SUCCESS) return;
      std::vector<char> data(size);
      if (vkGetPipelineCacheData(device, pipelineCache, &size, data.data()) != VK_SUCCESS) return;
      const CacheHeader header = ThisCacheHeader(std::uint32_t(keys.size()));
      const std::wstring temporary = cachePath + L".tmp";
      {
        std::ofstream file(temporary, std::ios::binary | std::ios::trunc);
        file.write(reinterpret_cast<const char*>(&header), sizeof(header));
        file.write(reinterpret_cast<const char*>(keys.data()), std::streamsize(keys.size() * sizeof(std::uint64_t)));
        file.write(data.data(), std::streamsize(size));
        if (!file) return;
      }
      MoveFileExW(temporary.c_str(), cachePath.c_str(), MOVEFILE_REPLACE_EXISTING);
    }

    // Builds the pipelines an earlier session used, so their first draws do not stall on compilation.
    void Prewarm(const std::vector<std::uint64_t>& keys) {
      UINT built = 0;
      for (std::uint64_t cacheKey : keys) {
        const Kind kind = Kind(cacheKey >> 56);
        if ((kind == Kind::Sprite && !spritesReady) || kind > Kind::Sprite) continue;
        if (Pipeline(std::uint32_t(cacheKey), D3D_PRIMITIVE_TOPOLOGY((cacheKey >> 32) & 0xFF), UINT((cacheKey >> 40) & 0xFFFF), kind)) ++built;
      }
      if (built) g_host->Log("%s: prebuilt %u Vulkan pipelines", kName, built);
    }

    bool CreatePipelineObjects() {
      VkDescriptorSetLayoutBinding bindings[2] = {};
      for (uint32_t i = 0; i < 2; ++i) {
        bindings[i].binding = i;
        bindings[i].descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
        bindings[i].descriptorCount = 1;
        bindings[i].stageFlags = VK_SHADER_STAGE_FRAGMENT_BIT;
      }
      VkDescriptorSetLayoutCreateInfo setInfo = {VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO};
      setInfo.bindingCount = 2;
      setInfo.pBindings = bindings;
      if (!Check(vkCreateDescriptorSetLayout(device, &setInfo, nullptr, &setLayout), "creating the descriptor layout")) return false;

      const VkPushConstantRange range = {VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT, 0, sizeof(DrawConstants)};
      VkPipelineLayoutCreateInfo layoutInfo = {VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};
      layoutInfo.setLayoutCount = 1;
      layoutInfo.pSetLayouts = &setLayout;
      layoutInfo.pushConstantRangeCount = 1;
      layoutInfo.pPushConstantRanges = &range;
      if (!Check(vkCreatePipelineLayout(device, &layoutInfo, nullptr, &pipelineLayout), "creating the pipeline layout")) return false;

      VkShaderModuleCreateInfo moduleInfo = {VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO};
      moduleInfo.codeSize = sizeof(NativeVertexSPIRV);
      moduleInfo.pCode = NativeVertexSPIRV;
      if (!Check(vkCreateShaderModule(device, &moduleInfo, nullptr, &vertexModule), "loading the vertex shader")) return false;
      moduleInfo.codeSize = sizeof(NativeFragmentSPIRV);
      moduleInfo.pCode = NativeFragmentSPIRV;
      if (!Check(vkCreateShaderModule(device, &moduleInfo, nullptr, &fragmentModule), "loading the fragment shader")) return false;

      const VkSamplerAddressMode modes[3] = {VK_SAMPLER_ADDRESS_MODE_REPEAT, VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE,
                                             VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_BORDER};
      for (UINT i = 0; i < 6; ++i) {
        VkSamplerCreateInfo info = {VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO};
        info.magFilter = info.minFilter = i < 3 ? VK_FILTER_NEAREST : VK_FILTER_LINEAR;
        info.mipmapMode = VK_SAMPLER_MIPMAP_MODE_NEAREST;
        info.addressModeU = info.addressModeV = info.addressModeW = modes[i % 3];
        info.borderColor = VK_BORDER_COLOR_FLOAT_OPAQUE_BLACK;
        if (!Check(vkCreateSampler(device, &info, nullptr, &samplers[i]), "creating a sampler")) return false;
      }
      return true;
    }

    bool CreateFrames() {
      for (Frame& frame : frames) {
        VkCommandPoolCreateInfo poolInfo = {VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO};
        poolInfo.flags = VK_COMMAND_POOL_CREATE_TRANSIENT_BIT;
        poolInfo.queueFamilyIndex = queueFamily;
        if (!Check(vkCreateCommandPool(device, &poolInfo, nullptr, &frame.pool), "creating a command pool")) return false;
        VkCommandBufferAllocateInfo bufferInfo = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO};
        bufferInfo.commandPool = frame.pool;
        bufferInfo.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
        bufferInfo.commandBufferCount = 1;
        if (!Check(vkAllocateCommandBuffers(device, &bufferInfo, &frame.commands), "allocating a command buffer")) return false;
        VkFenceCreateInfo fenceInfo = {VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
        fenceInfo.flags = VK_FENCE_CREATE_SIGNALED_BIT;
        if (!Check(vkCreateFence(device, &fenceInfo, nullptr, &frame.fence), "creating a fence")) return false;
        VkSemaphoreCreateInfo semaphoreInfo = {VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO};
        if (!Check(vkCreateSemaphore(device, &semaphoreInfo, nullptr, &frame.acquired), "creating a semaphore")) return false;
      }
      return true;
    }

    HRESULT Initialize(HWND handle, UINT w, UINT h, const char* displayDevice, bool uncappedFrames) override {
      window = handle;
      if (g_host->version >= 6) {
        directEnabled = g_host->SettingBool(kName, "DirectPresent");
        cacheEnabled = g_host->SettingBool(kName, "PipelineCache");
        presentRate = unsigned(g_host->SettingInt(kName, "PresentationRate"));
      }
      if (!LoadInstance()) return E_FAIL;
      VkWin32SurfaceCreateInfoKHR surfaceInfo = {VK_STRUCTURE_TYPE_WIN32_SURFACE_CREATE_INFO_KHR};
      surfaceInfo.hinstance = GetModuleHandleA(nullptr);
      surfaceInfo.hwnd = window;
      if (!Check(vkCreateWin32SurfaceKHR(instance, &surfaceInfo, nullptr, &surface), "creating the window surface")) return E_FAIL;
      if (!PickDevice(displayDevice) || !CreateDevice()) return E_FAIL;
      const std::vector<std::uint64_t> warmKeys = LoadPipelineCache();
      if (!PickDepthFormat() || !CreateRenderPasses() || !CreatePipelineObjects() || !CreateFrames() || !BeginFrame()) return E_FAIL;
      if (!CreateImage(white, 1, 1, colorFormat, VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT, VK_IMAGE_ASPECT_COLOR_BIT)) return E_FAIL;
      const std::uint32_t pixel = 0xFFFFFFFFu;
      UploadImage(white, &pixel, 1, 0, 0, 1, 1);
      uncapped = uncappedFrames;
      if (uncapped && presentRate) {
        LARGE_INTEGER hz;
        QueryPerformanceFrequency(&hz);
        period = hz.QuadPart / presentRate;
        groupLimit = 4;
        directEnabled = false;
      }
      if (!CreateScene(w, h) || !RecreateSwapchain()) return E_FAIL;
      if (lost) return E_FAIL;
      if (!depthSampled) g_host->Log("%s: no Vulkan depth format shaders can read; no graphics effects", kName);
      if (fastEnabled) {
        CreateFastObjects();
        if (spritesReady) fast = this;
        g_host->Log("%s: indexed sprites %s", kName, spritesReady ? "on" : "off");
      }
      Prewarm(warmKeys);
      active = true;
      g_host->Log("%s: direct presentation %s", kName, directEnabled && directCapable ? "on" : directEnabled ? "unavailable" : "off");
      return S_OK;
    }

    // Sprite instancing, advertised only once all of its objects exist.
    void CreateFastObjects() {
      if (!descriptorIndexing) {
        g_host->Log("%s: Vulkan sprite instancing needs descriptor indexing; sprites draw one by one", kName);
        return;
      }
      const VkDescriptorSetLayoutBinding instanceBinding = {0, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER_DYNAMIC, 1, VK_SHADER_STAGE_VERTEX_BIT, nullptr};
      VkDescriptorSetLayoutCreateInfo setInfo = {VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO};
      setInfo.bindingCount = 1;
      setInfo.pBindings = &instanceBinding;
      if (!Check(vkCreateDescriptorSetLayout(device, &setInfo, nullptr, &instanceLayout), "creating the instance layout")) return;
      VkDescriptorSetLayoutBinding bindings[2] = {
          {0, VK_DESCRIPTOR_TYPE_SAMPLER, 6, VK_SHADER_STAGE_FRAGMENT_BIT, samplers},
          {1, VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, SpriteTextureSlots, VK_SHADER_STAGE_FRAGMENT_BIT, nullptr},
      };
      const VkDescriptorBindingFlagsEXT bindingFlags[2] = {
          0, VK_DESCRIPTOR_BINDING_PARTIALLY_BOUND_BIT_EXT | VK_DESCRIPTOR_BINDING_UPDATE_AFTER_BIND_BIT_EXT |
                 VK_DESCRIPTOR_BINDING_UPDATE_UNUSED_WHILE_PENDING_BIT_EXT};
      VkDescriptorSetLayoutBindingFlagsCreateInfoEXT flagsInfo = {VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_BINDING_FLAGS_CREATE_INFO_EXT};
      flagsInfo.bindingCount = 2;
      flagsInfo.pBindingFlags = bindingFlags;
      VkDescriptorSetLayoutCreateInfo bindlessInfo = {VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO};
      bindlessInfo.pNext = &flagsInfo;
      bindlessInfo.flags = VK_DESCRIPTOR_SET_LAYOUT_CREATE_UPDATE_AFTER_BIND_POOL_BIT_EXT;
      bindlessInfo.bindingCount = 2;
      bindlessInfo.pBindings = bindings;
      if (!Check(vkCreateDescriptorSetLayout(device, &bindlessInfo, nullptr, &bindlessLayout), "creating the sprite texture layout")) return;
      const VkPushConstantRange range = {VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT, 0, sizeof(DrawConstants)};
      const VkDescriptorSetLayout spriteSets[3] = {setLayout, instanceLayout, bindlessLayout};
      VkPipelineLayoutCreateInfo layoutInfo = {VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};
      layoutInfo.setLayoutCount = 3;
      layoutInfo.pSetLayouts = spriteSets;
      layoutInfo.pushConstantRangeCount = 1;
      layoutInfo.pPushConstantRanges = &range;
      if (!Check(vkCreatePipelineLayout(device, &layoutInfo, nullptr, &spriteLayout), "creating the sprite layout") ||
          !CreateModule(FastSpriteVertexSPIRV, sizeof(FastSpriteVertexSPIRV), spriteVertexModule) ||
          !CreateModule(FastSpriteFragmentSPIRV, sizeof(FastSpriteFragmentSPIRV), spriteFragmentModule))
        return;
      const VkDescriptorPoolSize sizes[2] = {{VK_DESCRIPTOR_TYPE_SAMPLER, 6}, {VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, SpriteTextureSlots}};
      VkDescriptorPoolCreateInfo poolInfo = {VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO};
      poolInfo.flags = VK_DESCRIPTOR_POOL_CREATE_UPDATE_AFTER_BIND_BIT_EXT;
      poolInfo.maxSets = 1;
      poolInfo.poolSizeCount = 2;
      poolInfo.pPoolSizes = sizes;
      if (!Check(vkCreateDescriptorPool(device, &poolInfo, nullptr, &bindlessPool), "creating the sprite texture pool")) return;
      VkDescriptorSetAllocateInfo allocate = {VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO};
      allocate.descriptorPool = bindlessPool;
      allocate.descriptorSetCount = 1;
      allocate.pSetLayouts = &bindlessLayout;
      if (!Check(vkAllocateDescriptorSets(device, &allocate, &bindlessSet), "allocating the sprite textures")) return;
      spritesReady = Slot(white) >= 0;
    }

    bool CreateModule(const std::uint32_t* code, std::size_t size, VkShaderModule& module) {
      VkShaderModuleCreateInfo info = {VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO};
      info.codeSize = size;
      info.pCode = code;
      return Check(vkCreateShaderModule(device, &info, nullptr, &module), "loading a FastDraw shader");
    }

    // ---- Memory ----

    int MemoryType(uint32_t bits, VkMemoryPropertyFlags flags) const {
      for (uint32_t i = 0; i < memoryProperties.memoryTypeCount; ++i)
        if ((bits & (1u << i)) && (memoryProperties.memoryTypes[i].propertyFlags & flags) == flags) return int(i);
      return -1;
    }

    bool Carve(int index, const VkMemoryRequirements& requirements, Allocation& out) {
      VkDeviceSize start;
      if (!TakeRange(blocks[index].free, requirements.size, requirements.alignment, start)) return false;
      out = {blocks[index].memory, start, requirements.size, index};
      return true;
    }

    // Images share 32 MB blocks: drivers allow only a few thousand allocations, and the game keeps thousands of textures.
    bool Allocate(const VkMemoryRequirements& requirements, Allocation& out) {
      int type = MemoryType(requirements.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
      if (type < 0) type = MemoryType(requirements.memoryTypeBits, 0);
      if (type < 0) return false;
      VkMemoryAllocateInfo info = {VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
      info.memoryTypeIndex = uint32_t(type);
      if (requirements.size > blockSize / 4) {
        info.allocationSize = requirements.size;
        out = {};
        return Check(vkAllocateMemory(device, &info, nullptr, &out.memory), "allocating image memory");
      }
      for (std::size_t i = 0; i < blocks.size(); ++i)
        if (blocks[i].type == uint32_t(type) && Carve(int(i), requirements, out)) return true;
      info.allocationSize = blockSize;
      VkDeviceMemory memory = VK_NULL_HANDLE;
      if (!Check(vkAllocateMemory(device, &info, nullptr, &memory), "allocating image memory")) return false;
      blocks.push_back({memory, uint32_t(type), {{0, blockSize}}});
      return Carve(int(blocks.size() - 1), requirements, out);
    }

    void Free(Allocation& allocation) {
      if (allocation.block < 0) {
        if (allocation.memory) vkFreeMemory(device, allocation.memory, nullptr);
      } else {
        ReturnRange(blocks[allocation.block].free, allocation.offset, allocation.size);
      }
      allocation = {};
    }

    // A mapped host-visible buffer: coherent, or for `readback` cached when the GPU has such memory (the caller
    // invalidates it), which the CPU reads several times faster than uncached memory.
    bool CreateBuffer(VkDeviceSize size, VkBufferUsageFlags usage, VkBuffer& buffer, VkDeviceMemory& memory, void** mapped, bool readback = false) {
      VkBufferCreateInfo info = {VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
      info.size = size;
      info.usage = usage;
      info.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
      if (!Check(vkCreateBuffer(device, &info, nullptr, &buffer), "creating a buffer")) return false;
      VkMemoryRequirements requirements;
      vkGetBufferMemoryRequirements(device, buffer, &requirements);
      int type = readback ? MemoryType(requirements.memoryTypeBits, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_CACHED_BIT) : -1;
      if (type < 0) type = MemoryType(requirements.memoryTypeBits, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
      VkMemoryAllocateInfo allocateInfo = {VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
      allocateInfo.allocationSize = requirements.size;
      allocateInfo.memoryTypeIndex = uint32_t(type);
      if (type < 0 || !Check(vkAllocateMemory(device, &allocateInfo, nullptr, &memory), "allocating buffer memory") ||
          !Check(vkBindBufferMemory(device, buffer, memory, 0), "binding buffer memory") ||
          !Check(vkMapMemory(device, memory, 0, VK_WHOLE_SIZE, 0, mapped), "mapping buffer memory")) {
        if (memory) vkFreeMemory(device, memory, nullptr);
        vkDestroyBuffer(device, buffer, nullptr);
        buffer = VK_NULL_HANDLE;
        memory = VK_NULL_HANDLE;
        return false;
      }
      return true;
    }

    void DestroyPage(Page& page) {
      if (page.buffer) vkDestroyBuffer(device, page.buffer, nullptr);
      if (page.memory) vkFreeMemory(device, page.memory, nullptr);
      page = {};
    }

    struct Stream {
      VkBuffer buffer;
      VkDeviceSize offset;
      std::uint8_t* cpu;
    };
    // `size` bytes of this frame's stream memory, valid until its fence passes.
    bool AllocateStream(VkDeviceSize size, Stream& out, VkDeviceSize alignment = 16) {
      Frame& frame = frames[frameIndex];
      for (Page& page : frame.pages) {
        const VkDeviceSize offset = Align(page.used, alignment);
        if (offset + size <= page.size) {
          page.used = offset + size;
          out = {page.buffer, offset, page.cpu + offset};
          return true;
        }
      }
      Page page;
      page.size = std::max(pageSize, Align(size, 16));
      void* mapped = nullptr;
      if (!CreateBuffer(page.size,
                        VK_BUFFER_USAGE_VERTEX_BUFFER_BIT | VK_BUFFER_USAGE_INDEX_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_SRC_BIT |
                            VK_BUFFER_USAGE_STORAGE_BUFFER_BIT,
                        page.buffer, page.memory, &mapped)) {
        return false;
      }
      page.cpu = static_cast<std::uint8_t*>(mapped);
      page.used = size;
      out = {page.buffer, 0, page.cpu};
      frame.pages.push_back(page);
      return true;
    }

    // ---- Images ----

    bool CreateView(Image& image, VkFormat format) {
      VkImageViewCreateInfo viewInfo = {VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
      viewInfo.image = image.image;
      viewInfo.viewType = VK_IMAGE_VIEW_TYPE_2D;
      viewInfo.format = format;
      viewInfo.subresourceRange = {image.aspect, 0, 1, 0, 1};  // attachment views cover every aspect of their format
      return Check(vkCreateImageView(device, &viewInfo, nullptr, &image.view), "creating an image view");
    }

    bool CreateImage(Image& image, UINT w, UINT h, VkFormat format, VkImageUsageFlags usage, VkImageAspectFlags aspect) {
      VkImageCreateInfo info = {VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
      info.imageType = VK_IMAGE_TYPE_2D;
      info.format = format;
      info.extent = {w, h, 1};
      info.mipLevels = 1;
      info.arrayLayers = 1;
      info.samples = VK_SAMPLE_COUNT_1_BIT;
      info.tiling = VK_IMAGE_TILING_OPTIMAL;
      info.usage = usage;
      info.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
      info.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
      image = {};
      image.width = w;
      image.height = h;
      image.aspect = aspect;
      if (!Check(vkCreateImage(device, &info, nullptr, &image.image), "creating an image")) return false;
      VkMemoryRequirements requirements;
      vkGetImageMemoryRequirements(device, image.image, &requirements);
      if (!Allocate(requirements, image.memory) ||
          !Check(vkBindImageMemory(device, image.image, image.memory.memory, image.memory.offset), "binding image memory")) {
        DestroyImage(image);
        return false;
      }
      if (!CreateView(image, format)) {
        DestroyImage(image);
        return false;
      }
      return true;
    }

    bool CreateFramebuffer(Image& color, Image* depthImage) {
      const VkImageView views[2] = {color.view, depthImage ? depthImage->view : VK_NULL_HANDLE};
      VkFramebufferCreateInfo info = {VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO};
      info.renderPass = depthImage ? scenePass : texturePass;
      info.attachmentCount = depthImage ? 2 : 1;
      info.pAttachments = views;
      info.width = color.width;
      info.height = color.height;
      info.layers = 1;
      return Check(vkCreateFramebuffer(device, &info, nullptr, &color.framebuffer), "creating a framebuffer");
    }

    void DestroyImage(Image& image) {
      // A world callback may have been given it (RenderLayer keeps per-handle data): no pending frame uses it.
      if (image.image || image.view) RendererCore_NativeImageDestroyed(std::uint64_t(image.image), std::uint64_t(image.view));
      if (image.slot >= 0) freeSlots.push_back(image.slot);  // no pending frame samples it: its owner was retired
      if (image.framebuffer) vkDestroyFramebuffer(device, image.framebuffer, nullptr);
      if (image.view) {
        ForgetSets(image.view);
        vkDestroyImageView(device, image.view, nullptr);
      }
      if (image.image) vkDestroyImage(device, image.image, nullptr);
      Free(image.memory);
      image = {};
    }

    // A layout change, or an ordering barrier for a write after anything: never inside a render pass.
    void Transition(Image& image, VkImageLayout layout) {
      if (image.layout == layout && (layout == VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL || layout == VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL)) return;
      EndPass();
      // A just-acquired swapchain image: the barrier chains to the submission's wait on the acquire (acquireStages).
      const VkPipelineStageFlags after = image.presentable && image.layout == VK_IMAGE_LAYOUT_UNDEFINED ? acquireStages : 0;
      Barrier(image.image, image.aspect, image.layout, layout, after);
      image.layout = layout;
    }

    static constexpr VkPipelineStageFlags acquireStages = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT | VK_PIPELINE_STAGE_TRANSFER_BIT;

    void Barrier(VkImage image, VkImageAspectFlags aspect, VkImageLayout from, VkImageLayout to, VkPipelineStageFlags after = 0) {
      Scope source = LayoutScope(from, false);
      const Scope destination = LayoutScope(to, true);
      if (after) source.stage = after;
      VkImageMemoryBarrier barrier = {VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
      barrier.srcAccessMask = source.access;
      barrier.dstAccessMask = destination.access;
      barrier.oldLayout = from;
      barrier.newLayout = to;
      barrier.srcQueueFamilyIndex = barrier.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
      barrier.image = image;
      barrier.subresourceRange = {aspect, 0, 1, 0, 1};
      vkCmdPipelineBarrier(Commands(), source.stage, destination.stage, 0, 0, nullptr, 0, nullptr, 1, &barrier);
    }

    VkCommandBuffer Commands() const { return frames[frameIndex].commands; }

    void ClearImage(Image& image, const VkClearColorValue& color) {
      Transition(image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
      const VkImageSubresourceRange range = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
      vkCmdClearColorImage(Commands(), image.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &color, 1, &range);
    }

    // The scene (opaque black, as the DX9 back buffer starts), its depth buffer and their framebuffer.
    bool CreateScene(UINT w, UINT h) {
      if (!CreateImage(scene, w, h, colorFormat,
                       VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT,
                       VK_IMAGE_ASPECT_COLOR_BIT) ||
          !CreateImage(depth, w, h, depthFormat,
                       VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT | (depthSampled ? VK_IMAGE_USAGE_SAMPLED_BIT : 0), DepthAspect()) ||
          !CreateFramebuffer(scene, &depth)) {
        g_host->Log("%s: cannot allocate the Vulkan scene %ux%u", kName, w, h);
        return false;
      }
      width = w;
      height = h;
      ClearImage(scene, {{0.0f, 0.0f, 0.0f, 1.0f}});
      return true;
    }

    // ---- Frames ----

    bool BeginFrame() {
      Frame& frame = frames[frameIndex];
      if (!Check(vkWaitForFences(device, 1, &frame.fence, VK_TRUE, UINT64_MAX), "waiting for a frame")) return false;
      completed += frame.renders;
      frame.renders = 0;
      const auto now = GetTickCount64();
      if (!windowStart) windowStart = now;
      if (now - windowStart >= 1000) {
        const double scale = 1000.0 / (now - windowStart);
        RendererCore_PublishGpuFps(static_cast<float>(completed * scale));
        if (GetEnvironmentVariableA("RENDERERVULKAN_STATS", nullptr, 0))
          g_host->Log("%s: completed %.1f FPS, presented %.1f FPS", kName, completed * scale, presented * scale);
        windowStart = now;
        completed = presented = 0;
      }
      for (Image* texture : frame.retired) {
        DestroyImage(*texture);
        delete texture;
      }
      frame.retired.clear();
      chunk.cursor = 2 * instanceRange;  // the chunk belonged to the frame that just finished: take a new one
      for (Page& page : frame.pages) page.used = 0;
      if (!Check(vkResetCommandPool(device, frame.pool, 0), "resetting a command pool")) return false;
      VkCommandBufferBeginInfo info = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
      info.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
      if (!Check(vkBeginCommandBuffer(frame.commands, &info), "beginning a command buffer")) return false;
      recording = true;
      passOpen = false;
      boundPipeline = VK_NULL_HANDLE;
      boundSet = VK_NULL_HANDLE;
      constantsPushed = false;
      return true;
    }

    // Only once the GPU is idle (RecreateSwapchain, Resize, teardown): a direct frame may have handed them out.
    void DestroySwapTargets() {
      for (Image& target : swapTargets) {
        if (target.framebuffer) vkDestroyFramebuffer(device, target.framebuffer, nullptr);
        if (target.view) {
          RendererCore_NativeImageDestroyed(0, std::uint64_t(target.view));
          vkDestroyImageView(device, target.view, nullptr);
        }
        target.framebuffer = VK_NULL_HANDLE;
        target.view = VK_NULL_HANDLE;
      }
    }

    // Views and framebuffers (with the scene's depth) for drawing straight into the swapchain images; none while
    // the window and the scene differ in size (the scene is then scaled into the window).
    bool CreateSwapTargets() {
      if (!directCapable || swapExtent.width != width || swapExtent.height != height || !depth.view) return true;
      for (Image& target : swapTargets)
        if (!CreateView(target, colorFormat) || !CreateFramebuffer(target, &depth)) {
          DestroySwapTargets();
          directCapable = false;
          return false;
        }
      return true;
    }

    void DestroySwapchain(VkSwapchainKHR old) {
      for (VkSemaphore semaphore : swapDone) vkDestroySemaphore(device, semaphore, nullptr);
      swapDone.clear();
      DestroySwapTargets();
      for (const Image& target : swapTargets) RendererCore_NativeImageDestroyed(std::uint64_t(target.image), 0);
      swapTargets.clear();
      if (old) vkDestroySwapchainKHR(device, old, nullptr);
    }

    // Sized to the window's client area; none while it is minimized (Present then only submits).
    bool RecreateSwapchain() {
      vkDeviceWaitIdle(device);
      VkSurfaceCapabilitiesKHR caps;
      if (!Check(vkGetPhysicalDeviceSurfaceCapabilitiesKHR(physical, surface, &caps), "reading the surface")) return false;
      VkExtent2D extent = caps.currentExtent;
      if (extent.width == 0xFFFFFFFFu) {
        RECT client = {};
        GetClientRect(window, &client);
        extent = {UINT(client.right), UINT(client.bottom)};
        extent.width = std::clamp(extent.width, caps.minImageExtent.width, caps.maxImageExtent.width);
        extent.height = std::clamp(extent.height, caps.minImageExtent.height, caps.maxImageExtent.height);
      }
      VkSwapchainKHR old = swapchain;
      swapchain = VK_NULL_HANDLE;
      if (!extent.width || !extent.height) {
        DestroySwapchain(old);
        return true;
      }
      if (!(caps.supportedUsageFlags & VK_IMAGE_USAGE_TRANSFER_DST_BIT)) {
        DestroySwapchain(old);
        g_host->Log("%s: the Vulkan window surface cannot be copied to", kName);
        return false;
      }

      uint32_t count = 0;
      vkGetPhysicalDeviceSurfaceFormatsKHR(physical, surface, &count, nullptr);
      std::vector<VkSurfaceFormatKHR> formats(count);
      vkGetPhysicalDeviceSurfaceFormatsKHR(physical, surface, &count, formats.data());
      if (formats.empty()) {
        DestroySwapchain(old);
        return false;
      }
      VkSurfaceFormatKHR format = formats[0];
      for (VkFormat wanted : {VK_FORMAT_B8G8R8A8_UNORM, VK_FORMAT_R8G8B8A8_UNORM}) {
        auto found = std::find_if(formats.begin(), formats.end(), [&](const VkSurfaceFormatKHR& f) { return f.format == wanted; });
        if (found != formats.end()) {
          format = *found;
          break;
        }
      }

      vkGetPhysicalDeviceSurfacePresentModesKHR(physical, surface, &count, nullptr);
      std::vector<VkPresentModeKHR> modes(count);
      vkGetPhysicalDeviceSurfacePresentModesKHR(physical, surface, &count, modes.data());
      VkPresentModeKHR mode = VK_PRESENT_MODE_FIFO_KHR;
      if (uncapped) {
        for (VkPresentModeKHR wanted : {VK_PRESENT_MODE_MAILBOX_KHR, VK_PRESENT_MODE_IMMEDIATE_KHR}) {
          if (std::find(modes.begin(), modes.end(), wanted) != modes.end()) {
            mode = wanted;
            break;
          }
        }
      }

      VkSwapchainCreateInfoKHR info = {VK_STRUCTURE_TYPE_SWAPCHAIN_CREATE_INFO_KHR};
      info.surface = surface;
      info.minImageCount = caps.maxImageCount ? std::min(caps.minImageCount + 1, caps.maxImageCount) : caps.minImageCount + 1;
      info.imageFormat = format.format;
      info.imageColorSpace = format.colorSpace;
      info.imageExtent = extent;
      info.imageArrayLayers = 1;
      // Direct presentation draws into the images, which ReadScene copies from: the scene's format and size.
      const VkImageUsageFlags directUsage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT;
      directCapable = directEnabled && format.format == colorFormat && (caps.supportedUsageFlags & directUsage) == directUsage;
      info.imageUsage = VK_IMAGE_USAGE_TRANSFER_DST_BIT | (directCapable ? directUsage : 0);
      info.imageSharingMode = VK_SHARING_MODE_EXCLUSIVE;
      info.preTransform = (caps.supportedTransforms & VK_SURFACE_TRANSFORM_IDENTITY_BIT_KHR) ? VK_SURFACE_TRANSFORM_IDENTITY_BIT_KHR : caps.currentTransform;
      info.compositeAlpha = VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR;
      if (!(caps.supportedCompositeAlpha & VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR)) {
        for (uint32_t bit = 1; bit <= VK_COMPOSITE_ALPHA_INHERIT_BIT_KHR; bit <<= 1)
          if (caps.supportedCompositeAlpha & bit) {
            info.compositeAlpha = VkCompositeAlphaFlagBitsKHR(bit);
            break;
          }
      }
      info.presentMode = mode;
      info.clipped = VK_TRUE;
      info.oldSwapchain = old;
      const VkResult result = vkCreateSwapchainKHR(device, &info, nullptr, &swapchain);
      DestroySwapchain(old);
      if (!Check(result, "creating the swapchain")) {
        swapchain = VK_NULL_HANDLE;
        return false;
      }
      vkGetSwapchainImagesKHR(device, swapchain, &count, nullptr);
      std::vector<VkImage> images(count);
      vkGetSwapchainImagesKHR(device, swapchain, &count, images.data());
      swapTargets.assign(count, Image{});
      for (uint32_t i = 0; i < count; ++i) {
        swapTargets[i].image = images[i];
        swapTargets[i].width = extent.width;
        swapTargets[i].height = extent.height;
        swapTargets[i].presentable = true;
      }
      swapDone.resize(count);
      for (VkSemaphore& semaphore : swapDone) {
        VkSemaphoreCreateInfo semaphoreInfo = {VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO};
        if (!Check(vkCreateSemaphore(device, &semaphoreInfo, nullptr, &semaphore), "creating a semaphore")) return false;
      }
      swapExtent = extent;
      swapFormat = format.format;
      swapDirty = false;
      CreateSwapTargets();
      return true;
    }

    // Acquires the next swapchain image into heldIndex; the next submission waits for it. False when none can be.
    bool Acquire() {
      for (int attempt = 0; attempt < 2; ++attempt) {
        if (swapDirty && !RecreateSwapchain()) return false;
        if (!swapchain) {
          swapDirty = true;  // minimized: try again next frame
          return false;
        }
        const VkResult result = vkAcquireNextImageKHR(device, swapchain, UINT64_MAX, frames[frameIndex].acquired, VK_NULL_HANDLE, &heldIndex);
        if (result == VK_ERROR_OUT_OF_DATE_KHR) {
          swapDirty = true;
          continue;
        }
        if (!Check(result, "acquiring a swapchain image")) return false;
        if (result == VK_SUBOPTIMAL_KHR) swapDirty = true;
        swapTargets[heldIndex].layout = VK_IMAGE_LAYOUT_UNDEFINED;
        pendingWait = frames[frameIndex].acquired;
        swapHeld = true;
        return true;
      }
      return false;
    }

    // The image this frame draws its scene into, chosen at its first scene operation: the acquired swapchain image
    // when that operation clears the color (nothing earlier is kept) and it matches the scene, else the scene.
    Image& SceneImage(bool clearing = false) {
      if (sceneDecided) return *sceneTarget;
      sceneDecided = true;
      sceneTarget = &scene;
      if (!clearing) {
        // This frame reads what the previous one drew; if that went straight to the swapchain it is gone. Later
        // frames keep the scene so the content carries over.
        if (sceneStale) sceneHold = 2 * FrameCount + 30;
        return scene;
      }
      if (directCapable && !sceneHold && !swapDirty && swapchain && swapExtent.width == width && swapExtent.height == height && Acquire() &&
          swapTargets[heldIndex].framebuffer)
        sceneTarget = &swapTargets[heldIndex];
      return *sceneTarget;
    }

    // Records the end of a presented frame into the held swapchain image: its layout change when drawn into
    // directly, else the scene's copy. False when nothing can be presented.
    bool RecordPresent() {
      if (!swapHeld && !Acquire()) return false;
      Image& target = swapTargets[heldIndex];
      if (sceneTarget != &target) {
        Transition(scene, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
        Transition(target, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
        VkImageBlit blit = {};
        blit.srcSubresource = blit.dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
        blit.srcOffsets[1] = {int32_t(width), int32_t(height), 1};
        blit.dstOffsets[1] = {int32_t(target.width), int32_t(target.height), 1};
        // A plain copy when nothing is scaled or swizzled.
        if (target.width == width && target.height == height && swapFormat == colorFormat) {
          VkImageCopy copy = {};
          copy.srcSubresource = copy.dstSubresource = blit.srcSubresource;
          copy.extent = {width, height, 1};
          vkCmdCopyImage(Commands(), scene.image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, target.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &copy);
        } else {
          vkCmdBlitImage(Commands(), scene.image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, target.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &blit,
                         VK_FILTER_LINEAR);
        }
      }
      Transition(target, VK_IMAGE_LAYOUT_PRESENT_SRC_KHR);
      return true;
    }

    // Submits the frame (presenting it when asked) and starts recording the next one.
    bool Submit(bool present) {
      if (lost || !recording) return false;
      EndPass();
      const bool presenting = present && RecordPresent();
      const uint32_t imageIndex = heldIndex;
      if (lost) return false;
      Frame& frame = frames[frameIndex];
      recording = false;
      if (!Check(vkEndCommandBuffer(frame.commands), "closing a command buffer")) return false;
      if (!Check(vkResetFences(device, 1, &frame.fence), "resetting a fence")) return false;
      VkSubmitInfo submit = {VK_STRUCTURE_TYPE_SUBMIT_INFO};
      submit.commandBufferCount = 1;
      submit.pCommandBuffers = &frame.commands;
      if (pendingWait) {
        submit.waitSemaphoreCount = 1;
        submit.pWaitSemaphores = &pendingWait;
        submit.pWaitDstStageMask = &acquireStages;
      }
      if (presenting) {
        submit.signalSemaphoreCount = 1;
        submit.pSignalSemaphores = &swapDone[imageIndex];
      }
      if (!Check(vkQueueSubmit(queue, 1, &submit, frame.fence), "submitting a frame")) return false;
      frame.renders = grouped;
      grouped = 0;
      pendingWait = VK_NULL_HANDLE;
      if (present) {
        if (presenting) sceneStale = sceneTarget && sceneTarget != &scene;
        if (sceneHold) --sceneHold;
        sceneDecided = false;
        sceneTarget = nullptr;
        swapHeld = false;
      }
      if (presenting) {
        VkPresentInfoKHR info = {VK_STRUCTURE_TYPE_PRESENT_INFO_KHR};
        info.waitSemaphoreCount = 1;
        info.pWaitSemaphores = &swapDone[imageIndex];
        info.swapchainCount = 1;
        info.pSwapchains = &swapchain;
        info.pImageIndices = &imageIndex;
        const VkResult result = vkQueuePresentKHR(queue, &info);
        lastPresentSucceeded = result == VK_SUCCESS || result == VK_SUBOPTIMAL_KHR;
        if (lastPresentSucceeded) ++presented;
        if (result == VK_ERROR_OUT_OF_DATE_KHR || result == VK_SUBOPTIMAL_KHR) swapDirty = true;
        else if (!Check(result, "presenting")) return false;
      }
      frameIndex = (frameIndex + 1) % FrameCount;
      return BeginFrame();
    }

    HRESULT Present(bool uncappedFrames) override {
      if (uncappedFrames != uncapped) {
        uncapped = uncappedFrames;
        swapDirty = true;
      }
      if (lost || !recording) return DXGI_ERROR_DEVICE_REMOVED;
      if (requestReadback) {
        requestReadback = false;
        sceneHold = 2 * FrameCount + 30;
        if (sceneTarget && sceneTarget != &scene) {
          Transition(*sceneTarget, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
          Transition(scene, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
          VkImageCopy copy = {};
          copy.srcSubresource = copy.dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
          copy.extent = {width, height, 1};
          vkCmdCopyImage(Commands(), sceneTarget->image, sceneTarget->layout, scene.image, scene.layout, 1, &copy);
        }
      }
      ++grouped;
      if (period && uncapped) {
        LARGE_INTEGER now;
        QueryPerformanceCounter(&now);
        if (now.QuadPart < nextPresent) {
          if (grouped >= groupLimit && !Submit(false)) return DXGI_ERROR_DEVICE_REMOVED;
          return S_FALSE;
        }
        nextPresent = now.QuadPart + period;
      }
      lastPresentSucceeded = false;
      if (!Submit(true)) return DXGI_ERROR_DEVICE_REMOVED;
      return lastPresentSucceeded ? S_OK : S_FALSE;
    }

    bool Flush() override {
      if (!Submit(false)) return false;
      return Check(vkDeviceWaitIdle(device), "waiting for the GPU");
    }

    // The window already has its new size. Everything recorded so far runs first: it references the old scene.
    HRESULT Resize(UINT w, UINT h) override {
      if (!Flush()) return DXGI_ERROR_DEVICE_REMOVED;
      // A held swapchain image is dropped with its swapchain (the flush waited for its acquire); the rest of this
      // frame draws into the new scene. The swapchain's framebuffers hold the old depth: rebuilt with the swapchain.
      sceneDecided = swapHeld = false;
      sceneTarget = nullptr;
      DestroySwapTargets();
      swapDirty = true;
      Image oldScene = scene, oldDepth = depth;
      scene = {};
      depth = {};
      if (!CreateScene(w, h)) {
        DestroyImage(scene);
        DestroyImage(depth);
        scene = oldScene;
        depth = oldDepth;
        return E_OUTOFMEMORY;
      }
      DestroyImage(oldScene);
      DestroyImage(oldDepth);
      swapDirty = true;
      return S_OK;
    }

    // ---- Textures ----

    static Image* Texture(const GpuResource* texture) {
      return texture ? static_cast<Image*>(texture->native) : nullptr;
    }

    bool CreateTexture(GpuResource& texture, bool renderTarget) override {
      if (lost || !recording || !texture.width || !texture.height) return false;
      auto* image = new Image;
      const VkImageUsageFlags usage = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT |
                                      (renderTarget ? VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT : 0);
      if (!CreateImage(*image, texture.width, texture.height, colorFormat, usage, VK_IMAGE_ASPECT_COLOR_BIT) ||
          (renderTarget && !CreateFramebuffer(*image, nullptr))) {
        DestroyImage(*image);
        delete image;
        return false;
      }
      // Defined contents (transparent black), as D3D12's committed resources start.
      ClearImage(*image, {{0.0f, 0.0f, 0.0f, 0.0f}});
      textures.insert(image);
      texture.native = image;
      return true;
    }

    void ReleaseTexture(GpuResource& texture) override {
      Image* image = Texture(&texture);
      if (!image) return;
      if (passOpen && passTarget == image) EndPass();
      textures.erase(image);
      frames[frameIndex].retired.push_back(image);  // the frame being recorded may still use it
      texture.native = nullptr;
    }

    void UploadImage(Image& image, const std::uint32_t* pixels, UINT pitch, UINT x, UINT y, UINT w, UINT h) {
      if (lost || !recording || !w || !h || x >= image.width || y >= image.height) return;
      w = std::min(w, image.width - x);
      h = std::min(h, image.height - y);
      Stream staging;
      if (!AllocateStream(VkDeviceSize(w) * h * 4, staging)) return;
      for (UINT row = 0; row < h; ++row) std::memcpy(staging.cpu + SIZE_T(row) * w * 4, pixels + SIZE_T(row) * pitch, SIZE_T(w) * 4);
      Transition(image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
      VkBufferImageCopy region = {};
      region.bufferOffset = staging.offset;
      region.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
      region.imageOffset = {int32_t(x), int32_t(y), 0};
      region.imageExtent = {w, h, 1};
      vkCmdCopyBufferToImage(Commands(), staging.buffer, image.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &region);
    }

    void UploadTexture(GpuResource& texture, const std::uint32_t* pixels, UINT pitch, UINT x, UINT y, UINT w, UINT h) override {
      if (Image* image = Texture(&texture)) UploadImage(*image, pixels, pitch, x, y, w, h);
    }

    void CopyTexture(GpuResource& destinationResource, GpuResource& sourceResource) override {
      Image* destination = Texture(&destinationResource);
      Image* source = Texture(&sourceResource);
      if (lost || !recording || !destination || !source || destination == source) return;
      Transition(*source, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
      Transition(*destination, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
      VkImageCopy region = {};
      region.srcSubresource = region.dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
      region.extent = {std::min(source->width, destination->width), std::min(source->height, destination->height), 1};
      vkCmdCopyImage(Commands(), source->image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, destination->image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1,
                     &region);
    }

    // The scene so far (the swapchain image in a direct frame), through a host-cached buffer kept for the next read.
    std::vector<std::uint32_t> ReadScene() override {
      if (lost || !recording) return {};
      const VkDeviceSize size = VkDeviceSize(width) * height * 4;
      if (size > readSize) {
        if (readBuffer) vkDestroyBuffer(device, readBuffer, nullptr);
        if (readMemory) vkFreeMemory(device, readMemory, nullptr);
        readBuffer = VK_NULL_HANDLE;
        readMemory = VK_NULL_HANDLE;
        readSize = 0;
        if (!CreateBuffer(size, VK_BUFFER_USAGE_TRANSFER_DST_BIT, readBuffer, readMemory, &readMapped, true)) return {};
        readSize = size;
      }
      Image& image = SceneImage();
      // A readback usually comes again soon (screenshots, the locked back buffer): the next frames keep the scene.
      sceneHold = 2 * FrameCount + 30;
      Transition(image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
      VkBufferImageCopy region = {};
      region.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
      region.imageExtent = {width, height, 1};
      vkCmdCopyImageToBuffer(Commands(), image.image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, readBuffer, 1, &region);
      std::vector<std::uint32_t> pixels;
      if (Flush()) {
        const VkMappedMemoryRange range = {VK_STRUCTURE_TYPE_MAPPED_MEMORY_RANGE, nullptr, readMemory, 0, VK_WHOLE_SIZE};
        vkInvalidateMappedMemoryRanges(device, 1, &range);
        pixels.resize(SIZE_T(width) * height);
        std::memcpy(pixels.data(), readMapped, SIZE_T(size));
      }
      return pixels;
    }

    void WriteScene(const std::uint32_t* pixels) override {
      // Every pixel is replaced: like a clear, it may start a direct frame.
      UploadImage(SceneImage(true), pixels, width, 0, 0, width, height);
    }

    // ---- World callbacks (NativeWorld.h) ----

    bool WorldCapable() const { return worldFeatures && depthSampled; }

    bool BeginWorldCallback(NativeWorldContext& context) override {
      if (lost || !recording || !WorldCapable()) return false;
      EndPass();
      Image& target = SceneImage();
      if (!target.view) return false;
      Transition(target, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL);
      context.api = NativeWorldApi_Vulkan;
      context.frameIndex = frameIndex;
      context.frameCount = FrameCount;
      context.instance = std::uint64_t(instance);
      context.physical = std::uint64_t(physical);
      context.device = std::uint64_t(device);
      context.queue = std::uint64_t(queue);
      context.queueFamily = queueFamily;
      context.getInstanceProcAddr = reinterpret_cast<void*>(vkGetInstanceProcAddr);
      context.list = std::uint64_t(Commands());
      context.scene = std::uint64_t(target.image);
      context.sceneView = std::uint64_t(target.view);
      context.sceneFormat = unsigned(colorFormat);
      context.depth = std::uint64_t(depth.image);
      context.depthView = std::uint64_t(depth.view);
      context.depthFormat = unsigned(depthFormat);
      // Image::layout stays the record: a callback that moves the depth writes its new layout here.
      context.depthLayout = reinterpret_cast<unsigned*>(&depth.layout);
      context.apiVersion = deviceVersion;
      context.extensions = deviceExtensions.data();
      context.extensionCount = unsigned(deviceExtensions.size());
      ForgetBindings();
      FullBarrier();
      return true;
    }

    // The callback recorded outside any pass of ours, with its own pipelines, sets and constants; the scene is back in
    // COLOR_ATTACHMENT_OPTIMAL and depth.layout holds the depth's layout. BeginPass sets the viewport and scissor.
    void EndWorldCallback() override {
      passOpen = false;
      ForgetBindings();
      FullBarrier();
    }

    // Orders the callback's attachment writes after the game's draws and the game's next draws after the callback's
    // (render pass instances do not order attachment accesses between each other).
    void FullBarrier() {
      VkMemoryBarrier barrier = {VK_STRUCTURE_TYPE_MEMORY_BARRIER};
      barrier.srcAccessMask = VK_ACCESS_MEMORY_WRITE_BIT;
      barrier.dstAccessMask = VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT;
      vkCmdPipelineBarrier(Commands(), VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 1, &barrier, 0, nullptr, 0,
                           nullptr);
    }

    bool CallbackTexture(GpuResource* texture, std::uint64_t& image, std::uint64_t& view) override {
      if (lost || !recording) return false;
      Image* source = Texture(texture);
      if (!source) source = &white;
      if (!source->view) return false;
      Transition(*source, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
      image = std::uint64_t(source->image);
      view = std::uint64_t(source->view);
      return true;
    }

    // None (0) when effects cannot draw here: RenderLayer_Active stays false.
    NativeWorldApi WorldApi() const override { return WorldCapable() ? NativeWorldApi_Vulkan : NativeWorldApi(0); }

    void ForgetBindings() {
      boundPipeline = VK_NULL_HANDLE;
      boundSet = VK_NULL_HANDLE;
      constantsPushed = false;
    }

    // ---- Drawing ----

    void EndPass() {
      if (!passOpen) return;
      vkCmdEndRenderPass(Commands());
      passOpen = false;
    }

    // Opens the pass drawing into `target` (null: the scene with depth); false for a texture that cannot be one.
    // `clears` (color | depth << 1) opens a pass clearing those attachments at load to `values`.
    bool BeginPass(Image* target, unsigned clears = 0, const VkClearValue* values = nullptr) {
      if (passOpen && passTarget == target && !clears) return true;
      Image& color = target ? *target : SceneImage((clears & 1) != 0);
      if (!color.framebuffer) return false;
      EndPass();
      Transition(color, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL);
      if (!target) Transition(depth, VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL);
      VkRenderPassBeginInfo info = {VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO};
      info.renderPass = target ? (clears & 1 ? textureClearPass : texturePass) : clears ? sceneClearPasses[clears - 1] : scenePass;
      info.framebuffer = color.framebuffer;
      info.renderArea.extent = {color.width, color.height};
      info.clearValueCount = clears ? 2 : 0;
      info.pClearValues = values;
      const VkViewport viewport = {0.0f, 0.0f, float(color.width), float(color.height), 0.0f, 1.0f};
      vkCmdSetViewport(Commands(), 0, 1, &viewport);
      vkCmdSetScissor(Commands(), 0, 1, &info.renderArea);
      vkCmdBeginRenderPass(Commands(), &info, VK_SUBPASS_CONTENTS_INLINE);
      passOpen = true;
      passTarget = target;
      return true;
    }

    void Clear(GpuResource* targetResource, bool color, bool clearDepth, DWORD argb) override {
      if (lost || !recording) return;
      Image* target = Texture(targetResource);
      if (targetResource && !target) return;
      VkClearAttachment attachments[2] = {};
      uint32_t count = 0;
      if (color) {
        attachments[count].aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
        attachments[count].clearValue.color = {{((argb >> 16) & 255) / 255.0f, ((argb >> 8) & 255) / 255.0f, (argb & 255) / 255.0f, (argb >> 24) / 255.0f}};
        ++count;
      }
      if (clearDepth && !target) {
        attachments[count].aspectMask = VK_IMAGE_ASPECT_DEPTH_BIT;
        attachments[count].clearValue.depthStencil = {1.0f, 0};
        ++count;
      }
      if (!count) return;
      // Inside the open pass: an attachment clear. Otherwise the next pass clears at load, which costs no extra
      // pass over the image and lets a frame starting with a scene clear draw straight into the swapchain.
      if (passOpen && passTarget == target) {
        Image& image = target ? *target : *sceneTarget;
        const VkClearRect rect = {{{0, 0}, {image.width, image.height}}, 0, 1};
        vkCmdClearAttachments(Commands(), count, attachments, 1, &rect);
        return;
      }
      const unsigned clears = (color ? 1u : 0u) | (clearDepth && !target ? 2u : 0u);
      const VkClearValue values[2] = {attachments[0].clearValue, {.depthStencil = {1.0f, 0}}};
      BeginPass(target, clears, values);
    }

    VkPipeline Pipeline(std::uint32_t key, D3D_PRIMITIVE_TOPOLOGY topology, UINT stride, Kind kind = Kind::Native) {
      const std::uint64_t cacheKey = key | std::uint64_t(topology) << 32 | std::uint64_t(stride) << 40 | std::uint64_t(kind) << 56;
      auto found = pipelines.find(cacheKey);
      if (found != pipelines.end()) return found->second;

      const bool textureTarget = (key & keyTextureTarget) != 0;
      VkPipelineShaderStageCreateInfo stages[2] = {};
      stages[0].sType = stages[1].sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
      stages[0].stage = VK_SHADER_STAGE_VERTEX_BIT;
      stages[0].module = kind == Kind::Sprite ? spriteVertexModule : vertexModule;
      stages[0].pName = "main";
      stages[1].stage = VK_SHADER_STAGE_FRAGMENT_BIT;
      stages[1].module = kind == Kind::Sprite ? spriteFragmentModule : fragmentModule;
      stages[1].pName = "main";

      const VkVertexInputBindingDescription binding = {0, stride, VK_VERTEX_INPUT_RATE_VERTEX};
      // Without a lightmap the second coordinate set reads the first again. Sprites read their storage buffer.
      const VkVertexInputAttributeDescription attributes[5] = {
          {0, 0, VK_FORMAT_R32G32B32A32_SFLOAT, 0},
          {1, 0, VK_FORMAT_R8G8B8A8_UNORM, 16},
          {2, 0, VK_FORMAT_R8G8B8A8_UNORM, 20},
          {3, 0, VK_FORMAT_R32G32_SFLOAT, 24},
          {4, 0, VK_FORMAT_R32G32_SFLOAT, (key & keyLightmapped) ? 32u : 24u},
      };
      VkPipelineVertexInputStateCreateInfo vertexInput = {VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO};
      if (kind != Kind::Sprite) {
        vertexInput.vertexBindingDescriptionCount = 1;
        vertexInput.pVertexBindingDescriptions = &binding;
        vertexInput.vertexAttributeDescriptionCount = 5;
        vertexInput.pVertexAttributeDescriptions = attributes;
      }

      VkPipelineInputAssemblyStateCreateInfo assembly = {VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO};
      switch (topology) {
        case D3D_PRIMITIVE_TOPOLOGY_POINTLIST: assembly.topology = VK_PRIMITIVE_TOPOLOGY_POINT_LIST; break;
        case D3D_PRIMITIVE_TOPOLOGY_LINELIST: assembly.topology = VK_PRIMITIVE_TOPOLOGY_LINE_LIST; break;
        case D3D_PRIMITIVE_TOPOLOGY_LINESTRIP: assembly.topology = VK_PRIMITIVE_TOPOLOGY_LINE_STRIP; break;
        case D3D_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP: assembly.topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_STRIP; break;
        default: assembly.topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST; break;
      }

      VkPipelineViewportStateCreateInfo viewport = {VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO};
      viewport.viewportCount = viewport.scissorCount = 1;

      // The game's screen space is Vulkan's framebuffer space (y down): D3D's clockwise front faces stay clockwise.
      VkPipelineRasterizationStateCreateInfo raster = {VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO};
      raster.polygonMode = VK_POLYGON_MODE_FILL;
      raster.frontFace = VK_FRONT_FACE_CLOCKWISE;
      raster.lineWidth = 1.0f;
      switch ((key >> keyCullShift) & 3) {
        case D3DCULL_CW: raster.cullMode = VK_CULL_MODE_FRONT_BIT; break;
        case D3DCULL_CCW: raster.cullMode = VK_CULL_MODE_BACK_BIT; break;
        default: raster.cullMode = VK_CULL_MODE_NONE; break;
      }

      VkPipelineMultisampleStateCreateInfo multisample = {VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO};
      multisample.rasterizationSamples = VK_SAMPLE_COUNT_1_BIT;

      VkPipelineDepthStencilStateCreateInfo depthState = {VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO};
      if (!textureTarget && (key & keyZEnable)) {
        const std::uint32_t func = (key >> keyZFuncShift) & 15;
        depthState.depthTestEnable = VK_TRUE;
        depthState.depthWriteEnable = (key & keyZWrite) ? VK_TRUE : VK_FALSE;
        depthState.depthCompareOp = func >= D3DCMP_NEVER && func <= D3DCMP_ALWAYS ? VkCompareOp(func - 1) : VK_COMPARE_OP_LESS_OR_EQUAL;
      }

      VkPipelineColorBlendAttachmentState blend = {};
      blend.colorWriteMask = VK_COLOR_COMPONENT_R_BIT | VK_COLOR_COMPONENT_G_BIT | VK_COLOR_COMPONENT_B_BIT | VK_COLOR_COMPONENT_A_BIT;
      if (key & keyBlend) {
        static constexpr VkBlendOp ops[8] = {VK_BLEND_OP_ADD, VK_BLEND_OP_ADD, VK_BLEND_OP_SUBTRACT, VK_BLEND_OP_REVERSE_SUBTRACT,
                                             VK_BLEND_OP_MIN, VK_BLEND_OP_MAX, VK_BLEND_OP_ADD, VK_BLEND_OP_ADD};
        blend.blendEnable = VK_TRUE;
        blend.srcColorBlendFactor = Blend((key >> keySrcShift) & 15, true, textureTarget);
        blend.dstColorBlendFactor = Blend((key >> keyDstShift) & 15, false, textureTarget);
        blend.srcAlphaBlendFactor = AlphaFactor(blend.srcColorBlendFactor);
        blend.dstAlphaBlendFactor = AlphaFactor(blend.dstColorBlendFactor);
        blend.colorBlendOp = blend.alphaBlendOp = ops[(key >> keyOpShift) & 7];
      }
      VkPipelineColorBlendStateCreateInfo blendState = {VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO};
      blendState.attachmentCount = 1;
      blendState.pAttachments = &blend;
      for (float& constant : blendState.blendConstants) constant = 1.0f;  // D3DRS_BLENDFACTOR's default

      const VkDynamicState dynamics[2] = {VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR};
      VkPipelineDynamicStateCreateInfo dynamic = {VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO};
      dynamic.dynamicStateCount = 2;
      dynamic.pDynamicStates = dynamics;

      VkGraphicsPipelineCreateInfo info = {VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO};
      info.stageCount = 2;
      info.pStages = stages;
      info.pVertexInputState = &vertexInput;
      info.pInputAssemblyState = &assembly;
      info.pViewportState = &viewport;
      info.pRasterizationState = &raster;
      info.pMultisampleState = &multisample;
      info.pDepthStencilState = &depthState;
      info.pColorBlendState = &blendState;
      info.pDynamicState = &dynamic;
      info.layout = kind == Kind::Sprite ? spriteLayout : pipelineLayout;
      info.renderPass = textureTarget ? texturePass : scenePass;
      VkPipeline pipeline = VK_NULL_HANDLE;
      const VkResult result = vkCreateGraphicsPipelines(device, pipelineCache, 1, &info, nullptr, &pipeline);
      if (result != VK_SUCCESS) {
        // Cached as null: a state that cannot be built is tried once, its draws skipped.
        g_host->Log("%s: no Vulkan pipeline for state key 0x%08X (%d); its draws are skipped", kName, key, int(result));
        pipeline = VK_NULL_HANDLE;
        Check(result, "creating a pipeline");
      }
      pipelines.emplace(cacheKey, pipeline);
      return pipeline;
    }

    VkSampler Sampler(std::uint32_t address) const {
      const std::uint32_t mode = address & 0xFF;
      const UINT index = (mode == D3DTADDRESS_CLAMP ? 1 : mode == D3DTADDRESS_BORDER ? 2 : 0) + ((address & 0x100) ? 3 : 0);
      return samplers[index];
    }

    // The persistent set sampling `key`, written once; freed when either view is destroyed (no frame uses it then).
    VkDescriptorSet DescriptorSet(const SetKey& key) {
      auto found = sets.find(key);
      if (found != sets.end()) return found->second.set;
      VkDescriptorSet set = VK_NULL_HANDLE;
      VkDescriptorPool from = VK_NULL_HANDLE;
      VkDescriptorSetAllocateInfo info = {VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO};
      info.descriptorSetCount = 1;
      info.pSetLayouts = &setLayout;
      // Newest pool first: older ones only regain room as textures are destroyed.
      for (auto pool = descriptorPools.rbegin(); pool != descriptorPools.rend() && !from; ++pool) {
        info.descriptorPool = *pool;
        const VkResult result = vkAllocateDescriptorSets(device, &info, &set);
        if (result == VK_SUCCESS) from = *pool;
        else if (result != VK_ERROR_OUT_OF_POOL_MEMORY && result != VK_ERROR_FRAGMENTED_POOL) {
          Check(result, "allocating a descriptor set");
          return VK_NULL_HANDLE;
        }
      }
      if (!from) {
        const VkDescriptorPoolSize size = {VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, setsPerPool * 2};
        VkDescriptorPoolCreateInfo poolInfo = {VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO};
        poolInfo.flags = VK_DESCRIPTOR_POOL_CREATE_FREE_DESCRIPTOR_SET_BIT;
        poolInfo.maxSets = setsPerPool;
        poolInfo.poolSizeCount = 1;
        poolInfo.pPoolSizes = &size;
        if (!Check(vkCreateDescriptorPool(device, &poolInfo, nullptr, &from), "creating a descriptor pool")) return VK_NULL_HANDLE;
        descriptorPools.push_back(from);
        info.descriptorPool = from;
        if (!Check(vkAllocateDescriptorSets(device, &info, &set), "allocating a descriptor set")) return VK_NULL_HANDLE;
      }
      const VkDescriptorImageInfo images[2] = {{key.sampler0, key.view0, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL},
                                               {key.sampler1, key.view1, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL}};
      VkWriteDescriptorSet write = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET};
      write.dstSet = set;
      write.descriptorCount = 2;
      write.descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
      write.pImageInfo = images;
      vkUpdateDescriptorSets(device, 1, &write, 0, nullptr);
      sets.emplace(key, CachedSet{set, from});
      setsByView[key.view0].push_back(key);
      if (key.view1 != key.view0) setsByView[key.view1].push_back(key);
      return set;
    }

    // Frees the sets sampling `view`, which is being destroyed.
    void ForgetSets(VkImageView view) {
      auto found = setsByView.find(view);
      if (found == setsByView.end()) return;
      std::vector<SetKey> keys = std::move(found->second);
      setsByView.erase(found);
      for (const SetKey& key : keys) {
        auto set = sets.find(key);
        if (set == sets.end()) continue;  // listed under both of its views, freed through the other
        if (boundSet == set->second.set) boundSet = VK_NULL_HANDLE;
        vkFreeDescriptorSets(device, set->second.pool, 1, &set->second.set);
        sets.erase(set);
        const VkImageView other = key.view0 == view ? key.view1 : key.view0;
        if (other == view) continue;
        auto list = setsByView.find(other);
        if (list == setsByView.end()) continue;
        list->second.erase(std::remove(list->second.begin(), list->second.end(), key), list->second.end());
        if (list->second.empty()) setsByView.erase(list);
      }
    }

    void Draw(GpuResource* targetResource, D3D_PRIMITIVE_TOPOLOGY topology, UINT count, const void* vertices, UINT vertexCount, UINT stride,
              const std::uint16_t* indices, std::uint32_t key, const DrawConstants& constants, GpuResource* texture0,
              GpuResource* texture1) override {
      if (lost || !recording || !count || !vertexCount || !stride) return;
      Image* target = Texture(targetResource);
      if (targetResource && !target) return;
      // No texture samples white; so does the target itself (a texture cannot be read while drawn into).
      Image* source0 = Texture(texture0);
      Image* source1 = Texture(texture1);
      if (!source0 || source0 == target) source0 = &white;
      if (!source1 || source1 == target) source1 = &white;
      Transition(*source0, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
      Transition(*source1, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);

      const VkPipeline pipeline = Pipeline(key, topology, stride);
      if (!pipeline) return;
      const VkDescriptorSet set = DescriptorSet({source0->view, Sampler(constants.address[0]), source1->view, Sampler(constants.address[1])});
      if (!set) return;
      Stream vertexData, indexData = {};
      const VkDeviceSize vertexBytes = VkDeviceSize(vertexCount) * stride;
      if (!AllocateStream(vertexBytes, vertexData) || (indices && !AllocateStream(VkDeviceSize(count) * 2, indexData))) return;
      std::memcpy(vertexData.cpu, vertices, SIZE_T(vertexBytes));
      if (indices) std::memcpy(indexData.cpu, indices, SIZE_T(count) * 2);

      if (!BeginPass(target)) return;
      const VkCommandBuffer commands = Commands();
      if (boundPipeline != pipeline) {
        vkCmdBindPipeline(commands, VK_PIPELINE_BIND_POINT_GRAPHICS, pipeline);
        boundPipeline = pipeline;
      }
      if (boundSet != set) {
        vkCmdBindDescriptorSets(commands, VK_PIPELINE_BIND_POINT_GRAPHICS, pipelineLayout, 0, 1, &set, 0, nullptr);
        boundSet = set;
      }
      if (!constantsPushed || std::memcmp(&pushed, &constants, sizeof(constants)) != 0) {
        vkCmdPushConstants(commands, pipelineLayout, VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT, 0, sizeof(constants), &constants);
        pushed = constants;
        constantsPushed = true;
      }
      vkCmdBindVertexBuffers(commands, 0, 1, &vertexData.buffer, &vertexData.offset);
      if (indices) {
        vkCmdBindIndexBuffer(commands, indexData.buffer, indexData.offset, VK_INDEX_TYPE_UINT16);
        vkCmdDrawIndexed(commands, count, 1, 0, 0, 0);
      } else {
        vkCmdDraw(commands, count, 1, 0, 0);
      }
    }

    // ---- FastDraw ----

    // Binds set 0 and the constants through `layout`; every layout shares set 0 and the push range, so the
    // native pipeline's tracking stays valid across them.
    void BindCommon(VkPipeline pipeline, VkPipelineLayout layout, VkDescriptorSet set, const DrawConstants& constants) {
      const VkCommandBuffer commands = Commands();
      if (boundPipeline != pipeline) {
        vkCmdBindPipeline(commands, VK_PIPELINE_BIND_POINT_GRAPHICS, pipeline);
        boundPipeline = pipeline;
      }
      if (boundSet != set) {
        vkCmdBindDescriptorSets(commands, VK_PIPELINE_BIND_POINT_GRAPHICS, layout, 0, 1, &set, 0, nullptr);
        boundSet = set;
      }
      if (!constantsPushed || std::memcmp(&pushed, &constants, sizeof(constants)) != 0) {
        vkCmdPushConstants(commands, layout, VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT, 0, sizeof(constants), &constants);
        pushed = constants;
        constantsPushed = true;
      }
    }

    // The dynamic storage descriptor over a stream page, made once for the page's lifetime.
    VkDescriptorSet InstanceSet(VkBuffer buffer) {
      auto found = instanceSets.find(buffer);
      if (found != instanceSets.end()) return found->second;
      VkDescriptorSet set = VK_NULL_HANDLE;
      VkDescriptorSetAllocateInfo info = {VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO};
      info.descriptorSetCount = 1;
      info.pSetLayouts = &instanceLayout;
      VkResult result = VK_ERROR_OUT_OF_POOL_MEMORY;
      if (!instancePools.empty()) {
        info.descriptorPool = instancePools.back();
        result = vkAllocateDescriptorSets(device, &info, &set);
      }
      if (result != VK_SUCCESS) {
        const VkDescriptorPoolSize size = {VK_DESCRIPTOR_TYPE_STORAGE_BUFFER_DYNAMIC, instanceSetsPerPool};
        VkDescriptorPoolCreateInfo poolInfo = {VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO};
        poolInfo.maxSets = instanceSetsPerPool;
        poolInfo.poolSizeCount = 1;
        poolInfo.pPoolSizes = &size;
        VkDescriptorPool pool = VK_NULL_HANDLE;
        if (!Check(vkCreateDescriptorPool(device, &poolInfo, nullptr, &pool), "creating an instance pool")) return VK_NULL_HANDLE;
        instancePools.push_back(pool);
        info.descriptorPool = pool;
        if (!Check(vkAllocateDescriptorSets(device, &info, &set), "allocating an instance set")) return VK_NULL_HANDLE;
      }
      const VkDescriptorBufferInfo bufferInfo = {buffer, 0, instanceRange};
      VkWriteDescriptorSet write = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET};
      write.dstSet = set;
      write.descriptorCount = 1;
      write.descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER_DYNAMIC;
      write.pBufferInfo = &bufferInfo;
      vkUpdateDescriptorSets(device, 1, &write, 0, nullptr);
      instanceSets.emplace(buffer, set);
      return set;
    }

    // Starts a run of instances at the next aligned chunk cursor (a fresh chunk when past instanceRange).
    bool BeginRun(VkDeviceSize& start) {
      start = Align(chunk.cursor, storageAlignment);
      if (start > instanceRange) {
        Stream stream;
        if (!AllocateStream(2 * instanceRange, stream, storageAlignment)) return false;
        const VkDescriptorSet set = InstanceSet(stream.buffer);
        if (!set) return false;
        chunk = {stream.buffer, set, stream.cpu, stream.offset, 0};
        start = 0;
      }
      chunk.cursor = start;
      return true;
    }

    // The image's slot in the sprite texture array, written on first use; -1 when the array is full.
    int Slot(Image& image) {
      if (image.slot >= 0) return image.slot;
      int slot;
      if (!freeSlots.empty()) {
        slot = freeSlots.back();
        freeSlots.pop_back();
      } else if (nextSlot < int(SpriteTextureSlots)) {
        slot = nextSlot++;
      } else {
        return -1;
      }
      // Update-after-bind, unused-while-pending: no submitted or recorded draw indexes a free slot.
      const VkDescriptorImageInfo imageInfo = {VK_NULL_HANDLE, image.view, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
      VkWriteDescriptorSet write = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET};
      write.dstSet = bindlessSet;
      write.dstBinding = 1;
      write.dstArrayElement = uint32_t(slot);
      write.descriptorCount = 1;
      write.descriptorType = VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE;
      write.pImageInfo = &imageInfo;
      vkUpdateDescriptorSets(device, 1, &write, 0, nullptr);
      image.slot = slot;
      return slot;
    }

    bool Sprites(const SpriteQuad* quads, UINT count, std::uint32_t key, const DrawConstants& constants) override {
      if (!spritesReady || lost || !recording || (key & keyTextureTarget)) return false;
      if (!count) return true;
      const VkPipeline pipeline = Pipeline(key, D3D_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP, 0, Kind::Sprite);
      if (!pipeline) return false;
      // Every texture gets a slot before anything is recorded.
      for (UINT i = 0; i < count; ++i) {
        Image* image = Texture(quads[i].texture);
        if (Slot(image ? *image : white) < 0) return false;
      }
      const VkDescriptorSet set = DescriptorSet({white.view, Sampler(constants.address[0]), white.view, Sampler(constants.address[1])});
      if (!set) return false;
      Transition(white, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
      for (UINT i = 0; i < count; ++i)
        if (Image* image = Texture(quads[i].texture)) Transition(*image, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
      if (!BeginPass(nullptr)) return false;
      const VkCommandBuffer commands = Commands();
      BindCommon(pipeline, spriteLayout, set, constants);
      vkCmdBindDescriptorSets(commands, VK_PIPELINE_BIND_POINT_GRAPHICS, spriteLayout, 2, 1, &bindlessSet, 0, nullptr);
      for (UINT done = 0; done < count;) {
        VkDeviceSize start;
        if (!BeginRun(start)) return done > 0;
        const UINT run = std::min<UINT>(count - done, UINT(instanceRange / sizeof(GpuSprite)));
        auto* out = reinterpret_cast<GpuSprite*>(chunk.cpu + start);
        for (UINT i = 0; i < run; ++i) {
          const SpriteQuad& quad = quads[done + i];
          Image* image = Texture(quad.texture);
          std::memcpy(out[i].vertices, quad.vertices, sizeof(quad.vertices));
          out[i].texture[0] = uint32_t((image ? image : &white)->slot);
          out[i].texture[1] = out[i].texture[2] = out[i].texture[3] = 0;
        }
        chunk.cursor = start + VkDeviceSize(run) * sizeof(GpuSprite);
        const uint32_t offset = uint32_t(chunk.offset + start);
        vkCmdBindDescriptorSets(commands, VK_PIPELINE_BIND_POINT_GRAPHICS, spriteLayout, 1, 1, &chunk.set, 1, &offset);
        vkCmdDraw(commands, 4, run, 0, 0);
        done += run;
      }
      return true;
    }

    // StretchRect onto the scene: no blending, depth, fog or alpha test.
    void Blit(GpuResource& source, const RECT& from, const RECT& to) override {
      if (!source.native || !source.width || !source.height) return;
      struct Vertex {
        float x, y, z, rhw;
        DWORD diffuse, specular;
        float u, v;
      };
      const float sw = float(source.width), sh = float(source.height);
      // D3D9 pixel-edge coordinates: the shader's +0.5 lands these on the rectangle borders.
      const float left = float(to.left) - 0.5f, top = float(to.top) - 0.5f;
      const float right = float(to.right) - 0.5f, bottom = float(to.bottom) - 0.5f;
      const Vertex quad[4] = {
          {left, top, 0.0f, 1.0f, 0xFFFFFFFFu, 0, from.left / sw, from.top / sh},
          {right, top, 0.0f, 1.0f, 0xFFFFFFFFu, 0, from.right / sw, from.top / sh},
          {left, bottom, 0.0f, 1.0f, 0xFFFFFFFFu, 0, from.left / sw, from.bottom / sh},
          {right, bottom, 0.0f, 1.0f, 0xFFFFFFFFu, 0, from.right / sw, from.bottom / sh},
      };
      const bool stretched = (from.right - from.left) != (to.right - to.left) || (from.bottom - from.top) != (to.bottom - to.top);
      DrawConstants constants = {};
      constants.targetWidth = float(width);
      constants.targetHeight = float(height);
      constants.stage[0][0] = D3DTOP_SELECTARG1;
      constants.stage[0][1] = D3DTA_TEXTURE;
      constants.stage[0][2] = D3DTA_DIFFUSE;
      constants.stage[0][3] = D3DTOP_SELECTARG1;
      constants.stage[0][4] = D3DTA_TEXTURE;
      constants.stage[0][5] = D3DTA_DIFFUSE;
      constants.stage[1][0] = D3DTOP_DISABLE;
      constants.stage[1][3] = D3DTOP_DISABLE;
      constants.address[0] = D3DTADDRESS_CLAMP | (stretched ? 0x100u : 0u);
      constants.address[1] = D3DTADDRESS_CLAMP;
      constants.alphaFunction = D3DCMP_ALWAYS;
      constants.textureFactor = 0xFFFFFFFFu;
      Draw(nullptr, D3D_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP, 4, quad, 4, sizeof(Vertex), nullptr, std::uint32_t(D3DCULL_NONE) << keyCullShift,
           constants, &source, nullptr);
    }
  };
}

extern "C" __declspec(dllexport) bool RendererVulkan_RequestReadback() {
  requestReadback = active;
  return active;
}

RenderDevice* CreateVulkanDevice() {
  return WrapNativeDevice(new VulkanDevice);
}
