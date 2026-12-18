// Vulkan: the layer on RendererVulkan's device and frame command buffer, through RendererCore's native world callbacks
// (RendererCore/NativeWorld.h: the same points as RendererDX12's world, stage and draw callbacks). They are found by
// name in RendererCore.dll (C exports), so this plugin depends on neither RendererCore nor RendererVulkan.
// reshade::vulkan::device_impl wraps RendererVulkan's VkDevice and command_list_impl the frame's command buffer, so a
// callback's work is recorded into that buffer in order: no second buffer, no extra submission.
//
// Dispatch and extensions: the dispatch table is loaded through vkGetDeviceProcAddr/vkGetInstanceProcAddr as ReShade's
// own vkCreateDevice hook does. glad sets each extension flag from what the physical device offers, not what the
// device enabled: every flag is cleared and only those RendererVulkan enabled (NativeWorldContext::extensions) or that
// are core at its apiVersion are set again, with the core entry points aliased to the extension ones below 1.3.
//
// Private data: ReShade keeps per-object data in a VkPrivateDataSlot. Every VkImage/VkImageView of RendererVulkan's
// that is handed to ReShade (scene, depth, swapchain images in direct frames, game textures, white) is registered the
// first time it is seen, with create infos as RendererVulkan made them, and listed in g_foreign. RendererVulkan calls
// RendererCore_NativeImageDestroyed before destroying one (NativeWorldLayer::forget): its data is freed and the slot
// cleared then, so no stale pointer outlives a handle (handles can be reused afterwards). The release callback runs
// before the device goes away and drops everything.
//
// Render passes: ReShade's Vulkan command list has no bind_render_targets_and_depth_stencil; Bind opens a dynamic
// rendering pass (begin_render_pass) on the target, kept open across draws to the same target, and anything that
// cannot run inside one (barriers, copies, clears, the end of the callback) ends it first (Flush).
// Uniforms: SPIR-V reads them from a uniform buffer: each bind writes them to the slot's upload ring and pushes that
// range (Program.cpp's Vulkan layout). Vertex strides are dynamic state: every buffer binds with vkCmdBindVertexBuffers2.
//
// Upload ring, kept buffers and texture updates follow LayerDX12.cpp: per frame slot, reused once the slot comes round
// (RendererVulkan waits for a slot's fence before recording into it again).
#include "Layer.h"

#include "RoPlugin.h"

#include "../RendererCore/NativeWorld.h"

#include <vulkan/vulkan_impl_device.hpp>
#include <vulkan/vulkan_impl_command_list.hpp>
#include <vulkan/vulkan_impl_command_queue.hpp>
#include <vulkan/vulkan_impl_type_convert.hpp>

#include <cstring>
#include <memory>
#include <unordered_map>
#include <vector>

namespace renderlayer {
  namespace {
    using namespace reshade::api;
    using reshade::vulkan::object_data;

    const RoHostApi* g_host;
    using NativeApiFn = unsigned (*)();
    using SequenceFn = unsigned (*)();
    using TextureFn = bool (*)(const void*, std::uint64_t*, std::uint64_t*, unsigned*, unsigned*);
    NativeApiFn g_nativeApi;
    SequenceFn g_sequence;  // RendererCore_DrawingSequence
    TextureFn g_texture;    // RendererCore_NativeTexture

    std::unique_ptr<reshade::vulkan::device_impl> g_device;
    std::unique_ptr<reshade::vulkan::command_queue_impl> g_queue;
    VkDevice g_deviceNative = VK_NULL_HANDLE;
    bool g_unsupported;  // the device lacks what ReShade needs: logged once, nothing drawn
    VkDevice g_unsupportedDevice = VK_NULL_HANDLE;

    // RendererVulkan's images and views registered with ReShade (not created by it).
    std::unordered_map<std::uint64_t, VkObjectType> g_foreign;
    VkImage g_nullImage = VK_NULL_HANDLE;
    VkImageView g_nullView = VK_NULL_HANDLE;
    // The depth's DEPTH-aspect view, for shaders, when RendererVulkan's view has stencil too.
    VkImageView g_depthRead = VK_NULL_HANDLE;
    VkImage g_depthReadOf = VK_NULL_HANDLE;

    struct List : reshade::vulkan::command_list_impl {
      using command_list_impl::command_list_impl;
      ~List() { _orig = VK_NULL_HANDLE; }  // RendererVulkan owns the buffer
    };
    std::vector<std::pair<VkCommandBuffer, std::unique_ptr<List>>> g_lists;
    List* g_list;
    VkCommandBuffer g_listNative = VK_NULL_HANDLE;

    struct Upload {
      resource buffer = {};
      uint8_t* cpu = nullptr;
      uint64_t size = 0;
    };
    struct Slot {
      std::vector<Upload> buffers;
      std::vector<resource> retired;
      uint64_t used = 0;
      unsigned frame = ~0u;
    };
    std::vector<Slot> g_slots;
    const NativeWorldContext* g_context;
    unsigned g_lastSlot = ~0u;
    bool g_viewsFailed = false;
    uint64_t g_uniformAlignment = 256;  // the device's minUniformBufferOffsetAlignment, at least 16

