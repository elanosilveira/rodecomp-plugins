// When the Direct3D 9 passes run. CRendererDX9::DrawQueues draws the world, then turns the depth test off and draws
// queue_01E0 first, then the other no-depth queues: the interface, cursor and minimap. CRendererDX9::DrawDepthQueue
// (hooked) runs the passes when it is called for queue_01E0; DeviceOwnerDX9::Close (hooked) releases their resources.
#include <d3d9.h>

#include "Post.h"
#include "PostDX9.h"
#include "ShadowsDX9.h"

#include "FrameState.h"
#include "Settings.h"

#include "RoPlugin.h"

#include "Render/DX9/DeviceOwnerDX9.h"
#include "Render/DX9/RendererDX9.h"

namespace enhanced {
  namespace {
    void (CRendererDX9::*g_drawDepthQueue)(bool, std::vector<DepthPrimitive>&);
    HRESULT (DeviceOwnerDX9::*g_close)();

    struct RendererHook : CRendererDX9 {
      void DrawDepthQueueDetour(bool sort, std::vector<DepthPrimitive>& queue) {
        if (&queue == &this->queue_01E0 && g_frame.pending) {
          g_frame.pending = false;
          RunPostDX9(this->nativeDevice);
        }
        (this->*g_drawDepthQueue)(sort, queue);
      }
    };

    struct DeviceOwnerHook : DeviceOwnerDX9 {
      HRESULT CloseDetour() {
        ReleasePostDX9();
        ReleaseShadowsDX9();
        return (this->*g_close)();
      }
    };
  }

  bool InstallPostDX9(const RoHostApi* host) {
    return ro::Hook(host, &CRendererDX9::DrawDepthQueue, &RendererHook::DrawDepthQueueDetour, g_drawDepthQueue, kName) &&
           ro::Hook(host, &DeviceOwnerDX9::Close, &DeviceOwnerHook::CloseDetour, g_close, kName);
  }
}
