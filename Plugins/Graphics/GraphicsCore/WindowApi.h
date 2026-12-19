#pragma once

class CView;
struct RenderLayerFrame;
struct RenderLayerTarget;

namespace enhanced {
  // Borrowed for the final world pass, at the frame's resolution. Null for an inactive contribution.
  struct WindowTargets {
    RenderLayerTarget* glass;  // RG32F: ungraded fraction and view depth
    RenderLayerTarget* pool;   // RGBA16F: incident light and red-weighted view depth / 1024
  };

  struct WindowCallbacks {
    bool (*command)(const char* text);
    // After world submission, before the opaque stage. Reset the frame even when the cycle is inactive.
    void (*prepare)(const CView& view, bool skyActive, float night);
    void (*forget)();  // before the world and its models are destroyed
    WindowTargets (*targets)(const RenderLayerFrame& frame);  // after sprites, before colour grading
  };

  // Register once in RoPlugin_Init. A disabled effect may register only its command handler.
  extern "C" GRAPHICSCORE_API bool GraphicsCore_RegisterWindows(const WindowCallbacks& callbacks);

  // (1.1.0) The night light pool, for other local lights (torches) to shine out of the night as the windows' do.
  // Register once in RoPlugin_Init: the final pass then reads the pool even without a window provider.
  extern "C" GRAPHICSCORE_API void GraphicsCore_RegisterLightPool();
  // In a stage callback (RenderLayerStage_Alpha): this frame's pool, encoded as WindowTargets::pool (add into it, ONE
  // ONE on all four channels: rgb incident light, a = red * view depth / 1024). The windows' pool when they drew one,
  // else GraphicsCore's own, cleared on the first call of the frame. Null when the final pass will not light with it
  // (no sky provider this frame, post-processing unavailable): draw the light directly instead.
  extern "C" GRAPHICSCORE_API RenderLayerTarget* GraphicsCore_LightPool(const RenderLayerFrame& frame);
  // (1.2.0) The fires' light pool (register with GraphicsCore_RegisterLightPool), applied after the night grade as a
  // lit surface in its own colours rather than as incident light. Add into it, ONE ONE on all four channels: rgb the
  // light's colour (its channels summing to 1) times its amount, a = amount * view depth / 1024. GraphicsCore's own,
  // cleared on the first call of the frame; null as GraphicsCore_LightPool.
  extern "C" GRAPHICSCORE_API RenderLayerTarget* GraphicsCore_TorchPool(const RenderLayerFrame& frame);
}
