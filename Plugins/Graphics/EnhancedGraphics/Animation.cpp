// SmoothAnimations: C3dActorV2::Update (hooked) poses RSM2 map objects (windmills, flags, water wheels) at
// (GetTickCount() - startTick) * speed truncated to whole milliseconds of animation, read from a 15.6 ms clock: the
// pose steps visibly. The detour lets the game update (playback, looping, startTick) and then, in the DX9/12 world,
// poses the model again at the same moment measured with the high-resolution counter, as a fraction, which the
// tracks' float keyframe sampling interpolates. Game logic never reads the pose, so only the picture changes.
// Legacy RSM1 tracks sample integer frames only and keep their animation.
#include "Animation.h"
#include "Settings.h"
#include "WorldFrame.h"
#include "RoPlugin.h"

#include "Contents/Models/ModelActor.h"

#include <windows.h>

namespace enhanced {
  namespace {
    void (C3dActorV2::*g_update)();
    double g_millisecondsPerCount;
    LARGE_INTEGER g_origin;
    DWORD g_originTick;

    // Milliseconds since g_originTick on GetTickCount's scale, with sub-millisecond precision.
    double PreciseTick() {
      LARGE_INTEGER now;
      QueryPerformanceCounter(&now);
      return g_originTick + (now.QuadPart - g_origin.QuadPart) * g_millisecondsPerCount;
    }

    struct ActorHook : C3dActorV2 {
      void UpdateDetour() {
        (this->*g_update)();
        if (!g_settings.smoothAnimations || !InWorldRender() || this->speed == 0.0f || this->duration <= 1.0) return;
        double frame = (PreciseTick() - static_cast<double>(this->startTick)) * this->speed;
        // The coarse tick the game used can be up to one period ahead or behind: stay in the clip it chose.
        if (frame < 0.0) frame = 0.0;
        if (this->playback == MODEL_PLAYBACK_ONCE) {
          frame = frame < this->duration - 1.0 ? frame : this->duration - 1.0;
        } else if (frame >= this->duration) {
          frame -= this->duration * static_cast<int>(frame / this->duration);
        }
        this->Animate(frame);
      }
    };
  }

  bool InstallAnimation(const RoHostApi* host) {
    LARGE_INTEGER frequency;
    if (!QueryPerformanceFrequency(&frequency)) return false;
    g_millisecondsPerCount = 1000.0 / static_cast<double>(frequency.QuadPart);
    // Pin the precise clock to GetTickCount at the same moment, so it measures on the game's startTick scale.
    g_originTick = GetTickCount();
    QueryPerformanceCounter(&g_origin);
    return ro::HookVirtual<&C3dActorV2::Update>(host, &ActorHook::UpdateDetour, g_update, kName);
  }
}
