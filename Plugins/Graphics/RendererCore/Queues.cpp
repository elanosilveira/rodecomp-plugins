// Port of the game's DX9 queue drawing (TextureModesDX9, QueuedDrawingDX9, Opaque/Alpha/GroundQueuesDX9): the same
// DeviceStateDX9 calls, recorded by DeviceStateDX12.
#include "Renderer.h"
#include "FrameStats.h"
#include "OptimizeSwitchApi.h"
#include "QueueBatch.h"

#include "Contents/Configuration/ServiceOptions.h"
#include "Render/Primitives/RenderQueues.h"
#include "Render/Primitives/TextureQuad.h"
#include "UI/GameSettings/TalkType.h"

#include <algorithm>
#include <cstdint>
#include <cstring>
#include <vector>

namespace {
  // Ordered by depth, then by the game's command address for equal depths (its order; a copy in
  // PluginFrameQueues::commands counts as the command it copies), the depth's bits made monotonic (-0 counts as +0, as
  // the float comparison does). One 64-bit key per entry: the monotonic depth bits above the game's 32-bit command address. Entries with equal
  // keys are the same command at the same depth, so their order does not show. Already in order (a static view):
  // nothing moves. Otherwise an LSD radix sort on 11-bit digits, skipping the digits every key shares (most of the
  // address bits).
  void SortByDepth(const PluginFrameQueues& frame, std::vector<DepthPrimitive>& queue, RenderDevice& device) {
    const std::size_t n = queue.size();
    if (n < 2) return;
    const SortTimer sortTimer(n);
    LARGE_INTEGER start;
    if (device.extensions && device.extensions->Counting()) QueryPerformanceCounter(&start);
    struct Item {
      std::uint64_t key;
      DepthPrimitive entry;
    };
    thread_local std::vector<Item> items, scratch;
    ReserveCounted(items, n);
    items.resize(n);
    bool ordered = true;
    for (std::size_t i = 0; i < n; ++i) {
      const auto bits = DepthOrder(queue[i].depth);
      static_assert(sizeof(void*) == 4, "the command address fits the key's low half");
      const auto address = static_cast<std::uint32_t>(reinterpret_cast<std::uintptr_t>(frame.OrderKey(queue[i].primitive)));
      items[i] = {std::uint64_t(bits) << 32 | address, queue[i]};
      ordered = ordered && (i == 0 || items[i - 1].key <= items[i].key);
    }
    if (!ordered) {
      std::uint64_t all = ~std::uint64_t(0), any = 0;
      for (const Item& item : items) all &= item.key, any |= item.key;
      const std::uint64_t varying = all ^ any;
      ReserveCounted(scratch, n);
      scratch.resize(n);
      std::size_t counts[2048];
      for (unsigned shift = 0; shift < 64; shift += 11) {
        if (!((varying >> shift) & 0x7FF)) continue;
        std::memset(counts, 0, sizeof(counts));
        for (const Item& item : items) ++counts[(item.key >> shift) & 0x7FF];
        std::size_t total = 0;
        for (std::size_t& count : counts) {
          const std::size_t c = count;
          count = total;
          total += c;
        }
        for (const Item& item : items) scratch[counts[(item.key >> shift) & 0x7FF]++] = item;
        items.swap(scratch);
      }
      for (std::size_t i = 0; i < n; ++i) queue[i] = items[i].entry;
    }
    if (device.extensions && device.extensions->Counting()) {
      LARGE_INTEGER end;
      QueryPerformanceCounter(&end);
      device.extensions->CountSort(n, end.QuadPart - start.QuadPart);
    }
  }

  bool WritesDepth(const RenderCommand& command) {
    return (command.depthFlags & 0xFFu) != 0 && (command.depthFlags & 0xFF00u) != 0;
  }

  // The game's std::sort by texture (then lightmap), skipped when already in order (a static view keeps its order).
  template <class Command>
  bool TextureBefore(const Command* left, const Command* right) {
    const auto first = reinterpret_cast<std::uintptr_t>(left->texture);
    const auto second = reinterpret_cast<std::uintptr_t>(right->texture);
    if constexpr (requires { left->lightmap; }) {
      if (first != second) return first < second;
      return reinterpret_cast<std::uintptr_t>(left->lightmap) < reinterpret_cast<std::uintptr_t>(right->lightmap);
    } else {
      return first < second;
    }
  }
  template <class Command>
  void SortByTexture(std::vector<Command*>& queue) {
    if (queue.size() < 2) return;
    const SortTimer sortTimer(queue.size());
    // Null slots (cleared commands) sort as the opaque queues' comparator would see them: never dereferenced here.
    const auto before = [](const Command* left, const Command* right) {
      if (!left || !right) return !left && right;
      return TextureBefore(left, right);
    };
    if (!std::is_sorted(queue.begin(), queue.end(), before)) std::sort(queue.begin(), queue.end(), before);
  }

  // One merged draw of a QueueBatch run.
  template <class Vertex>
  void DrawBatch(RenderDevice& device, const QueueBatch::Batch<Vertex>& batch, unsigned commands, bool lightmapped) {
    device.Draw(D3DPT_TRIANGLELIST, batch.IndexCount() / 3, batch.Vertices(), batch.VertexCount(), sizeof(Vertex), batch.Indices(),
                batch.IndexCount(), lightmapped);
    CountQueueBatch(1, commands);
  }
}


