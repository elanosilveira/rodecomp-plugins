// SeparateModels: maps build walls from many copies of one small model placed in a row, each overlapping the next (in
// prontera.rsw, 시계탑벽.rsm is a 30-unit box placed every 28.3 units, so neighbours share 1.7 units of the same front,
// back and top planes). Coplanar faces of two models get equal depths, and which copy wins a pixel changes with the
// camera: the striped flicker at every joint. C3dActorV1::Draw and C3dActorV2::Draw are hooked to give each model a
// fixed depth offset for the duration of its draw: g_projectionDepthOffset (10, the near plane) is used by
// CRenderer::Project as z = (d - offset) * k / d, so raising it by s moves the model towards the camera in the depth
// buffer only, by about s * d / 10 world units at distance d (position, size and fog are unchanged). RendererCore's
// cached geometry reads the same global (WorldClipFromView), so the offset applies with every renderer; its projection
// key includes the global, so cached models are re-placed (not rebuilt) each frame while this is on.
//
// Levels: on its first draw a model takes the lowest level (0, 1, 2, ...) not used by any already levelled model whose
// world bounds (C3dActor::minimum/maximum, set by UpdateBounds) touch its own, and draws at level * Spacing. Models that
// overlap therefore never share a level, whatever their load or draw order. The RSW placement index (C3dActor::color)
// can't be used: maps before RSW 2.7, Prontera included, store -1 for every model. ~C3dActor is hooked to forget a
// model, since the exe reuses freed addresses for the next map's models.
#include "RoPlugin.h"

#include "Contents/Models/ModelActor.h"
#include "Render/Projection/RenderProjection.h"

#include <cstdint>
#include <unordered_map>
#include <vector>

namespace {
  constexpr const char* kName = "StableModelDepth";
  constexpr float kTouch = 0.5f;  // world units: bounds this close count as touching (placements are rounded)

  struct Levelled {
    const C3dActor* actor;
    float minimum[3];
    float maximum[3];
    unsigned level;
  };

  decltype(&C3dActorV1::Draw) g_drawV1;
  decltype(&C3dActorV2::Draw) g_drawV2;
  void (C3dActor::*g_destroy)();
  float g_spacing;
  std::vector<Levelled> g_levelled;                       // models drawn so far, in level order of assignment
  std::unordered_map<const C3dActor*, unsigned> g_index;  // actor -> position in g_levelled

  bool Touch(const Levelled& entry, const C3dActor& actor) {
    for (int axis = 0; axis < 3; ++axis) {
      if (entry.minimum[axis] > actor.maximum[axis] + kTouch || actor.minimum[axis] > entry.maximum[axis] + kTouch) {
        return false;
      }
    }
    return true;
  }

  unsigned Level(const C3dActor& actor) {
    const auto found = g_index.find(&actor);
    if (found != g_index.end()) return g_levelled[found->second].level;

    std::uint64_t used = 0;  // levels 0..63 taken by touching models
    for (const Levelled& entry : g_levelled) {
      if (entry.level < 64 && Touch(entry, actor)) used |= std::uint64_t(1) << entry.level;
    }
    unsigned level = 0;
    while (level < 64 && (used >> level & 1)) ++level;

    Levelled entry{&actor, {actor.minimum[0], actor.minimum[1], actor.minimum[2]},
                   {actor.maximum[0], actor.maximum[1], actor.maximum[2]}, level};
    g_index.emplace(&actor, static_cast<unsigned>(g_levelled.size()));
    g_levelled.push_back(entry);
    return level;
  }

  void Forget(const C3dActor* actor) {
    const auto found = g_index.find(actor);
    if (found == g_index.end()) return;
    const unsigned slot = found->second;
    g_index.erase(found);
    if (slot + 1 != g_levelled.size()) {
      g_levelled[slot] = g_levelled.back();
      g_index[g_levelled[slot].actor] = slot;
    }
    g_levelled.pop_back();
  }

  struct ActorV1Hook : C3dActorV1 {
    void DrawDetour(const float* matrix, bool clip) {
      const float saved = g_projectionDepthOffset;
      g_projectionDepthOffset = saved + static_cast<float>(Level(*this)) * g_spacing;
      (this->*g_drawV1)(matrix, clip);
      g_projectionDepthOffset = saved;
    }
  };

  struct ActorV2Hook : C3dActorV2 {
    void DrawDetour(const float* matrix, bool clip) {
      const float saved = g_projectionDepthOffset;
      g_projectionDepthOffset = saved + static_cast<float>(Level(*this)) * g_spacing;
      (this->*g_drawV2)(matrix, clip);
      g_projectionDepthOffset = saved;
    }
  };

  struct ActorHook : C3dActor {
    void DestroyDetour() {
      Forget(this);
      (this->*g_destroy)();
    }
  };
}

RO_PLUGIN_EXPORT bool RoPlugin_Init(const RoHostApi* host) {
  if (host->version < 6) {
    host->Log("%s: needs RoPluginHost API 6 for settings, found %u", kName, host->version);
    return false;
  }
  if (!host->SettingBool(kName, "SeparateModels")) {
    host->Log("%s: SeparateModels off, nothing to do", kName);
    return true;
  }
  g_spacing = static_cast<float>(host->SettingFloat(kName, "Spacing"));
  if (g_spacing <= 0.0f) {
    host->Log("%s: Spacing is 0, nothing to do", kName);
    return true;
  }
  host->Log("%s: overlapping models separated by %.3f per level", kName, g_spacing);
  return ro::HookVirtual<&C3dActorV1::Draw>(host, &ActorV1Hook::DrawDetour, g_drawV1, kName) &&
         ro::HookVirtual<&C3dActorV2::Draw>(host, &ActorV2Hook::DrawDetour, g_drawV2, kName) &&
         ro::HookNamed(host, "??1C3dActor@@UAE@XZ", &ActorHook::DestroyDetour, g_destroy, kName);
}
