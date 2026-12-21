#include "Lighting.h"
#include "RoPlugin.h"

#include "Contents/Actors/GameActor.h"
#include "Network/Packets/NoticeEnums.h"
#include "Render/Renderer.h"

namespace lighting {
  namespace {
    decltype(&CGameActor::SetRenderInfo) g_setRenderInfo;

    struct ActorHook : CGameActor {
      void SetRenderInfoDetour(const float* bounds, float x, float y) {
        // Both SpriteLayerRenderer and DrawSprite submit the drawn rectangle here,
        // before picking inflates it to a minimum size. Empty layers leave inverted bounds.
        if ((objectType == PC_TYPE || objectType == NPC_MOB_TYPE) && render.visible && render.enabled &&
            bounds[0] < bounds[2] && bounds[1] < bounds[3] && bounds[4] > 0.0f && y > bounds[1]) {
          const auto& viewport = g_renderer->viewport;
          if (bounds[2] > 0.0f && bounds[3] > 0.0f && bounds[0] < viewport.width && bounds[1] < viewport.height) {
            // Invert ProjectViewport at the feet's reciprocal depth. Sprites are
            // billboards; use the farther edge for poses offset from the anchor.
            const float left = x - bounds[0];
            const float right = bounds[2] - x;
            const float halfWidth = (left > right ? left : right) / (viewport.scaleX * bounds[4]);
            const float height = (y - bounds[1]) / (viewport.scaleY * bounds[4]);
            const auto& feet = placement.position;
            AddActor(feet.x, feet.y, feet.z, halfWidth, height);
          }
        }
        (this->*g_setRenderInfo)(bounds, x, y);
      }
    };
  }

  bool InstallActors(const RoHostApi* host) {
    return ro::HookVirtual<&CGameActor::SetRenderInfo>(host, &ActorHook::SetRenderInfoDetour, g_setRenderInfo, kName);
  }
}