void PluginRenderer::SetTextureMode(int mode) {
  switch (mode) {
    case 0:
      this->device->state.SetTextureStageState(0, D3DTSS_TEXCOORDINDEX, 0);
      this->device->state.SetTextureStageState(0, D3DTSS_COLOROP, D3DTOP_MODULATE);
      this->device->state.SetTextureStageState(0, D3DTSS_COLORARG1, D3DTA_TEXTURE);
      this->device->state.SetTextureStageState(0, D3DTSS_COLORARG2, D3DTA_DIFFUSE);
      this->device->state.SetTextureStageState(0, D3DTSS_ALPHAOP, D3DTOP_MODULATE);
      this->device->state.SetTextureStageState(0, D3DTSS_ALPHAARG1, D3DTA_TEXTURE);
      this->device->state.SetTextureStageState(0, D3DTSS_ALPHAARG2, D3DTA_DIFFUSE);
      this->device->state.SetTextureStageState(1, D3DTSS_COLOROP, D3DTOP_DISABLE);
      this->device->state.SetTextureStageState(1, D3DTSS_ALPHAOP, D3DTOP_DISABLE);
      break;
    case 1:
    case 2:
      this->device->state.SetTextureStageState(0, D3DTSS_TEXCOORDINDEX, 0);
      this->device->state.SetTextureStageState(0, D3DTSS_COLORARG1, D3DTA_TEXTURE);
      this->device->state.SetTextureStageState(0, D3DTSS_COLOROP, D3DTOP_MODULATE);
      this->device->state.SetTextureStageState(0, D3DTSS_COLORARG2, D3DTA_DIFFUSE);
      this->device->state.SetTextureStageState(0, D3DTSS_ALPHAARG1, D3DTA_TEXTURE);
      this->device->state.SetTextureStageState(0, D3DTSS_ALPHAOP, D3DTOP_SELECTARG1);
      this->device->state.SetTextureStageState(1, D3DTSS_COLOROP, D3DTOP_DISABLE);
      this->device->state.SetTextureStageState(1, D3DTSS_ALPHAOP, D3DTOP_DISABLE);
      break;
    case 3:
      this->device->state.SetTextureStageState(0, D3DTSS_TEXCOORDINDEX, 0);
      this->device->state.SetTextureStageState(0, D3DTSS_COLORARG1, D3DTA_TEXTURE);
      this->device->state.SetTextureStageState(0, D3DTSS_COLOROP, D3DTOP_ADD);
      this->device->state.SetTextureStageState(0, D3DTSS_COLORARG2, D3DTA_DIFFUSE);
      this->device->state.SetTextureStageState(0, D3DTSS_ALPHAOP, D3DTOP_SELECTARG2);
      this->device->state.SetTextureStageState(0, D3DTSS_ALPHAARG2, D3DTA_DIFFUSE);
      this->device->state.SetTextureStageState(1, D3DTSS_COLOROP, D3DTOP_DISABLE);
      this->device->state.SetTextureStageState(1, D3DTSS_ALPHAOP, D3DTOP_DISABLE);
      break;
    case 4:
      this->device->state.SetTextureStageState(0, D3DTSS_TEXCOORDINDEX, 0);
      this->device->state.SetTextureStageState(0, D3DTSS_COLORARG1, D3DTA_TEXTURE);
      this->device->state.SetTextureStageState(0, D3DTSS_COLOROP, D3DTOP_BLENDTEXTUREALPHA);
      this->device->state.SetTextureStageState(0, D3DTSS_COLORARG2, D3DTA_DIFFUSE);
      this->device->state.SetTextureStageState(0, D3DTSS_ALPHAOP, D3DTOP_SELECTARG2);
      this->device->state.SetTextureStageState(0, D3DTSS_ALPHAARG2, D3DTA_DIFFUSE);
      this->device->state.SetTextureStageState(1, D3DTSS_COLOROP, D3DTOP_DISABLE);
      this->device->state.SetTextureStageState(1, D3DTSS_ALPHAOP, D3DTOP_DISABLE);
      break;
    case 5:
      this->device->state.SetTextureStageState(0, D3DTSS_TEXCOORDINDEX, 0);
      this->device->state.SetTextureStageState(0, D3DTSS_COLORARG1, D3DTA_TEXTURE);
      this->device->state.SetTextureStageState(0, D3DTSS_COLOROP, D3DTOP_MODULATE);
      this->device->state.SetTextureStageState(0, D3DTSS_COLORARG2, D3DTA_DIFFUSE);
      this->device->state.SetTextureStageState(0, D3DTSS_ALPHAOP, D3DTOP_SELECTARG2);
      this->device->state.SetTextureStageState(0, D3DTSS_ALPHAARG2, D3DTA_DIFFUSE);
      this->device->state.SetTextureStageState(1, D3DTSS_TEXCOORDINDEX, 1);
      this->device->state.SetTextureStageState(1, D3DTSS_COLORARG1, D3DTA_TEXTURE);
      this->device->state.SetTextureStageState(1, D3DTSS_COLOROP, D3DTOP_MODULATE);
      this->device->state.SetTextureStageState(1, D3DTSS_COLORARG2, D3DTA_CURRENT);
      this->device->state.SetTextureStageState(1, D3DTSS_ALPHAARG1, D3DTA_TEXTURE);
      this->device->state.SetTextureStageState(1, D3DTSS_ALPHAOP, D3DTOP_SELECTARG1);
      break;
    case 6:
      this->device->state.SetTextureStageState(0, D3DTSS_TEXCOORDINDEX, 0);
      this->device->state.SetTextureStageState(0, D3DTSS_COLORARG1, D3DTA_TEXTURE | D3DTA_COMPLEMENT);
      this->device->state.SetTextureStageState(0, D3DTSS_COLOROP, D3DTOP_MODULATE);
      this->device->state.SetTextureStageState(0, D3DTSS_COLORARG2, D3DTA_DIFFUSE);
      this->device->state.SetTextureStageState(0, D3DTSS_ALPHAOP, D3DTOP_SELECTARG2);
      this->device->state.SetTextureStageState(0, D3DTSS_ALPHAARG2, D3DTA_DIFFUSE);
      this->device->state.SetTextureStageState(1, D3DTSS_TEXCOORDINDEX, 1);
      this->device->state.SetTextureStageState(1, D3DTSS_COLORARG1, D3DTA_TEXTURE | D3DTA_COMPLEMENT);
      this->device->state.SetTextureStageState(1, D3DTSS_COLOROP, D3DTOP_MODULATE);
      this->device->state.SetTextureStageState(1, D3DTSS_COLORARG2, D3DTA_CURRENT);
      this->device->state.SetTextureStageState(1, D3DTSS_ALPHAARG1, D3DTA_TEXTURE);
      this->device->state.SetTextureStageState(1, D3DTSS_ALPHAOP, D3DTOP_SELECTARG1);
      break;
    case 7:
      this->device->state.SetTextureStageState(0, D3DTSS_TEXCOORDINDEX, 0);
      this->device->state.SetTextureStageState(0, D3DTSS_COLORARG1, D3DTA_TEXTURE);
      this->device->state.SetTextureStageState(0, D3DTSS_COLOROP, D3DTOP_SELECTARG1);
      this->device->state.SetTextureStageState(0, D3DTSS_ALPHAARG1, D3DTA_TEXTURE);
      this->device->state.SetTextureStageState(0, D3DTSS_ALPHAOP, D3DTOP_SELECTARG1);
      this->device->state.SetTextureStageState(1, D3DTSS_TEXCOORDINDEX, 1);
      this->device->state.SetTextureStageState(1, D3DTSS_COLORARG1, D3DTA_TEXTURE | D3DTA_ALPHAREPLICATE);
      this->device->state.SetTextureStageState(1, D3DTSS_COLOROP, D3DTOP_MODULATE);
      this->device->state.SetTextureStageState(1, D3DTSS_COLORARG2, D3DTA_CURRENT);
      this->device->state.SetTextureStageState(1, D3DTSS_ALPHAARG1, D3DTA_TEXTURE);
      this->device->state.SetTextureStageState(1, D3DTSS_ALPHAOP, D3DTOP_SELECTARG1);
      break;
    case 8:
      this->device->state.SetTextureStageState(0, D3DTSS_TEXCOORDINDEX, 0);
      this->device->state.SetTextureStageState(0, D3DTSS_COLORARG1, D3DTA_TEXTURE);
      this->device->state.SetTextureStageState(0, D3DTSS_COLOROP, D3DTOP_MODULATE);
      this->device->state.SetTextureStageState(0, D3DTSS_COLORARG2, D3DTA_DIFFUSE);
      this->device->state.SetTextureStageState(0, D3DTSS_ALPHAARG1, D3DTA_TEXTURE);
      this->device->state.SetTextureStageState(0, D3DTSS_ALPHAOP, D3DTOP_SELECTARG1);
      this->device->state.SetTextureStageState(1, D3DTSS_TEXCOORDINDEX, 1);
      this->device->state.SetTextureStageState(1, D3DTSS_COLORARG1, D3DTA_TEXTURE);
      this->device->state.SetTextureStageState(1, D3DTSS_COLOROP, D3DTOP_ADD);
      this->device->state.SetTextureStageState(1, D3DTSS_COLORARG2, D3DTA_CURRENT);
      this->device->state.SetTextureStageState(1, D3DTSS_ALPHAARG1, D3DTA_TEXTURE);
      this->device->state.SetTextureStageState(1, D3DTSS_ALPHAOP, D3DTOP_SELECTARG1);
      break;
    case 9:
      this->device->state.SetTextureStageState(0, D3DTSS_TEXCOORDINDEX, 0);
      this->device->state.SetTextureStageState(0, D3DTSS_COLORARG1, D3DTA_TEXTURE);
      this->device->state.SetTextureStageState(0, D3DTSS_COLOROP, D3DTOP_MODULATE);
      this->device->state.SetTextureStageState(0, D3DTSS_COLORARG2, D3DTA_DIFFUSE);
      this->device->state.SetTextureStageState(0, D3DTSS_ALPHAOP, D3DTOP_SELECTARG2);
      this->device->state.SetTextureStageState(0, D3DTSS_ALPHAARG2, D3DTA_DIFFUSE);
      this->device->state.SetTextureStageState(1, D3DTSS_TEXCOORDINDEX, 1);
      this->device->state.SetTextureStageState(1, D3DTSS_COLORARG1, D3DTA_TEXTURE);
      this->device->state.SetTextureStageState(1, D3DTSS_COLOROP, D3DTOP_BLENDTEXTUREALPHA);
      this->device->state.SetTextureStageState(1, D3DTSS_COLORARG2, D3DTA_CURRENT);
      this->device->state.SetTextureStageState(1, D3DTSS_ALPHAARG1, D3DTA_TEXTURE);
      this->device->state.SetTextureStageState(1, D3DTSS_ALPHAOP, D3DTOP_SELECTARG1);
      break;
    case 10:
      this->device->state.SetTextureStageState(0, D3DTSS_TEXCOORDINDEX, 0);
      this->device->state.SetTextureStageState(0, D3DTSS_COLORARG1, D3DTA_TEXTURE);
      this->device->state.SetTextureStageState(0, D3DTSS_COLOROP, D3DTOP_MODULATE);
      this->device->state.SetTextureStageState(0, D3DTSS_COLORARG2, D3DTA_DIFFUSE);
      this->device->state.SetTextureStageState(0, D3DTSS_ALPHAOP, D3DTOP_SELECTARG2);
      this->device->state.SetTextureStageState(0, D3DTSS_ALPHAARG2, D3DTA_DIFFUSE);
      this->device->state.SetTextureStageState(1, D3DTSS_TEXCOORDINDEX, 1);
      this->device->state.SetTextureStageState(1, D3DTSS_COLORARG1, D3DTA_TEXTURE);
      this->device->state.SetTextureStageState(1, D3DTSS_COLOROP, D3DTOP_BLENDDIFFUSEALPHA);
      this->device->state.SetTextureStageState(1, D3DTSS_COLORARG2, D3DTA_CURRENT);
      this->device->state.SetTextureStageState(1, D3DTSS_ALPHAARG1, D3DTA_TEXTURE);
      this->device->state.SetTextureStageState(1, D3DTSS_ALPHAOP, D3DTOP_SELECTARG1);
      break;
    case 11:
      this->device->state.SetTextureStageState(0, D3DTSS_TEXCOORDINDEX, 0);
      this->device->state.SetTextureStageState(0, D3DTSS_COLORARG1, D3DTA_TEXTURE);
      this->device->state.SetTextureStageState(0, D3DTSS_COLOROP, D3DTOP_MODULATE);
      this->device->state.SetTextureStageState(0, D3DTSS_COLORARG2, D3DTA_DIFFUSE);
      this->device->state.SetTextureStageState(0, D3DTSS_ALPHAOP, D3DTOP_SELECTARG2);
      this->device->state.SetTextureStageState(0, D3DTSS_ALPHAARG2, D3DTA_DIFFUSE);
      this->device->state.SetTextureStageState(1, D3DTSS_TEXCOORDINDEX, 1);
      this->device->state.SetTextureStageState(1, D3DTSS_COLORARG1, D3DTA_TEXTURE);
      this->device->state.SetTextureStageState(1, D3DTSS_COLOROP, D3DTOP_ADD);
      this->device->state.SetTextureStageState(1, D3DTSS_COLORARG2, D3DTA_CURRENT);
      this->device->state.SetTextureStageState(1, D3DTSS_ALPHAARG1, D3DTA_TEXTURE);
      this->device->state.SetTextureStageState(1, D3DTSS_ALPHAOP, D3DTOP_SELECTARG1);
      break;
    case 12:
      this->device->state.SetTextureStageState(0, D3DTSS_TEXCOORDINDEX, 0);
      this->device->state.SetTextureStageState(0, D3DTSS_COLORARG1, D3DTA_TEXTURE);
      this->device->state.SetTextureStageState(0, D3DTSS_COLOROP, D3DTOP_MODULATE);
      this->device->state.SetTextureStageState(0, D3DTSS_COLORARG2, D3DTA_DIFFUSE);
      this->device->state.SetTextureStageState(0, D3DTSS_ALPHAOP, D3DTOP_SELECTARG2);
      this->device->state.SetTextureStageState(0, D3DTSS_ALPHAARG2, D3DTA_DIFFUSE);
      this->device->state.SetTextureStageState(1, D3DTSS_TEXCOORDINDEX, 1);
      this->device->state.SetTextureStageState(1, D3DTSS_COLORARG1, D3DTA_TEXTURE | D3DTA_COMPLEMENT);
      this->device->state.SetTextureStageState(1, D3DTSS_COLOROP, D3DTOP_ADD);
      this->device->state.SetTextureStageState(1, D3DTSS_COLORARG2, D3DTA_CURRENT);
      this->device->state.SetTextureStageState(1, D3DTSS_ALPHAARG1, D3DTA_TEXTURE);
      this->device->state.SetTextureStageState(1, D3DTSS_ALPHAOP, D3DTOP_SELECTARG1);
      break;
    case 13:
      this->device->state.SetTextureStageState(0, D3DTSS_TEXCOORDINDEX, 0);
      this->device->state.SetTextureStageState(0, D3DTSS_COLORARG1, D3DTA_TEXTURE);
      this->device->state.SetTextureStageState(0, D3DTSS_COLOROP, D3DTOP_ADD);
      this->device->state.SetTextureStageState(0, D3DTSS_COLORARG2, D3DTA_DIFFUSE);
      this->device->state.SetTextureStageState(0, D3DTSS_ALPHAARG1, D3DTA_TEXTURE);
      this->device->state.SetTextureStageState(0, D3DTSS_ALPHAOP, D3DTOP_SELECTARG1);
      this->device->state.SetTextureStageState(1, D3DTSS_TEXCOORDINDEX, 1);
      this->device->state.SetTextureStageState(1, D3DTSS_COLORARG1, D3DTA_TEXTURE);
      this->device->state.SetTextureStageState(1, D3DTSS_COLOROP, D3DTOP_MODULATE);
      this->device->state.SetTextureStageState(1, D3DTSS_COLORARG2, D3DTA_CURRENT);
      this->device->state.SetTextureStageState(1, D3DTSS_ALPHAARG1, D3DTA_TEXTURE);
      this->device->state.SetTextureStageState(1, D3DTSS_ALPHAOP, D3DTOP_SELECTARG1);
      break;
    case 14:
      this->device->state.SetTextureStageState(0, D3DTSS_TEXCOORDINDEX, 0);
      this->device->state.SetTextureStageState(0, D3DTSS_COLORARG1, D3DTA_TEXTURE);
      this->device->state.SetTextureStageState(0, D3DTSS_COLOROP, D3DTOP_MODULATE);
      this->device->state.SetTextureStageState(0, D3DTSS_COLORARG2, D3DTA_DIFFUSE);
      this->device->state.SetTextureStageState(0, D3DTSS_ALPHAOP, D3DTOP_SELECTARG2);
      this->device->state.SetTextureStageState(0, D3DTSS_ALPHAARG2, D3DTA_DIFFUSE);
      this->device->state.SetTextureStageState(1, D3DTSS_TEXCOORDINDEX, 1);
      this->device->state.SetTextureStageState(1, D3DTSS_COLORARG1, D3DTA_TEXTURE);
      this->device->state.SetTextureStageState(1, D3DTSS_COLOROP, D3DTOP_MODULATE2X);
      this->device->state.SetTextureStageState(1, D3DTSS_COLORARG2, D3DTA_CURRENT);
      this->device->state.SetTextureStageState(1, D3DTSS_ALPHAARG1, D3DTA_TEXTURE);
      this->device->state.SetTextureStageState(1, D3DTSS_ALPHAOP, D3DTOP_SELECTARG1);
      break;
    case 15:
      this->device->state.SetTextureStageState(0, D3DTSS_TEXCOORDINDEX, 0);
      this->device->state.SetTextureStageState(0, D3DTSS_COLORARG1, D3DTA_TEXTURE);
      this->device->state.SetTextureStageState(0, D3DTSS_COLOROP, D3DTOP_MODULATE);
      this->device->state.SetTextureStageState(0, D3DTSS_COLORARG2, D3DTA_DIFFUSE);
      this->device->state.SetTextureStageState(0, D3DTSS_ALPHAOP, D3DTOP_SELECTARG2);
      this->device->state.SetTextureStageState(0, D3DTSS_ALPHAARG2, D3DTA_DIFFUSE);
      this->device->state.SetTextureStageState(1, D3DTSS_TEXCOORDINDEX, 1);
      this->device->state.SetTextureStageState(1, D3DTSS_COLORARG1, D3DTA_TEXTURE);
      this->device->state.SetTextureStageState(1, D3DTSS_COLOROP, D3DTOP_ADDSIGNED);
      this->device->state.SetTextureStageState(1, D3DTSS_COLORARG2, D3DTA_CURRENT);
      this->device->state.SetTextureStageState(1, D3DTSS_ALPHAARG1, D3DTA_TEXTURE);
      this->device->state.SetTextureStageState(1, D3DTSS_ALPHAOP, D3DTOP_SELECTARG1);
      break;
  }
}

