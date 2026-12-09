#include "Layer.h"

#include <algorithm>
#include <utility>
#include <vector>

namespace {
  template <class Fn> using Registry = std::vector<std::pair<Fn, void*>>;
  Registry<RenderLayerWorldCallback> g_world;
  using Drawer = std::pair<RenderLayerDrawCallback, void*>;
  struct DrawEntry { Drawer handler; RenderLayerDrawFilter filter; };
  std::vector<DrawEntry> g_draw;
  Registry<RenderLayerReleaseCallback> g_release;
  Registry<RenderLayerStageCallback> g_stage;
  bool g_depthRequested;
  std::pair<RenderLayerDrawCallback, void*> g_lastDrawer;

  template <class Fn> bool Add(Registry<Fn>& list, Fn callback, void* user) {
    const auto entry = std::make_pair(callback, user);
    if (!callback || std::find(list.begin(), list.end(), entry) != list.end()) return false;
    list.push_back(entry);
    return true;
  }
  template <class Fn> void Remove(Registry<Fn>& list, Fn callback, void* user) {
    list.erase(std::remove(list.begin(), list.end(), std::make_pair(callback, user)), list.end());
  }
}

bool RenderLayer_AddWorldCallback(RenderLayerWorldCallback callback, void* user) { return Add(g_world, callback, user); }
void RenderLayer_RemoveWorldCallback(RenderLayerWorldCallback callback, void* user) { Remove(g_world, callback, user); }
bool RenderLayer_AddDrawCallback(RenderLayerDrawCallback callback, void* user, RenderLayerDrawFilter filter) {
  Drawer handler{callback, user};
  if (!callback || std::any_of(g_draw.begin(), g_draw.end(), [&](const auto& e) { return e.handler == handler; })) return false;
  g_draw.push_back({handler, filter});
  return true;
}
void RenderLayer_RemoveDrawCallback(RenderLayerDrawCallback callback, void* user) {
  g_draw.erase(std::remove_if(g_draw.begin(), g_draw.end(), [&](const auto& e) { return e.handler == Drawer{callback, user}; }), g_draw.end());
  if (g_lastDrawer == std::make_pair(callback, user)) g_lastDrawer = {};
}
bool RenderLayer_AddReleaseCallback(RenderLayerReleaseCallback callback, void* user) { return Add(g_release, callback, user); }
void RenderLayer_RemoveReleaseCallback(RenderLayerReleaseCallback callback, void* user) { Remove(g_release, callback, user); }
bool RenderLayer_AddStageCallback(RenderLayerStageCallback callback, void* user) { return Add(g_stage, callback, user); }
void RenderLayer_RemoveStageCallback(RenderLayerStageCallback callback, void* user) { Remove(g_stage, callback, user); }

bool RenderLayer_Active() { return renderlayer::Active(); }
void RenderLayer_RequestDepth() { g_depthRequested = true; }
reshade::api::resource_view RenderLayer_WorldDepth() { return renderlayer::WorldDepthDX9(); }

bool RenderLayer_CopyTarget(const RenderLayerFrame& frame, reshade::api::resource destination) {
  return frame.backend->copyTarget(frame, destination);
}
reshade::api::resource_view RenderLayer_ReadDepth(const RenderLayerFrame& frame) {
  return frame.backend->readDepth(frame);
}
bool RenderLayer_UpdateTexture(const RenderLayerFrame& frame, reshade::api::resource texture, const void* data, unsigned rowPitch,
                               unsigned slicePitch) {
  return frame.backend->updateTexture(frame, texture, data, rowPitch, slicePitch);
}

namespace renderlayer {
  bool HasWorldCallbacks() { return !g_world.empty(); }
  bool HasDrawCallbacks() { return !g_draw.empty(); }
  bool HasStageCallbacks() { return !g_stage.empty(); }
  bool TakeDepthRequest() {
    const bool requested = g_depthRequested;
    g_depthRequested = false;
    return requested;
  }
  bool WantsDraw(const void* command) {
    for (const auto& e : g_draw) if (!e.filter || e.filter(command, e.handler.second)) return true;
    g_lastDrawer = {};
    return false;
  }
  void RunWorldCallbacks(const RenderLayerFrame& frame) {
    g_lastDrawer = {};
    for (const auto& entry : g_world) {
      if (!frame.backend->beginCallback(frame)) continue;
      entry.first(frame, entry.second);
      frame.backend->endCallback(frame);
    }
  }
  void RunStageCallbacks(const RenderLayerFrame& frame, RenderLayerStage stage) {
    g_lastDrawer = {};
    for (const auto& entry : g_stage) {
      if (!frame.backend->beginCallback(frame)) continue;
      entry.first(frame, stage, entry.second);
      frame.backend->endCallback(frame);
    }
  }
  bool RunDrawCallbacks(const RenderLayerDraw& draw) {
    for (const auto& entry : g_draw) {
      if (entry.filter && !entry.filter(draw.command, entry.handler.second)) continue;
      auto args = draw;
      args.continued = draw.continued && g_lastDrawer == entry.handler;
      args.bound = args.continued && draw.bound;
      const auto& frame = *draw.frame;
      if (!frame.backend->beginCallback(frame)) continue;
      const bool drawn = entry.handler.first(args, entry.handler.second);
      frame.backend->endCallback(frame);
      if (drawn) {
        g_lastDrawer = entry.handler;
        return true;
      }
    }
    g_lastDrawer = {};
    return false;
  }
  void ReleaseDevice(reshade::api::device* device) {
    g_lastDrawer = {};
    for (const auto& entry : g_release) entry.first(device, entry.second);
  }
  void AlphaRange(unsigned test, unsigned function, unsigned reference, float& low, float& high) {
    const float ref = static_cast<float>(reference & 255);
    low = 0.0f;
    high = 255.0f;
    if (!test) return;
    switch (function) {
      case 1: low = 1.0f; high = 0.0f; break;  // D3DCMP_NEVER
      case 2: low = ref; high = ref - 1.0f; break;  // LESS
      case 3: low = high = ref; break;  // EQUAL
      case 4: high = ref; break;  // LESSEQUAL
      case 5: low = ref + 1.0f; break;  // GREATER
      case 7: low = ref; break;  // GREATEREQUAL
      default: break;  // NOTEQUAL (not expressible as a range; the game does not use it), ALWAYS
    }
    if (function == 2) { low = 0.0f; high = ref - 1.0f; }
  }
  bool CopyTargetCommon(const RenderLayerFrame& frame, reshade::api::resource destination) {
    using namespace reshade::api;
    const resource resources[] = {frame.targetResource, destination};
    const resource_usage before[] = {resource_usage::render_target, resource_usage::shader_resource};
    const resource_usage during[] = {resource_usage::copy_source, resource_usage::copy_dest};
    frame.list->barrier(2, resources, before, during);
    frame.list->copy_texture_region(resources[0], 0, nullptr, destination, 0, nullptr);
    frame.list->barrier(2, resources, during, before);
    return true;
  }
  void ClearCommon(const RenderLayerFrame& frame, RenderLayerTarget& target, const float color[4], float depth) {
    frame.list->clear_render_target_view(target.rtv, color);
    if (target.dsv != 0) frame.list->clear_depth_stencil_view(target.dsv, &depth, nullptr);
  }
}
