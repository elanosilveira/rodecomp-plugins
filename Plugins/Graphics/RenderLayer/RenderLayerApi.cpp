#include "Layer.h"

#include <effect_codegen.hpp>
#include <effect_module.hpp>
#include <effect_parser.hpp>
#include <effect_preprocessor.hpp>

#include <algorithm>
#include <memory>
#include <utility>
#include <vector>

namespace {
  std::vector<std::pair<RenderLayerWorldCallback, void*>> g_world;
  std::vector<std::pair<RenderLayerReleaseCallback, void*>> g_release;

  template <class Callback>
  bool Add(std::vector<std::pair<Callback, void*>>& list, Callback callback, void* user) {
    const std::pair<Callback, void*> entry(callback, user);
    if (!callback || std::find(list.begin(), list.end(), entry) != list.end()) {
      return false;
    }
    list.push_back(entry);
    return true;
  }

  template <class Callback>
  void Remove(std::vector<std::pair<Callback, void*>>& list, Callback callback, void* user) {
    list.erase(std::remove(list.begin(), list.end(), std::pair<Callback, void*>(callback, user)), list.end());
  }
}

bool RenderLayer_AddWorldCallback(RenderLayerWorldCallback callback, void* user) {
  return Add(g_world, callback, user);
}

void RenderLayer_RemoveWorldCallback(RenderLayerWorldCallback callback, void* user) {
  Remove(g_world, callback, user);
}

bool RenderLayer_AddReleaseCallback(RenderLayerReleaseCallback callback, void* user) {
  return Add(g_release, callback, user);
}

void RenderLayer_RemoveReleaseCallback(RenderLayerReleaseCallback callback, void* user) {
  Remove(g_release, callback, user);
}

namespace {
  // The FX back end for a device's API, chosen as ReShade's runtime does.
  reshadefx::codegen* CreateCodegen(reshade::api::device_api api) {
    switch (api) {
      case reshade::api::device_api::d3d9:
        return reshadefx::create_codegen_dxbc(30, false, false, 3);
      case reshade::api::device_api::d3d10:
        return reshadefx::create_codegen_dxbc(41, false, false, 3);
      case reshade::api::device_api::d3d11:
      case reshade::api::device_api::d3d12:
        return reshadefx::create_codegen_dxbc(50, false, false, 3);
      case reshade::api::device_api::opengl:
        return reshadefx::create_codegen_glsl(false, false, false, false, true);
      case reshade::api::device_api::vulkan:
        return reshadefx::create_codegen_spirv(true, false, false, false, false);
    }
    return nullptr;
  }
}

bool RenderLayer_CompileFx(reshade::api::device* device, const char* source, const char* const* entryPoints,
                           unsigned count, std::string* code, std::string& errors) {
  const std::unique_ptr<reshadefx::codegen> codegen(CreateCodegen(device->get_api()));
  if (!codegen) {
    errors = "no shader compiler for this graphics API";
    return false;
  }
  reshadefx::preprocessor preprocessor;
  if (!preprocessor.append_string(source)) {
    errors += preprocessor.errors();
    return false;
  }
  reshadefx::parser parser;
  if (!parser.parse(preprocessor.output(), codegen.get())) {
    errors += parser.errors();
    return false;
  }
  for (unsigned i = 0; i < count; ++i) {
    std::string assembly;
    if (!codegen->assemble_code_for_entry_point(entryPoints[i], code[i], assembly, errors)) {
      if (errors.empty()) {
        errors = std::string("no function ") + entryPoints[i];
      }
      return false;
    }
  }
  return true;
}

namespace renderlayer {
  bool HasWorldCallbacks() {
    return !g_world.empty();
  }

  void RunWorldCallbacks(const RenderLayerFrame& frame) {
    for (std::size_t i = 0; i < g_world.size(); ++i) {
      g_world[i].first(frame, g_world[i].second);
    }
  }

  void RunReleaseCallbacks(reshade::api::device* device) {
    for (std::size_t i = 0; i < g_release.size(); ++i) {
      g_release[i].first(device, g_release[i].second);
    }
  }
}