// Texture, then lightmap, runs of the same pair drawn as one list each.
template <class Command>
static void DrawLightmappedRuns(PluginRenderer& renderer, const std::vector<Command*>& queue) {
  RenderDevice& device = *renderer.device;
  QueueBatch::DrawRuns<LightmappedVertex>(
    queue.size(), [&](std::size_t k) { return queue[k]; },
    [&](std::size_t first, std::size_t k) {
      return queue[first]->texture == queue[k]->texture && queue[first]->lightmap == queue[k]->lightmap;
    },
    [&](std::size_t k) {
      Command* command = queue[k];
      if (command->vertexCount <= 0) return;
      device.state.SetTexture(0, renderer.Texture(command->texture));
      device.state.SetTexture(1, renderer.Texture(command->lightmap));
      renderer.DrawAuxiliaryPrimitive(static_cast<LightmappedCommand*>(command));
    },
    [&](std::size_t first, const QueueBatch::Batch<LightmappedVertex>& batch, unsigned commands) {
      device.state.SetTexture(0, renderer.Texture(queue[first]->texture));
      device.state.SetTexture(1, renderer.Texture(queue[first]->lightmap));
      DrawBatch(device, batch, commands, true);
    });
}

// Commands whose state is the queue's but for the texture: runs of one texture drawn as one list each.
static void DrawTextureRuns(PluginRenderer& renderer, const std::vector<RenderCommand*>& queue) {
  RenderDevice& device = *renderer.device;
  auto* ext = device.extensions;
  const bool drawCallbacks = ext && ext->HasDrawCallbacks();
  QueueBatch::DrawRuns<RenderVertex>(
    queue.size(), [&](std::size_t k) { return queue[k]; },
    [&](std::size_t first, std::size_t k) {
      return queue[first]->texture == queue[k]->texture && !(drawCallbacks && ext->DrawWanted(queue[k]));
    },
    [&](std::size_t k) {
      device.state.SetTexture(0, renderer.Texture(queue[k]->texture));
      renderer.DrawPrimitive(queue[k]);
    },
    [&](std::size_t first, const QueueBatch::Batch<RenderVertex>& batch, unsigned commands) {
      device.state.SetTexture(0, renderer.Texture(queue[first]->texture));
      DrawBatch(device, batch, commands, false);
    });
}