    // The pass Bind opened (dynamic rendering) and the vertex buffer Draw last bound.
    struct Pass {
      bool open = false;
      uint64_t target = 0, depth = 0;
    } g_pass;
    struct BoundVertices {
      uint64_t buffer = 0;
      unsigned stride = 0;
    } g_boundVertices;

    PFN_vkGetInstanceProcAddr g_getInstanceProcAddr;
    PFN_vkGetDeviceProcAddr g_getDeviceProcAddr;
    VkInstance g_instance;
    VkDevice g_loadDevice;

    GLADapiproc Load(void*, const char* name) {
      const char* bare = name + 2;
      if (std::strcmp(bare, "GetInstanceProcAddr") == 0) return reinterpret_cast<GLADapiproc>(g_getInstanceProcAddr);
      if (std::strcmp(bare, "GetDeviceProcAddr") == 0) return reinterpret_cast<GLADapiproc>(g_getDeviceProcAddr);
      // Instance-level functions, as ReShade's own loader sorts them (vulkan_hooks_device.cpp).
      // Global commands take no instance.
      if (std::strncmp(bare, "EnumerateInstance", 17) == 0 || std::strcmp(bare, "CreateInstance") == 0)
        return reinterpret_cast<GLADapiproc>(g_getInstanceProcAddr(VK_NULL_HANDLE, name));
      if (std::strncmp(bare, "Enumerate", 9) == 0 || std::strcmp(bare, "DestroyInstance") == 0 ||
          std::strcmp(bare, "CreateDevice") == 0 || std::strstr(bare, "DebugUtilsMessenger") != nullptr ||
          std::strcmp(bare, "SubmitDebugUtilsMessageEXT") == 0 ||
          (std::strstr(bare, "Properties") != nullptr && std::strstr(bare, "AccelerationStructures") == nullptr && std::strstr(bare, "Handle") == nullptr) ||
          (std::strstr(bare, "Surface") != nullptr && std::strstr(bare, "DeviceGroupSurface") == nullptr) || std::strstr(bare, "PhysicalDevice") != nullptr)
        return reinterpret_cast<GLADapiproc>(g_getInstanceProcAddr(g_instance, name));
      return reinterpret_cast<GLADapiproc>(g_getDeviceProcAddr(g_loadDevice, name));
    }

    bool Enabled(const NativeWorldContext& context, const char* name) {
      for (unsigned i = 0; i < context.extensionCount; ++i)
        if (std::strcmp(context.extensions[i], name) == 0) return true;
      return false;
    }

    // Every flag glad set from the physical device, cleared; then only what the device has.
    void SetExtensions(GladVulkanContext& vk, const NativeWorldContext& context) {
      static_assert(offsetof(GladVulkanContext, NV_present_metering) > offsetof(GladVulkanContext, EXT_conservative_rasterization));
      for (int* flag = &vk.EXT_conservative_rasterization; flag <= &vk.NV_present_metering; ++flag) *flag = 0;
      const unsigned version = context.apiVersion;
      vk.VERSION_1_2 = version >= VK_API_VERSION_1_2;
      vk.VERSION_1_3 = version >= VK_API_VERSION_1_3;
      vk.VERSION_1_4 = 0;
      vk.KHR_swapchain = Enabled(context, VK_KHR_SWAPCHAIN_EXTENSION_NAME);
      vk.KHR_push_descriptor = Enabled(context, VK_KHR_PUSH_DESCRIPTOR_EXTENSION_NAME);
      vk.EXT_descriptor_indexing = Enabled(context, VK_EXT_DESCRIPTOR_INDEXING_EXTENSION_NAME);
      vk.EXT_private_data = vk.VERSION_1_3 || Enabled(context, VK_EXT_PRIVATE_DATA_EXTENSION_NAME);
      vk.KHR_dynamic_rendering = vk.VERSION_1_3 || Enabled(context, VK_KHR_DYNAMIC_RENDERING_EXTENSION_NAME);
      vk.EXT_extended_dynamic_state = vk.VERSION_1_3 || Enabled(context, VK_EXT_EXTENDED_DYNAMIC_STATE_EXTENSION_NAME);
      vk.KHR_create_renderpass2 = vk.VERSION_1_2 || Enabled(context, VK_KHR_CREATE_RENDERPASS_2_EXTENSION_NAME);
      vk.KHR_depth_stencil_resolve = vk.VERSION_1_2 || Enabled(context, VK_KHR_DEPTH_STENCIL_RESOLVE_EXTENSION_NAME);
      // Core in 1.1 (the lowest version RendererVulkan gives effects): ReShade's VMA functions use them.
      vk.KHR_bind_memory2 = vk.KHR_get_memory_requirements2 = vk.KHR_dedicated_allocation = vk.KHR_get_physical_device_properties2 = 1;
      vk.KHR_descriptor_update_template = 1;
      if (!vk.VERSION_1_3) {
        vk.CreatePrivateDataSlot = vk.CreatePrivateDataSlotEXT;
        vk.DestroyPrivateDataSlot = vk.DestroyPrivateDataSlotEXT;
        vk.GetPrivateData = vk.GetPrivateDataEXT;
        vk.SetPrivateData = vk.SetPrivateDataEXT;
        vk.CmdBeginRendering = vk.CmdBeginRenderingKHR;
        vk.CmdEndRendering = vk.CmdEndRenderingKHR;
        vk.CmdBindVertexBuffers2 = vk.CmdBindVertexBuffers2EXT;
        vk.CmdSetCullMode = vk.CmdSetCullModeEXT;
        vk.CmdSetFrontFace = vk.CmdSetFrontFaceEXT;
        vk.CmdSetPrimitiveTopology = vk.CmdSetPrimitiveTopologyEXT;
        vk.CmdSetDepthTestEnable = vk.CmdSetDepthTestEnableEXT;
        vk.CmdSetDepthWriteEnable = vk.CmdSetDepthWriteEnableEXT;
        vk.CmdSetDepthCompareOp = vk.CmdSetDepthCompareOpEXT;
        vk.CmdSetStencilTestEnable = vk.CmdSetStencilTestEnableEXT;
        vk.CmdSetStencilOp = vk.CmdSetStencilOpEXT;
      }
      if (!vk.VERSION_1_2) {
        vk.CreateRenderPass2 = vk.CreateRenderPass2KHR;
        vk.CmdBeginRenderPass2 = vk.CmdBeginRenderPass2KHR;
        vk.CmdNextSubpass2 = vk.CmdNextSubpass2KHR;
        vk.CmdEndRenderPass2 = vk.CmdEndRenderPass2KHR;
      }
      vk.CmdPushDescriptorSet = vk.CmdPushDescriptorSetKHR;
      vk.CmdPushDescriptorSetWithTemplate = vk.CmdPushDescriptorSetWithTemplateKHR;
    }

