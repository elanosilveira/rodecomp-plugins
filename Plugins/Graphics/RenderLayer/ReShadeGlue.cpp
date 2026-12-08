// What ReShade's layer expects from the DLL it is normally built into, answered for this plugin.
// Its D3D12 device loads one embedded compute shader (mipmap generation) from the DLL's resources. They are not
// shipped here: the load answers "empty", the device logs that it has no mipmap pipeline, and generate_mipmaps
// through the layer does nothing. No effect of ours uses it.
#include <dll_resources.hpp>

reshade::resources::data_resource reshade::resources::load_data_resource(unsigned short) {
  return {0, nullptr};
}

// ReShade's DLL answers this from the OS version (D3D12On7); d3d12_impl_device.cpp asks it for a capability check.
// The plugin host needs Windows 10 or later.
bool is_windows7() {
  return false;
}