void PluginRenderer::DrawAuxiliaryQueue() {
  auto& queue = this->m_queues->auxiliary;

  if (queue.empty()) {
    return;
  }

  ScopedDeviceStateDX12 restore(this->device->state);
  SortByTexture(queue);
  this->device->state.SetTextureStageState(0, D3DTSS_COLOROP, D3DTOP_SELECTARG1);
  this->device->state.SetTextureStageState(0, D3DTSS_COLORARG1, D3DTA_TEXTURE);
  this->device->state.SetTextureStageState(0, D3DTSS_ALPHAOP, D3DTOP_SELECTARG1);
  this->device->state.SetTextureStageState(0, D3DTSS_ALPHAARG1, D3DTA_TEXTURE);
  this->device->state.SetTextureStageState(1, D3DTSS_COLOROP, D3DTOP_MODULATE);
  this->device->state.SetTextureStageState(1, D3DTSS_COLORARG1, D3DTA_TEXTURE);
  this->device->state.SetTextureStageState(1, D3DTSS_COLORARG2, D3DTA_CURRENT);
  this->device->state.SetTextureStageState(1, D3DTSS_ALPHAOP, D3DTOP_MODULATE);
  this->device->state.SetTextureStageState(1, D3DTSS_ALPHAARG1, D3DTA_TEXTURE);
  this->device->state.SetTextureStageState(1, D3DTSS_ALPHAARG2, D3DTA_CURRENT);
  this->device->state.SetSamplerState(0, D3DSAMP_ADDRESSU, D3DTADDRESS_WRAP);
  this->device->state.SetSamplerState(0, D3DSAMP_ADDRESSV, D3DTADDRESS_WRAP);
  this->device->state.SetSamplerState(1, D3DSAMP_ADDRESSU, D3DTADDRESS_CLAMP);
  this->device->state.SetSamplerState(1, D3DSAMP_ADDRESSV, D3DTADDRESS_CLAMP);

  DrawLightmappedRuns(*this, queue);
}