    // ---- Foreign objects ----

    void Register(VkImage image, VkFormat format, unsigned width, unsigned height, VkImageUsageFlags usage) {
      if (!image || !g_foreign.emplace(std::uint64_t(image), VK_OBJECT_TYPE_IMAGE).second) return;
      object_data<VK_OBJECT_TYPE_IMAGE> data;
      data.create_info = {VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
      data.create_info.imageType = VK_IMAGE_TYPE_2D;
      data.create_info.format = format;
      data.create_info.extent = {width, height, 1};
      data.create_info.mipLevels = 1;
      data.create_info.arrayLayers = 1;
      data.create_info.samples = VK_SAMPLE_COUNT_1_BIT;
      data.create_info.tiling = VK_IMAGE_TILING_OPTIMAL;
      data.create_info.usage = usage;
      g_device->register_object<VK_OBJECT_TYPE_IMAGE>(image, std::move(data));
    }

    void RegisterView(VkImageView view, VkImage image, VkFormat format, VkImageAspectFlags aspect, unsigned width, unsigned height) {
      if (!view || !g_foreign.emplace(std::uint64_t(view), VK_OBJECT_TYPE_IMAGE_VIEW).second) return;
      object_data<VK_OBJECT_TYPE_IMAGE_VIEW> data;
      data.create_info = {VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
      data.create_info.image = image;
      data.create_info.viewType = VK_IMAGE_VIEW_TYPE_2D;
      data.create_info.format = format;
      data.create_info.subresourceRange = {aspect, 0, 1, 0, 1};
      data.image_extent = {width, height, 1};
      g_device->register_object<VK_OBJECT_TYPE_IMAGE_VIEW>(view, std::move(data));
    }

    void Unregister(std::uint64_t handle) {
      const auto found = g_foreign.find(handle);
      if (found == g_foreign.end()) return;
      if (found->second == VK_OBJECT_TYPE_IMAGE) g_device->unregister_object<VK_OBJECT_TYPE_IMAGE>(VkImage(handle));
      else g_device->unregister_object<VK_OBJECT_TYPE_IMAGE_VIEW>(VkImageView(handle));
      g_foreign.erase(found);
    }

    // As RendererVulkan creates them (VulkanDevice.cpp CreateScene, CreateTexture, the swapchain's direct usage).
    constexpr VkImageUsageFlags kColorUsage =
        VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;

    VkImageAspectFlags Aspect(VkFormat format) { return reshade::vulkan::aspect_flags_from_format(format); }

    void DestroyDepthRead() {
      if (g_depthRead) {
        g_device->destroy_resource_view({std::uint64_t(g_depthRead)});
        g_depthRead = VK_NULL_HANDLE;
      }
      g_depthReadOf = VK_NULL_HANDLE;
    }

    void Destroy(Upload& upload) {
      g_device->unmap_buffer_region(upload.buffer);
      g_device->destroy_resource(upload.buffer);
    }

    void ReleaseAll() {
      if (!g_device) return;
      g_device->_dispatch_table.DeviceWaitIdle(g_deviceNative);
      ReleaseDevice(g_device.get());
      for (Slot& slot : g_slots) {
        for (Upload& upload : slot.buffers) Destroy(upload);
        for (const resource r : slot.retired) g_device->destroy_resource(r);
      }
      g_slots.clear();
      g_lastSlot = ~0u;
      DestroyDepthRead();
      if (g_nullView) g_device->destroy_resource_view({std::uint64_t(g_nullView)});
      if (g_nullImage) g_device->destroy_resource({std::uint64_t(g_nullImage)});
      g_nullView = VK_NULL_HANDLE;
      g_nullImage = VK_NULL_HANDLE;
      while (!g_foreign.empty()) Unregister(g_foreign.begin()->first);
      g_lists.clear();
      g_list = nullptr;
      g_listNative = VK_NULL_HANDLE;
      g_queue.reset();
      g_device.reset();
      g_deviceNative = VK_NULL_HANDLE;
      g_pass = {};
      g_boundVertices = {};
    }

    constexpr uint32_t kZero = 0;

    // A 1x1 texture reading 0 (transparent black), for unset texture slots.
    bool CreateNull() {
      resource texture = {};
      const subresource_data zero = {const_cast<uint32_t*>(&kZero), 4, 4};
      if (!g_device->create_resource(resource_desc(1, 1, 1, 1, format::r8g8b8a8_unorm, 1, memory_heap::default_,
                                                   resource_usage::shader_resource | resource_usage::copy_dest),
                                     &zero, resource_usage::shader_resource, &texture))
        return false;
      resource_view view = {};
      if (!g_device->create_resource_view(texture, resource_usage::shader_resource, resource_view_desc(format::r8g8b8a8_unorm), &view)) {
        g_device->destroy_resource(texture);
        return false;
      }
      g_nullImage = VkImage(texture.handle);
      g_nullView = VkImageView(view.handle);
      return true;
    }

    bool Attach(const NativeWorldContext& context) {
      const auto device = VkDevice(context.device);
      if (g_unsupported && g_unsupportedDevice == device) return false;
      if (g_deviceNative != device) {
        ReleaseAll();
        g_unsupported = false;
        if (!Enabled(context, VK_KHR_PUSH_DESCRIPTOR_EXTENSION_NAME) ||
            (context.apiVersion < VK_API_VERSION_1_3 && (!Enabled(context, VK_EXT_PRIVATE_DATA_EXTENSION_NAME) ||
                                                         !Enabled(context, VK_KHR_DYNAMIC_RENDERING_EXTENSION_NAME) ||
                                                         !Enabled(context, VK_EXT_EXTENDED_DYNAMIC_STATE_EXTENSION_NAME)))) {
          g_unsupported = true;
          g_unsupportedDevice = device;
          g_host->Log("%s: RendererVulkan's device lacks private data, dynamic rendering, dynamic state or push descriptors; no effects", kName);
          return false;
        }
        g_getInstanceProcAddr = reinterpret_cast<PFN_vkGetInstanceProcAddr>(context.getInstanceProcAddr);
        g_instance = VkInstance(context.instance);
        g_loadDevice = device;
        g_getDeviceProcAddr = reinterpret_cast<PFN_vkGetDeviceProcAddr>(g_getInstanceProcAddr(g_instance, "vkGetDeviceProcAddr"));
        GladVulkanContext vk = {};
        const auto physical = VkPhysicalDevice(context.physical);
        if (!g_getDeviceProcAddr || !gladLoadVulkanContextUserPtr(&vk, physical, &Load, nullptr)) {
          g_unsupported = true;
          g_unsupportedDevice = device;
          g_host->Log("%s: cannot load Vulkan's functions for RendererVulkan's device; no effects", kName);
          return false;
        }
        SetExtensions(vk, context);
        VkPhysicalDeviceFeatures features = {};  // RendererVulkan enables no optional core feature ReShade checks
        g_device = std::make_unique<reshade::vulkan::device_impl>(device, physical, g_instance, vk, features, context.apiVersion);
        g_deviceNative = device;
        VkPhysicalDeviceProperties limits;
        vk.GetPhysicalDeviceProperties(physical, &limits);
        g_uniformAlignment = std::max<uint64_t>(16, limits.limits.minUniformBufferOffsetAlignment);
        uint32_t families = 0;
        vk.GetPhysicalDeviceQueueFamilyProperties(physical, &families, nullptr);
        std::vector<VkQueueFamilyProperties> properties(families);
        vk.GetPhysicalDeviceQueueFamilyProperties(physical, &families, properties.data());
        if (context.queueFamily < families) {
          // Its immediate command list makes the textures RenderLayer creates (initial contents, initial layout).
          g_queue = std::make_unique<reshade::vulkan::command_queue_impl>(g_device.get(), context.queueFamily, properties[context.queueFamily],
                                                                          VkQueue(context.queue));
          g_device->_primary_graphics_queue = g_queue.get();
          g_device->_primary_graphics_queue_family_index = context.queueFamily;
        }
        if (!g_queue || !CreateNull()) {
          g_host->Log("%s: cannot set up the Vulkan layer on RendererVulkan's device; no effects", kName);
          ReleaseAll();
          g_unsupported = true;
          g_unsupportedDevice = device;
          return false;
        }
        g_host->Log("%s: Vulkan layer on RendererVulkan's device (Vulkan %u.%u)", kName, VK_API_VERSION_MAJOR(context.apiVersion),
                    VK_API_VERSION_MINOR(context.apiVersion));
      }
      const auto sceneFormat = VkFormat(context.sceneFormat), depthFormat = VkFormat(context.depthFormat);
      // A swapchain image in a direct frame: transfer destination too (the copy path), as the scene.
      Register(VkImage(context.scene), sceneFormat, context.width, context.height, kColorUsage);
      RegisterView(VkImageView(context.sceneView), VkImage(context.scene), sceneFormat, VK_IMAGE_ASPECT_COLOR_BIT, context.width, context.height);
      Register(VkImage(context.depth), depthFormat, context.width, context.height,
               VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT);
      RegisterView(VkImageView(context.depthView), VkImage(context.depth), depthFormat, Aspect(depthFormat), context.width, context.height);
      const auto commands = VkCommandBuffer(context.list);
      if (g_listNative != commands) {
        auto found = std::find_if(g_lists.begin(), g_lists.end(), [&](const auto& entry) { return entry.first == commands; });
        if (found == g_lists.end()) {
          g_lists.emplace_back(commands, std::make_unique<List>(g_device.get(), commands));
          found = g_lists.end() - 1;
        }
        g_list = found->second.get();
        g_listNative = commands;
      }
      if (g_slots.size() != context.frameCount) {
        for (Slot& slot : g_slots) {
          for (Upload& upload : slot.buffers) Destroy(upload);
          for (const resource r : slot.retired) g_device->destroy_resource(r);
        }
        g_slots.assign(context.frameCount, Slot());
      }
      Slot& slot = g_slots[context.frameIndex];
      // A new frame in this slot: RendererVulkan waited for the slot's fence before recording into it.
      if (g_lastSlot != context.frameIndex || slot.frame == ~0u) {
        g_lastSlot = context.frameIndex;
        slot.frame = 0;
        slot.used = 0;
        g_viewsFailed = false;
        for (const resource r : slot.retired) g_device->destroy_resource(r);
        slot.retired.clear();
        while (slot.buffers.size() > 1) {
          Destroy(slot.buffers.front());
          slot.buffers.erase(slot.buffers.begin());
        }
      }
      g_context = &context;
      return true;
    }

    // ---- Backend ----

    void Flush(const RenderLayerFrame& frame) {
      if (!g_pass.open) return;
      frame.list->end_render_pass();
      g_pass.open = false;
    }

    // Bound targets survive Flush (pipelines, descriptors and dynamic state outlive a render pass): the next draw opens
    // the pass on them again.
    bool Reopen(const RenderLayerFrame& frame);

    void BindTargets(const RenderLayerFrame& frame, resource_view target, resource_view depth) {
      if (g_pass.open && g_pass.target == target.handle && g_pass.depth == depth.handle) return;
      if (target == 0) return;
      Flush(frame);
      render_pass_render_target_desc rt = {};
      rt.view = target;
      render_pass_depth_stencil_desc ds = {};
      ds.view = depth;
      frame.list->begin_render_pass(1, &rt, depth != 0 ? &ds : nullptr);
      g_pass = {true, target.handle, depth.handle};
    }

    bool Reopen(const RenderLayerFrame& frame) {
      if (g_pass.open) return true;
      if (g_pass.target == 0) return false;
      BindTargets(frame, {g_pass.target}, {g_pass.depth});
      return true;
    }

    // RendererVulkan drew in between (its own pipeline, vertex buffer and passes); End closed our pass.
    bool Begin(const RenderLayerFrame&) {
      g_pass = {};
      g_boundVertices = {};
      return true;
    }
    void End(const RenderLayerFrame& frame) {
      // RendererVulkan opens its own passes again: nothing of ours stays open across the callback's end.
      Flush(frame);
    }

    void SetDepthLayout(VkImageLayout layout) {
      const NativeWorldContext& context = *g_context;
      const auto from = VkImageLayout(*context.depthLayout);
      if (from == layout) return;
      VkImageMemoryBarrier barrier = {VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
      barrier.srcAccessMask = VK_ACCESS_MEMORY_WRITE_BIT;
      barrier.dstAccessMask = VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT;
      barrier.oldLayout = from;
      barrier.newLayout = layout;
      barrier.srcQueueFamilyIndex = barrier.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
      barrier.image = VkImage(context.depth);
      barrier.subresourceRange = {Aspect(VkFormat(context.depthFormat)), 0, 1, 0, 1};
      g_device->_dispatch_table.CmdPipelineBarrier(g_listNative, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 0,
                                                   nullptr, 0, nullptr, 1, &barrier);
      *context.depthLayout = unsigned(layout);
    }

    resource_view ReadDepth(const RenderLayerFrame& frame) {
      const NativeWorldContext& context = *g_context;
      Flush(frame);
      const auto format = VkFormat(context.depthFormat);
      const bool stencil = (Aspect(format) & VK_IMAGE_ASPECT_STENCIL_BIT) != 0;
      // The layout push descriptors name (vulkan_impl_command_list.cpp), valid for both aspects of a sampled image.
      SetDepthLayout(VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
      if (!stencil) return {context.depthView};
      // A sampled view may show only the depth: one of our own, made again when the depth is.
      if (g_depthReadOf != VkImage(context.depth)) {
        DestroyDepthRead();
        resource_view view = {};
        if (!g_device->create_resource_view({context.depth}, resource_usage::shader_resource,
                                            resource_view_desc(reshade::vulkan::convert_format(format)), &view))
          return {0};
        g_depthRead = VkImageView(view.handle);
        g_depthReadOf = VkImage(context.depth);
      }
      return {std::uint64_t(g_depthRead)};
    }

    resource_view WorldDepth(const RenderLayerFrame& frame, format& depthFormat) {
      const NativeWorldContext& context = *g_context;
      if (VkImageLayout(*context.depthLayout) != VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL) {
        Flush(frame);
        SetDepthLayout(VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL);
      }
      depthFormat = reshade::vulkan::convert_format(VkFormat(context.depthFormat));
      return {context.depthView};
    }

    Upload* Allocate(uint64_t bytes, uint64_t alignment, uint64_t& start) {
      Slot& slot = g_slots[g_context->frameIndex];
      if (!slot.buffers.empty()) {
        Upload& upload = slot.buffers.back();
        start = (slot.used + alignment - 1) / alignment * alignment;
        if (start + bytes <= upload.size) {
          slot.used = start + bytes;
          return &upload;
        }
      }
      Upload upload;
      upload.size = std::max<uint64_t>(slot.buffers.empty() ? 256 * 1024 : slot.buffers.back().size * 2, bytes);
      void* cpu = nullptr;
      if (!g_device->create_resource(resource_desc(upload.size, memory_heap::upload,
                                                   resource_usage::vertex_buffer | resource_usage::constant_buffer | resource_usage::copy_source),
                                     nullptr, resource_usage::cpu_access, &upload.buffer))
        return nullptr;
      if (!g_device->map_buffer_region(upload.buffer, 0, UINT64_MAX, map_access::write_only, &cpu)) {
        g_device->destroy_resource(upload.buffer);
        return nullptr;
      }
      upload.cpu = static_cast<uint8_t*>(cpu);
      slot.buffers.push_back(upload);
      start = 0;
      slot.used = bytes;
      return &slot.buffers.back();
    }

    constexpr uint64_t kRingLimit = 1024 * 1024;

    bool Stage(uint64_t bytes, uint64_t alignment, resource& buffer, uint8_t*& cpu, uint64_t& start) {
      if (bytes <= kRingLimit) {
        Upload* const upload = Allocate(bytes, alignment, start);
        if (!upload) return false;
        buffer = upload->buffer;
        cpu = upload->cpu;
        return true;
      }
      void* mapped = nullptr;
      if (!g_device->create_resource(resource_desc(bytes, memory_heap::upload, resource_usage::copy_source), nullptr, resource_usage::cpu_access, &buffer))
        return false;
      if (!g_device->map_buffer_region(buffer, 0, UINT64_MAX, map_access::write_only, &mapped)) {
        g_device->destroy_resource(buffer);
        return false;
      }
      g_slots[g_context->frameIndex].retired.push_back(buffer);
      cpu = static_cast<uint8_t*>(mapped);
      start = 0;
      return true;
    }

    void BindVertices(resource buffer, uint64_t offset, unsigned stride) {
      const auto native = VkBuffer(buffer.handle);
      const VkDeviceSize start = offset, size = VK_WHOLE_SIZE, step = stride;
      g_device->_dispatch_table.CmdBindVertexBuffers2(g_listNative, 0, 1, &native, &start, &size, &step);
    }

    bool Draw(const RenderLayerFrame& frame, const void* vertices, unsigned count, unsigned stride) {
      if (g_viewsFailed || !Reopen(frame)) return false;
      const uint64_t bytes = uint64_t(count) * stride;
      uint64_t start = 0;
      Upload* const upload = Allocate(bytes, stride, start);
      if (!upload) return false;
      std::memcpy(upload->cpu + start, vertices, static_cast<size_t>(bytes));
      if (g_boundVertices.buffer != upload->buffer.handle || g_boundVertices.stride != stride) {
        BindVertices(upload->buffer, 0, stride);
        g_boundVertices = {upload->buffer.handle, stride};
      }
      frame.list->draw(count, 1, static_cast<uint32_t>(start / stride), 0);
      return true;
    }

    void DrawBuffer(const RenderLayerFrame& frame, resource buffer, unsigned stride, unsigned first, unsigned count, unsigned instances) {
      if (!Reopen(frame)) return;
      BindVertices(buffer, 0, stride);
      g_boundVertices = {};
      frame.list->draw(count, instances, first, 0);
    }

    void PushUniforms(const RenderLayerFrame& frame, pipeline_layout layout, const void* data, unsigned bytes) {
      uint64_t start = 0;
      Upload* const upload = Allocate(bytes, g_uniformAlignment, start);
      if (!upload) {
        g_viewsFailed = true;
        return;
      }
      std::memcpy(upload->cpu + start, data, bytes);
      const buffer_range range = {upload->buffer, start, bytes};
      frame.list->push_descriptors(shader_stage::vertex | shader_stage::pixel, layout, 0,
                                   descriptor_table_update{{}, 0, 0, 1, descriptor_type::constant_buffer, &range});
    }

    // Textures with their static samplers (Program.cpp's Vulkan layout: bindings 1 up of the one set).
    void BindViews(pipeline_layout layout, const resource_view* views, unsigned count) {
      if (!count || g_viewsFailed) return;
      sampler_with_resource_view descriptors[16] = {};
      for (unsigned i = 0; i < count; ++i) descriptors[i].view = views[i];
      g_list->push_descriptors(shader_stage::vertex | shader_stage::pixel, layout, 0,
                               descriptor_table_update{{}, 1, 0, count, descriptor_type::sampler_with_resource_view, descriptors});
    }

    resource_view GameTexture(const RenderLayerFrame& frame, const void* texture) {
      std::uint64_t image = 0, view = 0;
      unsigned width = 0, height = 0;
      Flush(frame);  // its layout transition, if any, cannot be inside our pass
      if (!g_texture || !g_texture(texture, &image, &view, &width, &height)) return {0};
      Register(VkImage(image), VK_FORMAT_B8G8R8A8_UNORM, width, height, kColorUsage);
      RegisterView(VkImageView(view), VkImage(image), VK_FORMAT_B8G8R8A8_UNORM, VK_IMAGE_ASPECT_COLOR_BIT, width, height);
      return {view};
    }

    bool UploadBuffer(const RenderLayerFrame& frame, RenderLayerBuffer& buffer, const void* data, size_t bytes) {
      Flush(frame);
      Slot& slot = g_slots[g_context->frameIndex];
      if (buffer.buffer != 0) slot.retired.push_back(buffer.buffer);
      buffer = {};
      if (bytes == 0) return true;
      resource staging = {};
      uint8_t* cpu = nullptr;
      uint64_t start = 0;
      if (!Stage(bytes, 16, staging, cpu, start)) return false;
      std::memcpy(cpu + start, data, bytes);
      if (!g_device->create_resource(resource_desc(bytes, memory_heap::default_, resource_usage::vertex_buffer | resource_usage::copy_dest), nullptr,
                                     resource_usage::undefined, &buffer.buffer))
        return false;
      frame.list->copy_buffer_region(staging, start, buffer.buffer, 0, bytes);
      const resource_usage from = resource_usage::copy_dest, to = resource_usage::vertex_buffer;
      frame.list->barrier(1, &buffer.buffer, &from, &to);
      buffer.size = bytes;
      return true;
    }

    bool UpdateTexture(const RenderLayerFrame& frame, resource texture, const void* data, unsigned rowPitch, unsigned slicePitch) {
      Flush(frame);
      const resource_desc desc = g_device->get_resource_desc(texture);
      const uint32_t width = desc.texture.width, height = desc.texture.height;
      const uint32_t depth = desc.type == resource_type::texture_3d ? desc.texture.depth_or_layers : 1u;
      const uint32_t rowBytes = format_row_pitch(desc.texture.format, width);
      const uint32_t rows = format_slice_pitch(desc.texture.format, rowBytes, height) / std::max(rowBytes, 1u);
      const uint64_t total = uint64_t(rowBytes) * rows * depth;
      resource staging = {};
      uint8_t* cpu = nullptr;
      uint64_t start = 0;
      if (!Stage(total, 16, staging, cpu, start)) return false;
      const size_t copied = std::min<size_t>(rowBytes, rowPitch);
      for (uint32_t z = 0; z < depth; ++z)
        for (uint32_t y = 0; y < rows; ++y)
          std::memcpy(cpu + start + (size_t(z) * rows + y) * rowBytes, static_cast<const uint8_t*>(data) + size_t(z) * slicePitch + size_t(y) * rowPitch,
                      copied);
      const resource_usage from = resource_usage::shader_resource, to = resource_usage::copy_dest;
      frame.list->barrier(1, &texture, &from, &to);
      frame.list->copy_buffer_to_texture(staging, start, 0, 0, texture, 0);
      frame.list->barrier(1, &texture, &to, &from);
      return true;
    }

    bool CopyTarget(const RenderLayerFrame& frame, resource destination) {
      Flush(frame);
      return CopyTargetCommon(frame, destination);
    }

    void Clear(const RenderLayerFrame& frame, RenderLayerTarget& target, const float color[4], float depth) {
      Flush(frame);
      ClearCommon(frame, target, color, depth);
    }

    RenderLayerBackend kBackend = [] {
      RenderLayerBackend backend = {Begin, End, CopyTarget, ReadDepth, Draw, WorldDepth, Clear, GameTexture, UploadBuffer, UpdateTexture, {0},
                                    BindViews, &g_viewsFailed};
      backend.flush = Flush;
      backend.bindTargets = BindTargets;
      backend.pushUniforms = PushUniforms;
      backend.drawBuffer = DrawBuffer;
      return backend;
    }();

    unsigned g_published[4];

    RenderLayerFrame Frame(const NativeWorldContext& context) {
      const unsigned published = g_published[g_sequence() % 4];
      SetDrawing(published);
      kBackend.nullTexture = {std::uint64_t(g_nullView)};
      return {g_device.get(), g_list, {context.sceneView}, {context.scene}, reshade::vulkan::convert_format(VkFormat(context.sceneFormat)),
              context.width, context.height, &kBackend, &context, published};
    }

    void WorldStage(const NativeWorldContext& context, void*) {
      if (!HasWorldCallbacks() || !Attach(context)) return;
      RunWorldCallbacks(Frame(context));
    }

    void StageStage(const NativeWorldContext& context, unsigned stage, void*) {
      if (!HasStageCallbacks() || !Attach(context)) return;
      RunStageCallbacks(Frame(context), static_cast<RenderLayerStage>(stage));
    }

    bool DrawWanted(const void* command, void*) {
      SetDrawing(g_published[g_sequence() % 4]);
      return HasDrawCallbacks() && WantsDraw(command);
    }

    bool DrawStage(const NativeWorldContext& context, const NativeWorldDraw& draw, void*) {
      if (!HasDrawCallbacks() || !WantsDraw(draw.command) || !Attach(context)) return false;
      Register(VkImage(draw.texture), VK_FORMAT_B8G8R8A8_UNORM, draw.textureWidth, draw.textureHeight, kColorUsage);
      RegisterView(VkImageView(draw.textureView), VkImage(draw.texture), VK_FORMAT_B8G8R8A8_UNORM, VK_IMAGE_ASPECT_COLOR_BIT, draw.textureWidth,
                   draw.textureHeight);
      const RenderLayerFrame frame = Frame(context);
      RenderLayerDraw args = {&frame, draw.command, {draw.textureView}, draw.continued, false, 0.0f, 255.0f};
      AlphaRange(draw.alphaTest, draw.alphaFunction, draw.alphaReference, args.alphaMin, args.alphaMax);
      // `bound` stays false: RendererVulkan opens its own passes between draws, so a continued draw binds again.
      return RunDrawCallbacks(args);
    }

    void PublishVulkan(unsigned sequence, void*) {
      g_published[sequence % 4] = renderlayer::Publish();
    }

    bool Demand(unsigned sequence, unsigned stage) {
      const unsigned published = g_published[sequence % 4];
      return stage == 3 ? DrawsIn(published) : NeedsPass(published, stage);
    }

    void Forget(std::uint64_t image, std::uint64_t view, void*) {
      if (!g_device) return;
      if (view) Unregister(view);
      if (image) {
        if (VkImage(image) == g_depthReadOf) DestroyDepthRead();
        Unregister(image);
      }
    }

    void Release(void*) {
      ReleaseAll();
      g_unsupported = false;
      g_unsupportedDevice = VK_NULL_HANDLE;
    }

    const void* Original(const void* command) { return command; }
  }

  bool RegisterLayerVulkan(const RoHostApi* host) {
    g_host = host;
    const HMODULE module = GetModuleHandleA("RendererCore.dll");
    if (!module) return false;
    using SetWorld = bool (*)(const NativeWorldLayer*);
    const auto setWorld = reinterpret_cast<SetWorld>(GetProcAddress(module, "RendererCore_SetNativeWorld"));
    g_nativeApi = reinterpret_cast<NativeApiFn>(GetProcAddress(module, "RendererCore_NativeApi"));
    g_sequence = reinterpret_cast<SequenceFn>(GetProcAddress(module, "RendererCore_DrawingSequence"));
    g_texture = reinterpret_cast<TextureFn>(GetProcAddress(module, "RendererCore_NativeTexture"));
    // RendererCore 4.1.0's: older ones have no native world (and no forget notification).
    if (!setWorld || !g_nativeApi || !g_sequence || !g_texture || !GetProcAddress(module, "RendererCore_NativeImageDestroyed")) return false;
    // Native renderers draw the game's own commands (no copies).
    SetOriginalCommand(&Original);
    static const NativeWorldLayer layer = {&WorldStage, &StageStage, &DrawStage, &DrawWanted, &PublishVulkan, &Demand, nullptr, &Forget, &Release};
    return setWorld(&layer);
  }

  bool ActiveVulkan() {
    return g_nativeApi && g_nativeApi() == NativeWorldApi_Vulkan;
  }
}
