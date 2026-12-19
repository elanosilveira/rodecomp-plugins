// Vulkan Memory Allocator's implementation, once, for ReShade's Vulkan device (vulkan_impl_device.cpp uses it), through
// the same header and settings as ReShade's own build (vulkan_impl_device.hpp; VMA.props' defines in plugin.toml).
#define VMA_IMPLEMENTATION
#include <vulkan/vulkan_impl_device.cpp>