void PluginRenderer::DrawQueues(PluginFrameQueues& queues) {
  this->m_queues = &queues;
  QueueTimer timing;
  // One lock for the whole pass: each of its thousands of draws then only nests in it instead of taking it.
  const RenderDevice::Lock pass = this->device->HoldLock();
  NativeDevice::QueueContext previous;
  if (auto* native = this->device->native) native->BindQueueContext(previous);
  auto* ext = device->extensions;
  if (ext && ext->Timing()) {
    const std::size_t sizes[] = {this->m_queues->opaque.size(), this->m_queues->depthSortedAlpha.size(), this->m_queues->alphaTested.size(),
                                 this->m_queues->noDepthAlpha.size(), this->m_queues->alpha.size(), this->m_queues->secondaryAlpha.size(),
                                 this->m_queues->depthSortedAdditive.size(), this->m_queues->additive.size(), this->m_queues->noDepthAdditive.size(),
                                 this->m_queues->customBlend.size(), this->m_queues->topmostAlpha.size(), this->m_queues->highAlphaRef.size(),
                                 this->m_queues->noDepthCustomBlend.size()};
    ext->CountQueues(sizes, sizeof(sizes) / sizeof(sizes[0]));
  }
  this->ApplyFog();
  this->device->state.SetRenderState(D3DRS_ALPHATESTENABLE, 1);
  this->device->state.SetRenderState(D3DRS_ALPHAREF, 207);
  this->device->state.SetRenderState(D3DRS_ALPHABLENDENABLE, 0);
  this->device->state.SetRenderState(D3DRS_ZENABLE, D3DZB_TRUE);
  this->device->state.SetRenderState(D3DRS_ZWRITEENABLE, 1);

  timing.Restart();
  {
    const StageScope stage(RendererStageOpaque);
    this->DrawOpaqueQueues();
  }
  timing.Sample(g_stages.opaque);
  this->device->Mark("opaque");
  {
    const StageScope stage(RendererStageGround);
    this->DrawGroundQueues();
    timing.Sample(g_stages.ground);
  }
  this->device->Mark("ground");

  this->device->state.SetRenderState(D3DRS_ALPHAREF, 1);
  this->device->state.SetRenderState(D3DRS_ALPHABLENDENABLE, 1);
  {
    const StageScope stage(RendererStageAuxiliary);
    this->DrawAuxiliaryQueue();
  }
  this->device->Mark("auxiliary");
  // The opaque world is drawn, nothing translucent yet (CRendererDX9::DrawQueues has the same order).
  if (ext) ext->RunStageCallbacks(0);
  this->device->Mark("opaque callbacks (shadows)");

  const bool drawCallbacks = ext && ext->HasDrawCallbacks();
  const auto wanted = [&](const RenderCommand& command) { return drawCallbacks && ext->DrawWanted(&command); };
  // Custom-blend queues carry their own texture, texture mode and blend per command. A skill's casting circle and
  // similar effects queue thousands of triangles, strips and fans here one after another with the same state: a run
  // of those is one indexed list, in the same order (the GPU blends the triangles of a draw in order, so the picture
  // is the one separate draws give). A command a draw callback wants still goes alone, through DrawPrimitive.
  //
  // A command that cannot change a pixel is not drawn: source factor SRCALPHA, destination ONE or INVSRCALPHA, texture
  // mode 0 (alpha = texture alpha x vertex alpha, SetTextureMode) and alpha 0 at every vertex give src x 0 + dst x 1,
  // with depth writes off and no stencil (this renderer never enables it), and a zero alpha is also what alpha testing
  // rejects. A faded-out effect keeps submitting such quads until it ends: a teleport's rings, 1000 of them for 100
  // monsters taken away at once. A command a draw callback wants is still handed to it. /optimize off draws them all.
  const auto drawCommands = [&](std::vector<RenderCommand*>& queue) {
    const auto apply = [&](const RenderCommand& command) {
      this->device->state.SetTexture(0, this->Texture(command.texture));
      this->SetTextureMode(command.textureMode);
      this->device->state.SetRenderState(D3DRS_SRCBLEND, command.sourceBlend);
      this->device->state.SetRenderState(D3DRS_DESTBLEND, command.destinationBlend);
    };
    const bool skipInvisible = this->device->state.render[D3DRS_ZWRITEENABLE] == 0 && OptimizeSwitch_Enabled();
    const auto invisible = [&](const RenderCommand& command) {
      if (!skipInvisible || command.sourceBlend != D3DBLEND_SRCALPHA || command.textureMode != 0 ||
          (command.destinationBlend != D3DBLEND_ONE && command.destinationBlend != D3DBLEND_INVSRCALPHA) ||
          command.vertexCount <= 0 || !command.vertices || wanted(command))
        return false;
      for (int i = 0; i < command.vertexCount; ++i)
        if (command.vertices[i].diffuse >> 24) return false;
      return true;
    };
    QueueBatch::DrawRuns<RenderVertex>(
      queue.size(), [&](std::size_t k) { return invisible(*queue[k]) ? nullptr : queue[k]; },
      [&](std::size_t first, std::size_t k) {
        const RenderCommand& a = *queue[first];
        const RenderCommand& b = *queue[k];
        return a.texture == b.texture && a.textureMode == b.textureMode && a.sourceBlend == b.sourceBlend &&
               a.destinationBlend == b.destinationBlend && !wanted(b);
      },
      [&](std::size_t k) {
        apply(*queue[k]);
        this->DrawPrimitive(queue[k]);
      },
      [&](std::size_t first, const QueueBatch::Batch<RenderVertex>& batch, unsigned commands) {
        apply(*queue[first]);
        DrawBatch(*this->device, batch, commands, false);
      });
  };

  {
    const StageScope stage(RendererStageSorted);
    {
      ScopedDeviceStateDX12 restore(this->device->state);
      this->device->state.SetRenderState(D3DRS_FOGENABLE, 0);
      this->device->state.SetRenderState(D3DRS_ZWRITEENABLE, 0);

      drawCommands(this->m_queues->topmostCustomBlend);
    }

    {
      ScopedDeviceStateDX12 restore(this->device->state);
      this->device->state.SetRenderState(D3DRS_ZENABLE, D3DZB_FALSE);
      this->DrawDepthQueue(true, this->m_queues->topmostAlpha);
    }

    {
      ScopedDeviceStateDX12 restore(this->device->state);
      SortByDepth(*this->m_queues, this->m_queues->depthSortedAlpha, *this->device);
      if (!PrepareSortedSprites(m_queues->depthSortedAlpha)) m_sortedSprites.clear();
      this->device->state.SetRenderState(D3DRS_ALPHATESTENABLE, 1);
      this->device->state.SetRenderState(D3DRS_ZWRITEENABLE, 1);
      this->device->state.SetRenderState(D3DRS_ALPHAREF, 159);
      this->device->state.SetRenderState(D3DRS_ALPHAFUNC, D3DCMP_GREATEREQUAL);
      if (!m_sortedSprites.empty() && device->DrawAlphaSprites(m_sortedSprites.data(), UINT(m_sortedSprites.size()))) {
        g_stages.spriteBatches += 2;
        g_stages.sprites += 2 * m_sortedSprites.size();
      } else {
        DrawSortedSprites(m_queues->depthSortedAlpha);
        device->state.SetRenderState(D3DRS_ZWRITEENABLE, 0);
        device->state.SetRenderState(D3DRS_ALPHAFUNC, D3DCMP_LESS);
        DrawSortedSprites(m_queues->depthSortedAlpha);
      }
    }

    {
      ScopedDeviceStateDX12 restore(this->device->state);
      this->device->state.SetRenderState(D3DRS_SRCBLEND, D3DBLEND_ONE);
      this->device->state.SetRenderState(D3DRS_DESTBLEND, D3DBLEND_ONE);
      this->DrawDepthQueue(true, this->m_queues->depthSortedAdditive);
    }
  }

  this->device->Mark("sorted alpha");
  this->device->state.SetRenderState(D3DRS_ZWRITEENABLE, 0);
  const StageScope stage(RendererStageAlpha);
  timing.Restart();
  this->DrawAlphaQueues();
  timing.Sample(g_stages.alpha);
  this->device->Mark("alpha (sprites)");
  if (ext) ext->RunStageCallbacks(1);
  this->device->Mark("alpha callbacks");

  {
    ScopedDeviceStateDX12 restore(this->device->state);
    this->device->state.SetRenderState(D3DRS_ALPHAREF, 207);
    this->DrawDepthQueue(true, this->m_queues->highAlphaRef);
  }

  this->device->state.SetRenderState(D3DRS_FOGENABLE, 0);

  {
    ScopedDeviceStateDX12 restore(this->device->state);
    this->device->state.SetRenderState(D3DRS_SRCBLEND, D3DBLEND_ONE);
    this->device->state.SetRenderState(D3DRS_DESTBLEND, D3DBLEND_ONE);
    this->DrawDepthQueue(true, this->m_queues->additive);
  }

  {
    ScopedDeviceStateDX12 restore(this->device->state);
    this->device->state.SetRenderState(D3DRS_SRCBLEND, D3DBLEND_ONE);
    this->device->state.SetRenderState(D3DRS_DESTBLEND, D3DBLEND_ONE);
    this->device->state.SetSamplerState(0, D3DSAMP_ADDRESSU, D3DTADDRESS_WRAP);
    this->device->state.SetSamplerState(0, D3DSAMP_ADDRESSV, D3DTADDRESS_WRAP);

    drawCommands(this->m_queues->customBlend);
  }

  this->device->Mark("additive");
  // The world is finished; what follows has no depth test (the interface, the cursor, screen-space effects).
  if (ext) ext->RunWorldCallbacks();
  this->device->Mark("world callbacks (post)");

  this->device->state.SetRenderState(D3DRS_ZENABLE, D3DZB_FALSE);

  {
    ScopedDeviceStateDX12 restore(this->device->state);
    this->device->state.SetRenderState(D3DRS_SRCBLEND, D3DBLEND_ONE);
    this->device->state.SetRenderState(D3DRS_DESTBLEND, D3DBLEND_ONE);
    this->DrawDepthQueue(true, this->m_queues->noDepthAdditive);
  }

  {
    ScopedDeviceStateDX12 restore(this->device->state);
    this->device->state.SetRenderState(D3DRS_SRCBLEND, D3DBLEND_SRCALPHA);
    this->device->state.SetRenderState(D3DRS_DESTBLEND, D3DBLEND_INVSRCALPHA);
    this->DrawDepthQueue(false, this->m_queues->noDepthAlpha);
  }

  {
    ScopedDeviceStateDX12 restore(this->device->state);
    // Entries at depth >= 0.99 draw with plain alpha blending instead of their own (CRendererDX9::DrawQueues).
    const auto& entries = this->m_queues->noDepthCustomBlend;
    const auto source = [&](std::size_t k) {
      return entries[k].depth >= 0.99f ? DWORD(D3DBLEND_SRCALPHA) : DWORD(entries[k].primitive->sourceBlend);
    };
    const auto destination = [&](std::size_t k) {
      return entries[k].depth >= 0.99f ? DWORD(D3DBLEND_INVSRCALPHA) : DWORD(entries[k].primitive->destinationBlend);
    };
    const auto apply = [&](std::size_t k) {
      const RenderCommand& command = *entries[k].primitive;
      this->device->state.SetTexture(0, this->Texture(command.texture));
      this->SetTextureMode(command.textureMode);
      this->device->state.SetRenderState(D3DRS_SRCBLEND, source(k));
      this->device->state.SetRenderState(D3DRS_DESTBLEND, destination(k));
    };
    QueueBatch::DrawRuns<RenderVertex>(
      entries.size(), [&](std::size_t k) { return entries[k].primitive; },
      [&](std::size_t first, std::size_t k) {
        const RenderCommand& a = *entries[first].primitive;
        const RenderCommand& b = *entries[k].primitive;
        return a.texture == b.texture && a.textureMode == b.textureMode && source(first) == source(k) &&
               destination(first) == destination(k) && !wanted(b);
      },
      [&](std::size_t k) {
        apply(k);
        this->DrawPrimitive(entries[k].primitive);
      },
      [&](std::size_t first, const QueueBatch::Batch<RenderVertex>& batch, unsigned commands) {
        apply(first);
        DrawBatch(*this->device, batch, commands, false);
      });
  }
}

