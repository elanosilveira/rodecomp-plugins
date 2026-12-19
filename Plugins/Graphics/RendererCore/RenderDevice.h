#pragma once
#include "FastDraw.h"
#include <functional>
#include <mutex>

struct RenderCommand;
// Optional for the extended (DX12) driver. False leaves both passes to the queue fallback.
using AlphaSprites = bool (*)(FastDraw*, const SpriteSource*, UINT, std::uint32_t, const DrawConstants&);
extern "C" RENDERERCORE_API void RendererCore_SetAlphaSprites(AlphaSprites draw);
inline constexpr UINT MaxTextureDimension = 16384;

// Recursive lock taken once per draw call. Windows' locks (std::recursive_mutex through the game's old MSVCP140,
// critical sections, SRW locks) all go through ntdll's AutoBoost ownership tracking on release, which costs as much
// as the draw call itself. The lock is all but uncontended (only the map-loading thread competes, during loads), so
// it is an atomic owner id: free to take and release without contention, and the waiting thread yields its time
// slice while another holds it.
class RenderLock {
public:
  RenderLock() = default;
  RenderLock(const RenderLock&) = delete;
  RenderLock& operator=(const RenderLock&) = delete;
  void lock() {
    const LONG self = static_cast<LONG>(GetCurrentThreadId());
    if (m_owner == self) {
      ++m_depth;
      return;
    }
    for (unsigned spins = 0; _InterlockedCompareExchange(&m_owner, self, 0) != 0; ++spins) {
      if (spins < 64) {
        YieldProcessor();
      } else {
        SwitchToThread();
      }
    }
    m_depth = 1;
  }
  void unlock() {
    if (--m_depth == 0) {
      _InterlockedExchange(&m_owner, 0);
    }
  }

private:
  // Thread id of the holder, 0 when free. Compared to their own id by other threads, which it never holds for them.
  volatile LONG m_owner = 0;
  unsigned m_depth = 0;
};

// DeviceStateDX9's state block and API, recorded instead of sent to a device: RenderDevice::Draw turns it into a
// pipeline state and shader constants.
struct RENDERERCORE_API DeviceStateDX12 {
  DWORD render[210];
  DWORD textureStage[2][33];
  DWORD sampler[2][14];
  // The GPU textures of stages 0 and 1 (PluginTexture::Resource), null for none.
  GpuResource* textures[2];
  // Changes whenever render, textureStage or sampler may have changed: RenderDevice::Draw derives its pipeline key and
  // constants again only then.
  std::uint32_t version = 0;

  DeviceStateDX12();
  void Begin();
  void End();
  void SetRenderState(D3DRENDERSTATETYPE state, DWORD value);
  void SetSamplerState(UINT stage, D3DSAMPLERSTATETYPE state, DWORD value);
  void SetTexture(UINT stage, GpuResource* texture);
  void SetTextureStageState(UINT stage, D3DTEXTURESTAGESTATETYPE state, DWORD value);
};

class RENDERERCORE_API ScopedDeviceStateDX12 {
public:
  explicit ScopedDeviceStateDX12(DeviceStateDX12& state);
  ~ScopedDeviceStateDX12();
  ScopedDeviceStateDX12(const ScopedDeviceStateDX12&) = delete;
  ScopedDeviceStateDX12& operator=(const ScopedDeviceStateDX12&) = delete;

private:
  DeviceStateDX12* m_state;
  DWORD m_render[210];
  DWORD m_textureStage[2][33];
  DWORD m_sampler[2][14];
};

// Only asynchronous renderers need to retain submitted game queues, track frame copies,
// and offer native draw/stage callbacks. Direct drivers consume the game's queues in place.
struct RenderExtensions {
  struct Drawing {
    bool active = false;                       // inside CRendererDX12::DrawQueues
    unsigned sequence = 0;                     // RendererDX12_AddPublishCallback's sequence of the frame
    const RenderCommand* begin = nullptr;      // the frame's command copies, null when it draws the game's own
    const RenderCommand* end = nullptr;
    const RenderCommand* const* originals = nullptr;  // the game's command of each copy
  } drawing;

