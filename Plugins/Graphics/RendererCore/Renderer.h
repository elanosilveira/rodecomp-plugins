#ifndef RAGEXE_PLUGIN_RENDERERCORE_RENDERER_H
#define RAGEXE_PLUGIN_RENDERERCORE_RENDERER_H

#include "Render/Renderer.h"

#include "RenderDevice.h"
#include "Texture.h"
#include "RoPlugin.h"

#include <cstdint>
#include <cstring>
#include <list>
#include <memory>
#include <vector>

// The addresses of a pool's elements, for a membership test of one probe. Each pool element is its own deque block
// (40 bytes and more), so no address range covers a pool; its elements never move, and it only grows, so the table
// is built again only when the pool's size changed.
struct QueuePoolIndex {
  std::vector<const void*> slots;
  std::size_t built = ~std::size_t(0);

  template <class Deque>
  void Update(const Deque& pool) {
    if (pool.size() == this->built) return;
    this->built = pool.size();
    std::size_t capacity = 16;
    while (capacity < pool.size() * 2) capacity <<= 1;
    this->slots.assign(capacity, nullptr);
    for (const auto& element : pool) {
      std::size_t i = Hash(&element) & (capacity - 1);
      while (this->slots[i]) i = (i + 1) & (capacity - 1);
      this->slots[i] = &element;
    }
  }
  bool Contains(const void* address) const {
    if (this->slots.empty()) return false;
    const std::size_t mask = this->slots.size() - 1;
    for (std::size_t i = Hash(address) & mask; this->slots[i]; i = (i + 1) & mask) {
      if (this->slots[i] == address) return true;
    }
    return false;
  }
  static std::size_t Hash(const void* address) {
    return (reinterpret_cast<std::uintptr_t>(address) >> 3) * 2654435761u >> 7;
  }
};

// Same monotonic float key for the retained queue and the per-frame radix sort.
inline std::uint32_t DepthOrder(float depth) {
  if (depth == 0.0f) return 0x80000000u;
  std::uint32_t bits;
  std::memcpy(&bits, &depth, sizeof(bits));
  return (bits & 0x80000000u) ? ~bits : (bits | 0x80000000u);
}

struct EffectVertices {
  static constexpr unsigned blockSize = 16384;
  // A captured world can outlive the packet that originally submitted these blocks.
  std::vector<std::shared_ptr<RenderVertex[]>> blocks;
  unsigned active = 0, used = 0;
  void Reset() { active = used = 0; }
};

// What PluginRenderer::DrawQueues reads of a frame: the game's queues, swapped in. Without the render thread they are
// swapped back after the draw. With it (PluginRenderer::Snapshot) the frame keeps them, and the game's four pools
// too: the game gets this frame's previous queues and pools (drawn by then) for its next frame, so the commands and
// vertices it took from its pools are drawn where they are. Only what the game owns elsewhere (commands that are
// members of effects and windows, vertices of effects' triangles) is copied. Commands keep the game's CTexture*
// (RenderDevice::ResolveTexture).
struct PluginFrameQueues {
  PluginFrameQueues() = default;
  PluginFrameQueues(const PluginFrameQueues&) = delete;
  PluginFrameQueues& operator=(const PluginFrameQueues&) = delete;
  ~PluginFrameQueues();

  std::vector<RenderCommand*> opaque, preOpaque, postOpaque, secondaryOpaque, customBlend, topmostCustomBlend;
  std::vector<DepthPrimitive> depthSortedAlpha, alphaTested, noDepthAlpha, alpha, secondaryAlpha, depthSortedAdditive, additive,
    noDepthAdditive, topmostAlpha, highAlphaRef, noDepthCustomBlend;
  std::vector<LightmappedPrimitive*> lightmapped;
  std::vector<LightmappedCommand*> auxiliary;

  // The game's pools while the frame holds them (RenderThread).
  decltype(RenderCommandPool::m_commands) commandPool;
  decltype(RenderPrimitivePool::m_commands) primitivePool;
  decltype(LightmappedPrimitivePool::m_commands) lightmappedPool;
  decltype(RenderVertexPool::m_active) vertexActive;
  QueuePoolIndex commandIndex, primitiveIndex;  // of commandPool and primitivePool, moved with them

  bool fogDirty = false;
  int fogEnabled = 0;
  std::uint32_t fogColor = 0, fogRange = 0, fogVertexMode = 0;
  float fogStart = 0, fogEnd = 0, fogDensity = 0;
  unsigned char twoPass = 0;
  bool lightmapOn = false;
  unsigned char multitexture = 0;
  unsigned sequence = 0;
  bool batchSprites = false;

  // Copies of what the game owns outside its pools, sized before they are filled (pointers into them stay valid).
  // Depth ties sort by the game's command address (originals), as the game's renderer orders them.
  // A replay references immutable world commands. Keep their storage alive until this frame slot is recycled.
  std::shared_ptr<const PluginFrameQueues> retainedWorld;
  EffectVertices effects;
  std::vector<RenderCommand> commands;
  std::vector<const RenderCommand*> originals;
  std::vector<LightmappedCommand> lightmappedCommands;
  std::vector<RenderVertex> vertices;
  std::vector<LightmappedVertex> lightmappedVertices;
  std::vector<std::uint16_t> indices;
  // The vertex pool's blocks the frame holds: vertices there are drawn in place.
  std::vector<std::pair<const RenderVertex*, const RenderVertex*>> vertexRanges;

  // The address depth ties sort by: the game's command for a copy.
  const RenderCommand* OrderKey(const RenderCommand* command) const {
    const RenderCommand* const first = this->commands.data();
    return command >= first && command < first + this->commands.size() ? this->originals[command - first] : command;
  }
};