// The depth-writing and blended passes consume exactly the same ordered sprites.
// Resolve textures once and point at each sprite's vertices where the frame keeps them; the backend copies them
// straight into GPU memory. Mixed queues and callback filters still take the general path, and no texture is
// looked up across frame boundaries.
bool PluginRenderer::PrepareSortedSprites(const std::vector<DepthPrimitive>& entries) {
  auto* ext = device->extensions;
  if (!m_queues->batchSprites || entries.size() < 32 || (ext && ext->HasDrawCallbacks())) return false;
  for (const auto& entry : entries) {
    const auto& cmd = *entry.primitive;
    if (cmd.vertexCount != 4 || cmd.indices || cmd.primitiveType != D3DPT_TRIANGLESTRIP) return false;
  }
  ReserveCounted(m_sortedSprites, entries.size());
  m_sortedSprites.resize(entries.size());
  const CTexture* previous = nullptr;
  GpuResource* resource = nullptr;
  for (std::size_t i = 0; i < entries.size(); ++i) {
    const auto& cmd = *entries[i].primitive;
    if (cmd.texture != previous) {
      previous = cmd.texture;
      resource = Texture(previous);
    }
    if (!resource) return false;
    static_assert(sizeof(SpriteQuad::Vertex) == sizeof(RenderVertex));
    m_sortedSprites[i] = {reinterpret_cast<const SpriteQuad::Vertex*>(cmd.vertices), resource};
  }
  return true;
}