  virtual bool ThreadAllowed() const = 0;
  virtual bool Threaded() const = 0;
  virtual bool Deferring() const = 0;
  virtual void StartRenderThread() = 0;
  virtual void StopRenderThread() = 0;
  virtual void SetEarlySubmit(bool enabled) = 0;
  virtual bool Defer(std::function<void()> op) = 0;
  virtual void SubmitPacket() = 0;
  virtual void SyncCall(const std::function<void()>& call) = 0;
  virtual void FrameDrawn(unsigned sequence) = 0;
  virtual void WaitDrawn(unsigned frames) = 0;
  virtual void Publish(unsigned sequence) = 0;
  virtual bool Counting() const = 0;
  virtual void CountSort(std::size_t entries, LONGLONG ticks) = 0;
  virtual bool Timing() const = 0;
  virtual void CountQueues(const std::size_t* sizes, std::size_t count) = 0;
  virtual void Mark(const char* point) = 0;
  virtual void RunWorldCallbacks() = 0;
  virtual void RunStageCallbacks(unsigned stage) = 0;
  virtual bool RunDrawCallbacks(const void* command) = 0;
  virtual bool HasDrawCallbacks() const = 0;
  virtual bool DrawWanted(const void* command) const = 0;
  virtual void MapTexture(const void* owner, GpuResource* texture) = 0;
  virtual GpuResource* ResolveTexture(const void* owner) = 0;
};

class RenderDevice {
public:
  virtual ~RenderDevice() = default;
  virtual HRESULT Initialize(HWND window, UINT width, UINT height, const char* displayDevice, bool uncapped) = 0;
  virtual HRESULT Resize(UINT width, UINT height) = 0;
  virtual HRESULT Present() = 0;
  virtual void Clear(bool color, bool depth, DWORD argb) = 0;
  virtual void SetRenderTarget(GpuResource* target) = 0;
  virtual void Blit(GpuResource& source, const RECT& from, const RECT& to) = 0;
  virtual GpuResource* AllocateTexture(UINT width, UINT height, bool renderTarget) = 0;
  virtual void RetireTexture(const void* owner, GpuResource* texture) = 0;
  virtual void UploadTexture(GpuResource& texture, const std::uint32_t* pixels, UINT pitch, UINT x, UINT y, UINT width, UINT height) = 0;
  virtual std::vector<std::uint32_t> ReadScene() = 0;
  virtual void WriteScene(const std::uint32_t* pixels) = 0;
  RENDERERCORE_API void Draw(D3DPRIMITIVETYPE type, UINT primitiveCount, const void* vertices, UINT vertexCount, UINT stride,
                             const std::uint16_t* indices, UINT indexCount, bool lightmapped);
  void SetOptimized(bool enabled) { m_optimized = enabled; }
  using Lock = std::unique_lock<RenderLock>;
  Lock HoldLock() { return Lock(m_lock); }
  bool Deferring() const { return extensions && extensions->Deferring(); }
  void Mark(const char* point) { if (extensions) extensions->Mark(point); }
  void MapTexture(const void* owner, GpuResource* texture) { if (extensions) extensions->MapTexture(owner, texture); }
  // The texture draws go to, null for the scene.
  GpuResource* DrawTarget() { return Target(); }
  RenderExtensions* extensions = nullptr;
  NativeDevice* native = nullptr;
  FastDraw* fast = nullptr;
  bool fastEnabled = false;
  bool DrawSprites(const SpriteQuad* quads, UINT count);
  bool DrawAlphaSprites(const SpriteSource* sprites, UINT count);
  DeviceStateDX12 state;
  HWND window = nullptr;
  UINT width = 0, height = 0;

protected:
  virtual void SubmitDraw(D3D_PRIMITIVE_TOPOLOGY topology, UINT count, const void* vertices, UINT vertexCount, UINT stride,
                          const std::uint16_t* indices, std::uint32_t key, const DrawConstants& constants) = 0;
  virtual GpuResource* Target() = 0;
  RenderLock m_lock;
  volatile bool m_optimized = true;
  bool m_lost = false;

private:
  struct DerivedState {
    std::uint32_t version = ~0u;
    const GpuResource* target = nullptr;
    UINT targetWidth = 0, targetHeight = 0;
    bool lightmapped = false;
    std::uint32_t key = 0;
    DrawConstants constants = {};
  } m_derived;
  const DerivedState& Pipeline(bool lightmapped);
  void DeriveState(DerivedState& derived, const GpuResource& target, bool textureTarget, bool lightmapped);
  std::vector<std::uint16_t> m_fanIndices;
};
