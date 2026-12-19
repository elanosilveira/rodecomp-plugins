// World callbacks on native renderers (NativeWorld.h): the queues' callback points (RenderExtensions, as RendererDX12
// implements them) for a NativeDevice that is also a NativeWorldDevice. One layer subscribes (RenderLayer); with none,
// every call returns at once and the renderer draws as before.
// Native renderers draw on the game's thread (no render thread): a frame is published just before its queues are
// drawn (PluginRenderer::Draw), so publishing and drawing see the same frame.
#include "NativeWorld.h"

#include "RenderDevice.h"
#include "Texture.h"

namespace {
  NativeWorldLayer g_layer;
  bool g_subscribed;
  NativeWorldDevice* g_device;  // the native renderer in use that offers callbacks
  RenderDevice* g_owner;
  unsigned g_sequence;

  class NativeWorldExtensions final : public RenderExtensions {
  public:
    NativeWorldExtensions(RenderDevice& owner, NativeWorldDevice& device) : m_owner(owner), m_device(device) {}

    bool ThreadAllowed() const override { return false; }
    bool Threaded() const override { return false; }
    bool Deferring() const override { return false; }
    void StartRenderThread() override {}
    void StopRenderThread() override {}
    void SetEarlySubmit(bool) override {}
    bool Defer(std::function<void()>) override { return false; }
    void SubmitPacket() override {}
    void SyncCall(const std::function<void()>& call) override { call(); }
    void FrameDrawn(unsigned) override {}
    void WaitDrawn(unsigned) override {}
    void Publish(unsigned sequence) override {
      g_sequence = sequence;
      m_continued = false;
      if (g_subscribed && g_layer.publish) g_layer.publish(sequence, g_layer.user);
    }
    bool Counting() const override { return false; }
    void CountSort(std::size_t, LONGLONG) override {}
    bool Timing() const override { return false; }
    void CountQueues(const std::size_t*, std::size_t) override {}
    void Mark(const char*) override {}

    void RunWorldCallbacks() override {
      if (!g_subscribed || !g_layer.world || !Wanted(2)) return;
      NativeWorldContext context;
      if (!Begin(context)) return;
      g_layer.world(context, g_layer.user);
      m_device.EndWorldCallback();
    }
    void RunStageCallbacks(unsigned stage) override {
      if (!g_subscribed || !g_layer.stage || !Wanted(stage)) return;
      NativeWorldContext context;
      if (!Begin(context)) return;
      g_layer.stage(context, stage, g_layer.user);
      m_device.EndWorldCallback();
    }
    bool RunDrawCallbacks(const void* command) override {
      if (!drawing.active || !HasDrawCallbacks() || m_owner.DrawTarget() || !DrawWanted(command)) {
        m_continued = false;
        return false;
      }
      const bool continued = m_continued;
      NativeWorldContext context;
      if (!Begin(context)) return false;
      NativeWorldDraw draw = {command, 0, 0, continued};
      GpuResource* texture = m_owner.state.textures[0];
      if (!m_device.CallbackTexture(texture, draw.texture, draw.textureView)) {
        m_device.EndWorldCallback();
        return false;
      }
      draw.textureWidth = texture ? texture->width : 1;
      draw.textureHeight = texture ? texture->height : 1;
      const DWORD* rs = m_owner.state.render;
      draw.alphaTest = rs[D3DRS_ALPHATESTENABLE];
      draw.alphaFunction = rs[D3DRS_ALPHAFUNC];
      draw.alphaReference = rs[D3DRS_ALPHAREF];
      const bool drawn = g_layer.draw(context, draw, g_layer.user);
      m_device.EndWorldCallback();
      m_continued = drawn;
      return drawn;
    }
    void GameDraw() { m_continued = false; }
    bool HasDrawCallbacks() const override {
      return g_subscribed && g_layer.draw && (!drawing.active || Wanted(3));
    }
    bool DrawWanted(const void* command) const override {
      return !g_layer.filter || g_layer.filter(command, g_layer.user);
    }
    // The game's own CTexture* in the frame being drawn: native renderers have no render thread to map for.
    void MapTexture(const void*, GpuResource*) override {}
    GpuResource* ResolveTexture(const void* owner) override {
      return owner ? static_cast<PluginTexture*>(static_cast<CTexture*>(const_cast<void*>(owner)))->Resource() : nullptr;
    }

  private:
    bool Wanted(unsigned stage) const {
      return !g_layer.demand || g_layer.demand(drawing.active ? drawing.sequence : g_sequence, stage);
    }
    bool Begin(NativeWorldContext& context) {
      // Callbacks draw onto the scene; a texture target (RenderToTexture) has none of the world on it.
      if (m_owner.DrawTarget()) return false;
      context = {};
      context.width = m_owner.width;
      context.height = m_owner.height;
      if (!m_device.BeginWorldCallback(context)) return false;
      // Anything the callback binds replaces the game's: the next game draw is not a continued callback draw.
      m_continued = false;
      return true;
    }

    RenderDevice& m_owner;
    NativeWorldDevice& m_device;
    bool m_continued = false;
  };
}

void DeleteNativeWorld(RenderExtensions* world) {
  delete static_cast<NativeWorldExtensions*>(world);
}

void NativeGameDraw(RenderExtensions* world) {
  if (world) static_cast<NativeWorldExtensions*>(world)->GameDraw();
}

extern "C" RENDERERCORE_API bool RendererCore_NativeSubscribed() { return g_subscribed; }

RenderExtensions* MakeNativeWorldExtensions(RenderDevice& owner, NativeDevice* driver) {
  auto* device = dynamic_cast<NativeWorldDevice*>(driver);
  if (!device) return nullptr;
  g_device = device;
  g_owner = &owner;
  return new NativeWorldExtensions(owner, *device);
}

void ForgetNativeWorld(RenderDevice& owner) {
  if (g_owner != &owner) return;
  // The layer lets go of the device while it is still alive.
  NativeDevice::QueueContext previous;
  if (g_subscribed) owner.native->BindQueueContext(previous);
  if (g_subscribed && g_layer.release) g_layer.release(g_layer.user);
  g_device = nullptr;
  g_owner = nullptr;
}

extern "C" RENDERERCORE_API bool RendererCore_SetNativeWorld(const NativeWorldLayer* layer) {
  g_subscribed = layer != nullptr;
  g_layer = layer ? *layer : NativeWorldLayer{};
  return true;
}

extern "C" RENDERERCORE_API void RendererCore_NativeImageDestroyed(std::uint64_t image, std::uint64_t view) {
  if (g_subscribed && g_layer.forget) g_layer.forget(image, view, g_layer.user);
}

extern "C" RENDERERCORE_API unsigned RendererCore_NativeApi() {
  return g_device ? g_device->WorldApi() : 0u;
}

extern "C" RENDERERCORE_API unsigned RendererCore_DrawingSequence() {
  return g_owner && g_owner->extensions && g_owner->extensions->drawing.active ? g_owner->extensions->drawing.sequence : g_sequence;
}

extern "C" RENDERERCORE_API bool RendererCore_NativeTexture(const void* texture, std::uint64_t* image, std::uint64_t* view, unsigned* width,
                                                            unsigned* height) {
  if (!g_device || !image || !view) return false;
  GpuResource* resource =
      texture ? static_cast<PluginTexture*>(static_cast<CTexture*>(const_cast<void*>(texture)))->Resource() : nullptr;
  if (!g_device->CallbackTexture(resource, *image, *view)) return false;
  if (width) *width = resource ? resource->width : 1;
  if (height) *height = resource ? resource->height : 1;
  return true;
}