// The fallback when the backend's paired draw is not available: full quads, gathered per batch.
void PluginRenderer::DrawSortedSprites(std::vector<DepthPrimitive>& entries) {
  if (m_sortedSprites.empty()) return DrawDepthQueue(false, entries);
  for (std::size_t first = 0; first < entries.size();) {
    const auto n = static_cast<UINT>(std::min(entries.size() - first, std::size(m_sprites)));
    for (UINT k = 0; k < n; ++k) {
      const SpriteSource& source = m_sortedSprites[first + k];
      std::memcpy(m_sprites[k].vertices, source.vertices, sizeof(m_sprites[k].vertices));
      m_sprites[k].texture = source.texture;
    }
    if (device->DrawSprites(m_sprites, n)) {
      ++g_stages.spriteBatches;
      g_stages.sprites += n;
      device->state.SetTexture(0, m_sprites[n - 1].texture);
    } else {
      for (std::size_t i = first; i < first + n; ++i) {
        device->state.SetTexture(0, m_sortedSprites[i].texture);
        DrawPrimitive(entries[i].primitive);
      }
    }
    first += n;
  }
}

void PluginRenderer::DrawDepthQueue(bool sort, std::vector<DepthPrimitive>& queue) {
  if (sort) SortByDepth(*this->m_queues, queue, *this->device);
  DrawSpriteRuns(queue, false, true);
}

void PluginRenderer::DrawOpaqueQueues() {
  ScopedDeviceStateDX12 restore(this->device->state);
  this->device->state.SetSamplerState(0, D3DSAMP_ADDRESSU, D3DTADDRESS_CLAMP);
  this->device->state.SetSamplerState(0, D3DSAMP_ADDRESSV, D3DTADDRESS_CLAMP);
  SortByTexture(this->m_queues->opaque);
  DrawTextureRuns(*this, this->m_queues->opaque);

  this->device->state.SetSamplerState(0, D3DSAMP_ADDRESSU, D3DTADDRESS_WRAP);
  this->device->state.SetSamplerState(0, D3DSAMP_ADDRESSV, D3DTADDRESS_WRAP);
  SortByTexture(this->m_queues->secondaryOpaque);
  DrawTextureRuns(*this, this->m_queues->secondaryOpaque);
}

void PluginRenderer::DrawBaseQueue() {
  ScopedDeviceStateDX12 restore(this->device->state);
  SortByTexture(this->m_queues->preOpaque);
  DrawTextureRuns(*this, this->m_queues->preOpaque);
}

void PluginRenderer::DrawGroundQueues() {
  ScopedDeviceStateDX12 restore(this->device->state);
  this->device->state.SetRenderState(D3DRS_AMBIENT, 0xFFFFFFFFu);
  this->device->state.SetRenderState(D3DRS_CULLMODE, D3DCULL_CW);

  if (this->m_queues->lightmapOn) {
    if (this->m_queues->multitexture == 1) {
      ScopedDeviceStateDX12 restoreDual(this->device->state);
      this->device->state.SetTextureStageState(1, D3DTSS_COLOROP, D3DTOP_MODULATEALPHA_ADDCOLOR);
      auto& queue = this->m_queues->lightmapped;
      SortByTexture(queue);
      DrawLightmappedRuns(*this, queue);

      this->device->state.SetTextureStageState(1, D3DTSS_COLOROP, D3DTOP_DISABLE);
    } else {
      this->DrawBaseQueue();
      ScopedDeviceStateDX12 restoreLightmap(this->device->state);
      this->device->state.SetTextureStageState(0, D3DTSS_COLOROP, D3DTOP_SELECTARG1);
      this->device->state.SetTextureStageState(0, D3DTSS_ALPHAOP, D3DTOP_SELECTARG1);
      this->device->state.SetRenderState(D3DRS_ALPHABLENDENABLE, 1);
      this->device->state.SetRenderState(D3DRS_ALPHAREF, 1);
      this->device->state.SetRenderState(D3DRS_SRCBLEND, D3DBLEND_ONE);
      this->device->state.SetRenderState(D3DRS_DESTBLEND, D3DBLEND_SRCALPHA);
      SortByTexture(this->m_queues->postOpaque);
      DrawTextureRuns(*this, this->m_queues->postOpaque);
    }
  } else {
    this->DrawBaseQueue();
  }

  this->device->state.SetRenderState(D3DRS_AMBIENT, 0);
  this->device->state.SetRenderState(D3DRS_CULLMODE, D3DCULL_NONE);
}

