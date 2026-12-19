// What ReShade's layer expects from the DLL it is normally built into, answered for this plugin.
// Its devices load one embedded compute shader (mipmap generation) from the DLL's resources. Direct3D 12's bytecode is
// not shipped: the load answers "empty", the device logs that it has no mipmap pipeline, and generate_mipmaps through
// the layer does nothing there. OpenGL's is GLSL source (ThirdParty/reshade/res/shaders/mipmap_cs_430.glsl), kept
// here: its device compiles it unconditionally.
#include <dll_resources.hpp>
#include <ini_file.hpp>

#include <cstring>

namespace {
  constexpr char kMipmapGlsl[] =
      "#version 430\n"
      "layout(binding = 0) uniform sampler2D src;\n"
      "layout(binding = 1) uniform writeonly image2D dest;\n"
      "layout(location = 0) uniform int src_level;\n"
      "layout(local_size_x = 8, local_size_y = 8) in;\n"
      "vec4 reduce(ivec2 location)\n"
      "{\n"
      "\tvec4 v0 = texelFetch(src, location + ivec2(0, 0), src_level);\n"
      "\tvec4 v1 = texelFetch(src, location + ivec2(0, 1), src_level);\n"
      "\tvec4 v2 = texelFetch(src, location + ivec2(1, 0), src_level);\n"
      "\tvec4 v3 = texelFetch(src, location + ivec2(1, 1), src_level);\n"
      "\treturn (v0 + v1 + v2 + v3) * 0.25;\n"
      "}\n"
      "void main()\n"
      "{\n"
      "\tvec4 v = reduce(ivec2(gl_GlobalInvocationID.xy * 2));\n"
      "\timageStore(dest, ivec2(gl_GlobalInvocationID.xy), v);\n"
      "}\n";
}

reshade::resources::data_resource reshade::resources::load_data_resource(unsigned short id) {
  if (id == IDR_MIPMAP_CS_GLSL) return {sizeof(kMipmapGlsl) - 1, kMipmapGlsl};
  return {0, nullptr};
}

// ReShade's DLL answers this from the OS version (D3D12On7); d3d12_impl_device.cpp asks it for a capability check.
// The plugin host needs Windows 10 or later.
bool is_windows7() {
  return false;
}

// ReShade.ini: OpenGL's device reads its reserved-name counts from it. This plugin has no such file: every key is
// absent, so the defaults apply (none reserved on a core context such as RendererOpenGL's).
reshade::ini_file::ini_file(const std::filesystem::path& path) : _path(path) {}

reshade::ini_file& reshade::global_config() {
  static ini_file empty(std::filesystem::path{});
  return empty;
}
