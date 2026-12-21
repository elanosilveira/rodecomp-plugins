#include "SpellApi.h"
#include "Settings.h"
#include "RoPlugin.h"
#include "Contents/Effects/Core/EffectActor.h"
#include "Contents/Effects/Core/RagEffect.h"

namespace enhanced {
  namespace {
    SpellCallback g_callbacks[8];
    unsigned g_count;
    decltype(&CRagEffect::RenderAniClip) g_clip;
    struct SpellHook : CRagEffect {
      void Clip(EZeffectClip* clip, const EZeffectTransform* transform, int index, const matrix& view) {
        (this->*g_clip)(clip, transform, index, view);
        // Render checks global and party visibility, then numbers the first drawn layer zero.
        if (index || state.stateCnt < 0 || state.stateCnt >= state.duration || !GraphicsCore_InWorldRender()) return;
        // Animation duration is often a sentinel. Follow the brightest active layer instead.
        float alpha = transform->crA;
        for (int i = 1; i < scene.resourceData->clipCount && alpha < 255.f; ++i) {
          if (scene.layerDrawn[i] && scene.transforms[i].crA > alpha) alpha = scene.transforms[i].crA;
        }
        if (alpha < 1.f) return;
        const auto& p = state.parent->placement.position;
        const float opacity = alpha >= 255.f ? 1.f : alpha / 255.f;
        for (unsigned i = 0; i < g_count; ++i) g_callbacks[i](state.type, p.x, p.y, p.z, opacity);
      }
    };
  }
  bool GraphicsCore_RegisterSpell(SpellCallback callback) {
    if (!callback || g_count == _countof(g_callbacks)) return false;
    if (!g_clip && !ro::Hook(g_host, &CRagEffect::RenderAniClip, &SpellHook::Clip, g_clip, kName)) return false;
    g_callbacks[g_count++] = callback;
    return true;
  }
}