// Depth-ordered entries whose state is the queue's but for the texture and (unless `fixed`) a depth policy: adjacent
// entries with the same texture and policy are one draw, never reordered. Quads go to the device's sprite path when
// it batches sprites; everything else (and quads it declines) through QueueBatch.
void PluginRenderer::DrawSpriteRuns(const std::vector<DepthPrimitive>& entries, bool alphaRef, bool fixed) {
  auto* ext = device->extensions;
  const bool drawCallbacks = ext && ext->HasDrawCallbacks();
  const auto policy = [&](const RenderCommand& cmd) -> DWORD {
    if (fixed) return 0;
    return alphaRef ? (WritesDepth(cmd) ? 1 : 240) : WritesDepth(cmd);
  };
  const std::size_t size = entries.size();
  for (std::size_t first = 0; first < size;) {
    const DWORD value = policy(*entries[first].primitive);
    if (!fixed) device->state.SetRenderState(alphaRef ? D3DRS_ALPHAREF : D3DRS_ZWRITEENABLE, value);
    if (m_queues->batchSprites) {
      UINT n = 0;
      while (first + n < size && n < std::size(m_sprites)) {
        const auto& cmd = *entries[first + n].primitive;
        if (cmd.vertexCount != 4 || cmd.indices || cmd.primitiveType != D3DPT_TRIANGLESTRIP || policy(cmd) != value) break;
        // Filters inspect the published frame on the drawing thread. Leave the selected command
        // at the head of the next run so DrawPrimitive invokes the original callback chain.
        if (drawCallbacks && ext->DrawWanted(&cmd)) break;
        auto& quad = m_sprites[n];
        quad.texture = Texture(cmd.texture);
        if (!quad.texture) break;
        static_assert(sizeof(quad.vertices) == 4 * sizeof(RenderVertex));
        std::memcpy(quad.vertices, cmd.vertices, sizeof(quad.vertices));
        ++n;
      }
      if (n >= 2 && device->DrawSprites(m_sprites, n)) {
        ++g_stages.spriteBatches;
        g_stages.sprites += n;
        device->state.SetTexture(0, m_sprites[n - 1].texture);
        first += n;
        continue;
      }
    }
    first = QueueBatch::DrawRun<RenderVertex>(
      first, size, [&](std::size_t k) { return entries[k].primitive; },
      [&](std::size_t head, std::size_t k) {
        const RenderCommand& b = *entries[k].primitive;
        return entries[head].primitive->texture == b.texture && policy(b) == value && !(drawCallbacks && ext->DrawWanted(&b));
      },
      [&](std::size_t k) {
        RenderCommand* cmd = entries[k].primitive;
        device->state.SetTexture(0, Texture(cmd->texture));
        DrawPrimitive(cmd);
      },
      [&](std::size_t head, const QueueBatch::Batch<RenderVertex>& batch, unsigned commands) {
        device->state.SetTexture(0, Texture(entries[head].primitive->texture));
        DrawBatch(*device, batch, commands, false);
      });
  }
}

void PluginRenderer::DrawAlphaQueues() {
  ScopedDeviceStateDX12 restore(this->device->state);
  SortByDepth(*this->m_queues, this->m_queues->alphaTested, *this->device);
  SortByDepth(*this->m_queues, this->m_queues->secondaryAlpha, *this->device);
  this->device->state.SetRenderState(D3DRS_ALPHABLENDENABLE, 1);
  this->device->state.SetRenderState(D3DRS_SRCBLEND, D3DBLEND_SRCALPHA);
  this->device->state.SetRenderState(D3DRS_DESTBLEND, D3DBLEND_INVSRCALPHA);
  this->device->state.SetRenderState(D3DRS_ALPHATESTENABLE, 1);
  this->device->state.SetRenderState(D3DRS_ALPHAREF, 1);
  this->device->state.SetRenderState(D3DRS_ALPHAFUNC, D3DCMP_GREATEREQUAL);

  if (this->m_queues->twoPass == 1) {
    this->device->state.SetRenderState(D3DRS_ZWRITEENABLE, 1);
    this->device->state.SetRenderState(D3DRS_ALPHAFUNC, D3DCMP_GREATEREQUAL);
    this->device->state.SetSamplerState(0, D3DSAMP_ADDRESSU, D3DTADDRESS_CLAMP);
    this->device->state.SetSamplerState(0, D3DSAMP_ADDRESSV, D3DTADDRESS_CLAMP);
    DrawSpriteRuns(m_queues->alphaTested, true);
    this->device->state.SetSamplerState(0, D3DSAMP_ADDRESSU, D3DTADDRESS_WRAP);
    this->device->state.SetSamplerState(0, D3DSAMP_ADDRESSV, D3DTADDRESS_WRAP);
    DrawSpriteRuns(m_queues->secondaryAlpha, true);

    this->device->state.SetRenderState(D3DRS_ZWRITEENABLE, 0);
    this->device->state.SetRenderState(D3DRS_ALPHAFUNC, D3DCMP_LESS);
    this->device->state.SetSamplerState(0, D3DSAMP_ADDRESSU, D3DTADDRESS_CLAMP);
    this->device->state.SetSamplerState(0, D3DSAMP_ADDRESSV, D3DTADDRESS_CLAMP);
    DrawSpriteRuns(m_queues->alphaTested, true);
    this->device->state.SetSamplerState(0, D3DSAMP_ADDRESSU, D3DTADDRESS_WRAP);
    this->device->state.SetSamplerState(0, D3DSAMP_ADDRESSV, D3DTADDRESS_WRAP);
    DrawSpriteRuns(m_queues->secondaryAlpha, true);

    this->device->state.SetRenderState(D3DRS_ALPHAREF, 1);
    this->device->state.SetRenderState(D3DRS_ALPHAFUNC, D3DCMP_GREATEREQUAL);
    this->DrawDepthQueue(true, this->m_queues->alpha);
  } else {
    this->device->state.SetSamplerState(0, D3DSAMP_ADDRESSU, D3DTADDRESS_CLAMP);
    this->device->state.SetSamplerState(0, D3DSAMP_ADDRESSV, D3DTADDRESS_CLAMP);
    DrawSpriteRuns(m_queues->alphaTested, false);
    this->device->state.SetSamplerState(0, D3DSAMP_ADDRESSU, D3DTADDRESS_WRAP);
    this->device->state.SetSamplerState(0, D3DSAMP_ADDRESSV, D3DTADDRESS_WRAP);
    DrawSpriteRuns(m_queues->secondaryAlpha, false);
  }
}