// CRendererDX9 on RenderDevice. The CRenderer base is untouched: the game calls
// static_cast<CRendererDX9*>(g_renderer)->Submit(...), which only uses base queues and fog.
class PluginRenderer : public CRenderer {
public:
  explicit PluginRenderer(RenderDevice& device);
  ~PluginRenderer() override;
  void SetCamera(const float* eye, const float* target, const float* up) override;
  void SetLighting(const float* direction, const float* diffuse, const float* ambient) override;
  void SetClearColor(unsigned color) override;
  void SetFog(int enabled) override;
  void ClearDepth(int clearColor) override;
  void ClearWorld() override;
  bool Draw() override;
  void Present(bool option) override;
  float FPS() const override;
  void CaptureBackBuffer() override;
  void RestoreBackBuffer() override;
  void DrawAuxiliaryPrimitive(LightmappedCommand* primitive) override;
  void DrawLightmappedPrimitive(LightmappedPrimitive* primitive) override;
  void DrawPrimitive(RenderCommand* primitive) override;
  bool RenderToTexture(int width, int height, const std::list<RenderCommand*>& primitives, CTexture*& texture) override;
  int SaveBitmap(const char* filename, CBitmapRes* overlay) override;
  int SaveJpeg(const char* filename, CBitmapRes* overlay) override;
  void CleanupTextures() override;
  bool SaveLogo(std::string filename) override;
  int LockBackBuffer() override;
  void UnlockBackBuffer() override;

  void SetTextureMode(int mode);
  void DrawDepthQueue(bool sort, std::vector<DepthPrimitive>& queue);
  void DrawSpriteRuns(const std::vector<DepthPrimitive>& entries, bool alphaRef, bool fixed = false);
  SpriteQuad m_sprites[512];
  // Render-thread scratch, consumed only by the two consecutive sorted alpha passes.
  std::vector<SpriteSource> m_sortedSprites;
  bool PrepareSortedSprites(const std::vector<DepthPrimitive>& entries);
  void DrawSortedSprites(std::vector<DepthPrimitive>& entries);
  void DrawOpaqueQueues();
  void DrawGroundQueues();
  void DrawAlphaQueues();
  void DrawAuxiliaryQueue();
  void DrawBaseQueue();
  // The frame `queues` (m_queues while it draws), as CRendererDX9::DrawQueues.
  void DrawQueues(PluginFrameQueues& queues);
  void ApplyFog();
  // The GPU side a queued CTexture* stands for in the frame being drawn.
  GpuResource* Texture(const CTexture* texture) {
    if (!texture) return nullptr;
    if (device->extensions) return device->extensions->ResolveTexture(texture);
    return static_cast<PluginTexture*>(const_cast<CTexture*>(texture))->Resource();
  }
  bool SaveScreenshot(const char* filename, int format, CTexture* overlay, const tagRECT* rectangle);

  RenderDevice* device;
  std::shared_ptr<const PluginFrameQueues> replayWorld;
  EffectVertices effects;
  unsigned clearColor = 0;
  unsigned lastTick = 0;
  unsigned frames = 0;
  float fps = 0.0f;

private:
  bool SaveBitmapResource(const char* filename, int format, CBitmapRes* overlay);
  void Draw(D3DPRIMITIVETYPE type, const void* vertices, int vertexCount, UINT stride, const std::uint16_t* indices, UINT indexCount, bool lightmapped);
  void DrawLightmapped(const LightmappedCommand* primitive);
  // The fog and options of this frame, read on the game's thread.
  void CaptureState(PluginFrameQueues& queues);
  // Moves the frame's queues and pools into `queues` and copies what lives outside the pools (RenderThread).
  void Snapshot(PluginFrameQueues& queues);
  QueuePoolIndex m_commandIndex, m_primitiveIndex;  // of the pools the game holds now

  // Picks the render thread and early submit by measurement (Tuner::Frame): at idle the hand-off and the extra
  // executes cost more than they save; with many actors the render thread wins.
  struct Tuner {
    static constexpr int kChoices = 4;         // bit 0: render thread, bit 1: early submit
    static constexpr int kSlicesPerChoice = 3;
    int choice = 3;                             // in use
    int candidate = -1;                         // won the last round by the margin; switched to if it wins this one
    int slice = -1;                             // in a round: the slice being run, -1 between rounds
    LONGLONG sliceStart = 0;
    unsigned sliceFrames = 0;
    std::vector<double> samples[kChoices];      // ms per frame of each slice this round
    LONGLONG settledAt = 0;
    // RENDERERDX12_TUNE=0: no measuring, the choice of 2.0 (the render thread with its setting, early submit on);
    // RENDERERDX12_MODE=0..3 fixes the choice instead (bit 0 render thread, bit 1 early submit).
    int fixed = -2;  // -2 not read yet, -1 measure
    void Frame(bool threadAllowed, int& out);
  } m_tuner;

  PluginFrameQueues* m_queues = nullptr;   // the frame DrawQueues draws
  PluginFrameQueues m_direct;              // RenderThread off: the game's queues, swapped in for the draw
  // Two packets may be in flight while the producer builds the third. Only the producer
  // owns these slots; the previous publication fence guarantees each reuse is safe.
  std::unique_ptr<PluginFrameQueues> m_slots[3];
  unsigned m_sequence = 0;               // frames drawn, for RendererDX12_AddPublishCallback

  std::vector<std::uint32_t> m_captured;
  std::vector<std::uint32_t> m_lockedBackBuffer;
};

extern PluginRenderer* g_worldRenderer;
// The FastGeometry setting: sprite batching and the view culling cache (SpatialCache.cpp).
extern bool g_fastGeometry;
bool InstallSpatialCache(const RoHostApi* host);

#endif
