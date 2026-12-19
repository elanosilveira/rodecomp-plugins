#include "Renderer.h"

#include "Client/Mode/CGameMode.h"
#include "Client/Mode/ModeMgr.h"
#include "Contents/World/World.h"
#include "Render/Primitives/LightmappedPrimitive.h"
#include "Render/Primitives/RenderPrimitive.h"
#include "Render/Primitives/TextureQuad.h"
#include "Render/Primitives/UIRPData.h"
#include "Render/Textures/TextureCache.h"
#include "Resource/Bitmap/BitmapResource.h"
#include "Resource/Bitmap/IJL15Runtime.h"
#include "Resource/Bitmap/TextureNames.h"
#include "UI/Window/UIWindowMgr.h"
#include "Contents/Configuration/ServiceOptions.h"
#include "UI/GameSettings/TalkType.h"

#include "RendererCoreApi.h"

#include "OptimizeSwitchApi.h"
#include "FrameStats.h"

#include <algorithm>
#include <bit>
#include <cstring>
#include <cstdio>
#include <functional>
#include <memory>
#include <new>
#include <timeapi.h>

namespace {
  DWORD FtoDW(float value) {
    return std::bit_cast<DWORD>(value);
  }

  class ScreenshotOverlay : public UIRPData {
  public:
    const std::list<RenderCommand*>& Primitives() const {
      return this->m_primitives;
    }
  };

  UINT PrimitiveCount(D3DPRIMITIVETYPE type, UINT count) {
    switch (type) {
      case D3DPT_POINTLIST: return count;
      case D3DPT_LINELIST: return count / 2;
      case D3DPT_LINESTRIP: return count ? count - 1 : 0;
      case D3DPT_TRIANGLESTRIP:
      case D3DPT_TRIANGLEFAN: return count > 2 ? count - 2 : 0;
      default: return count / 3;
    }
  }

  // 24-bit bottom-up BMP of rows x rectangle, as D3DXSaveSurfaceToFile(D3DXIFF_BMP).
  bool WriteBitmap(const char* filename, const std::uint32_t* pixels, UINT pitch, const RECT& area) {
    const LONG width = area.right - area.left;
    const LONG height = area.bottom - area.top;
    const DWORD rowSize = (static_cast<DWORD>(width) * 3 + 3) & ~3u;
    std::FILE* file = nullptr;
    if (fopen_s(&file, filename, "wb") != 0 || !file) {
      return false;
    }

    BITMAPFILEHEADER header{};
    header.bfType = 0x4D42;
    header.bfOffBits = sizeof(BITMAPFILEHEADER) + sizeof(BITMAPINFOHEADER);
    header.bfSize = header.bfOffBits + rowSize * height;
    BITMAPINFOHEADER information{};
    information.biSize = sizeof(information);
    information.biWidth = width;
    information.biHeight = height;
    information.biPlanes = 1;
    information.biBitCount = 24;
    information.biCompression = BI_RGB;
    information.biSizeImage = rowSize * height;
    bool written = std::fwrite(&header, sizeof(header), 1, file) == 1 && std::fwrite(&information, sizeof(information), 1, file) == 1;

    std::vector<std::uint8_t> row(rowSize, 0);
    for (LONG y = height - 1; written && y >= 0; --y) {
      const std::uint32_t* source = pixels + static_cast<std::size_t>(area.top + y) * pitch + area.left;
      for (LONG x = 0; x < width; ++x) {
        row[x * 3 + 0] = static_cast<std::uint8_t>(source[x]);
        row[x * 3 + 1] = static_cast<std::uint8_t>(source[x] >> 8);
        row[x * 3 + 2] = static_cast<std::uint8_t>(source[x] >> 16);
      }
      written = std::fwrite(row.data(), rowSize, 1, file) == 1;
    }

    return std::fclose(file) == 0 && written;
  }

  // JPEG through the exe's ijl15.dll, as the DX7 renderer saves screenshots.
  bool WriteJpeg(const char* filename, const std::uint32_t* pixels, UINT pitch, const RECT& area) {
    using Init = int(__stdcall*)(IJL15Properties*);
    using Write = int(__stdcall*)(IJL15Properties*, int);
    using Free = int(__stdcall*)(IJL15Properties*);
    HMODULE library = GetModuleHandleA("ijl15.dll");
    if (!library) {
      return false;
    }
    const auto init = reinterpret_cast<Init>(GetProcAddress(library, "ijlInit"));
    const auto write = reinterpret_cast<Write>(GetProcAddress(library, "ijlWrite"));
    const auto free = reinterpret_cast<Free>(GetProcAddress(library, "ijlFree"));
    if (!init || !write || !free) {
      return false;
    }

    const LONG width = area.right - area.left;
    const LONG height = area.bottom - area.top;
    const LONG rowSize = (width * 3 + 3) & ~3;
    std::vector<std::uint8_t> dib(static_cast<std::size_t>(rowSize) * height, 0);
    for (LONG y = 0; y < height; ++y) {
      const std::uint32_t* source = pixels + static_cast<std::size_t>(area.top + y) * pitch + area.left;
      std::uint8_t* output = dib.data() + static_cast<std::size_t>(y) * rowSize;
      for (LONG x = 0; x < width; ++x) {
        output[x * 3 + 0] = static_cast<std::uint8_t>(source[x]);
        output[x * 3 + 1] = static_cast<std::uint8_t>(source[x] >> 8);
        output[x * 3 + 2] = static_cast<std::uint8_t>(source[x] >> 16);
      }
    }

    auto properties = std::make_unique<IJL15Properties>();
    SecureZeroMemory(properties.get(), sizeof(IJL15Properties));
    if (init(properties.get()) != 0) {
      return false;
    }
    properties->dibBytes = dib.data();
    properties->dibWidth = width;
    properties->dibHeight = height;
    properties->dibPadding = rowSize - width * 3;
    properties->dibChannels = 3;
    properties->dibColor = 2;
    properties->jpegFile = filename;
    properties->jpegWidth = width;
    properties->jpegHeight = height;
    const bool written = write(properties.get(), 8) == 0;
    free(properties.get());
    return written;
  }
}

namespace {
  volatile LONG gpuFps = -1;
}

void RendererCore_PublishGpuFps(float fps) {
  InterlockedExchange(&gpuFps, static_cast<LONG>(fps + 0.5f));
}

int RendererCore_GpuFps() {
  return InterlockedCompareExchange(&gpuFps, 0, 0);
}

PluginRenderer* g_worldRenderer = nullptr;
bool g_fastGeometry = false;

PluginRenderer::PluginRenderer(RenderDevice& owner) : device(&owner) {
  g_worldRenderer = this;
}

// The render thread may still draw a copied frame.
PluginRenderer::~PluginRenderer() {
  if (device->Deferring()) device->extensions->SyncCall([] {});
  if (g_worldRenderer == this) {
    InterlockedExchange(&gpuFps, -1);
    RendererCore_DropWorldSnapshot();
    g_worldRenderer = nullptr;
  }
}

void PluginRenderer::SetCamera(const float*, const float*, const float*) {
}

// DX9 sets fixed-function light 0, which pre-transformed (XYZRHW) vertices never use.
void PluginRenderer::SetLighting(const float*, const float*, const float*) {
}

void PluginRenderer::SetClearColor(unsigned color) {
  this->clearColor = color;
}

float PluginRenderer::FPS() const {
  return this->fps;
}

void PluginRenderer::ClearDepth(int clearColor) {
  this->device->Clear(clearColor != 0, true, 0xFF000000u);
}

void PluginRenderer::ClearWorld() {
  unsigned color = this->clearColor;
  if (this->fog.enabled == 1 && static_cast<CGameMode*>(g_modeMgr.GetGameMode())->scene->backgroundFog == 1) {
    color = this->BlendColor(this->clearColor, g_worldOverlayColor);
  }

  this->device->Clear(true, true, color);
}

void PluginRenderer::Draw(
  D3DPRIMITIVETYPE type, const void* vertices, int vertexCount, UINT stride, const std::uint16_t* indices, UINT indexCount, bool lightmapped
) {
  if (indexCount) {
    this->device->Draw(type, PrimitiveCount(type, indexCount), vertices, vertexCount, stride, indices, indexCount, lightmapped);
  } else {
    this->device->Draw(type, PrimitiveCount(type, vertexCount), vertices, vertexCount, stride, nullptr, 0, lightmapped);
  }
}

void PluginRenderer::DrawPrimitive(RenderCommand* primitive) {
  // A draw the game makes outside the queues reads its memory now: on the render thread, waited for.
  if (this->device->Deferring()) {
    this->device->extensions->SyncCall([&] { this->DrawPrimitive(primitive); });
    return;
  }
  if (primitive->vertexCount <= 0 || (device->extensions && device->extensions->RunDrawCallbacks(primitive))) {
    return;
  }

  this->Draw(
    static_cast<D3DPRIMITIVETYPE>(primitive->primitiveType), primitive->vertices, primitive->vertexCount, sizeof(RenderVertex), primitive->indices,
    primitive->indexCount, false
  );
}

void PluginRenderer::DrawLightmapped(const LightmappedCommand* primitive) {
  if (this->device->Deferring()) {
    this->device->extensions->SyncCall([&] { this->DrawLightmapped(primitive); });
    return;
  }
  if (primitive->vertexCount <= 0) {
    return;
  }

  this->Draw(
    static_cast<D3DPRIMITIVETYPE>(primitive->primitiveType), primitive->vertices, primitive->vertexCount, sizeof(LightmappedVertex),
    primitive->indices, primitive->indexCount, true
  );
}

void PluginRenderer::DrawLightmappedPrimitive(LightmappedPrimitive* primitive) {
  this->DrawLightmapped(primitive);
}

void PluginRenderer::DrawAuxiliaryPrimitive(LightmappedCommand* primitive) {
  this->DrawLightmapped(primitive);
}

void PluginRenderer::SetFog(int enabled) {
  // Fog is computed per vertex from the specular alpha in the shader, which D3DPRASTERCAPS_FOGVERTEX reports.
  this->fog.dirty = 1;
  this->fog.supported = 1;
  this->fog.enabled = enabled;
  g_fogRange = 1;
  g_fogVertexMode = D3DFOG_LINEAR;
}

// DX9 also sets world/view/projection transforms, which have no effect on pre-transformed vertices.
// The fog as CaptureState read it from the game when the frame was queued.
void PluginRenderer::ApplyFog() {
  const PluginFrameQueues& q = *this->m_queues;
  if (q.fogDirty) {
    this->device->state.SetRenderState(D3DRS_FOGCOLOR, q.fogColor);
    this->device->state.SetRenderState(D3DRS_RANGEFOGENABLE, q.fogRange);
    this->device->state.SetRenderState(D3DRS_FOGSTART, FtoDW(q.fogStart));
    this->device->state.SetRenderState(D3DRS_FOGEND, FtoDW(q.fogEnd));
    this->device->state.SetRenderState(D3DRS_FOGDENSITY, FtoDW(q.fogDensity));
    this->device->state.SetRenderState(D3DRS_FOGTABLEMODE, D3DFOG_NONE);
    this->device->state.SetRenderState(D3DRS_FOGVERTEXMODE, q.fogVertexMode);
  }

  this->device->state.SetRenderState(D3DRS_FOGENABLE, q.fogEnabled);
}

void PluginRenderer::CaptureState(PluginFrameQueues& q) {
  BuildTimer timer(RendererBuildCapture);
  q.fogDirty = this->fog.dirty == 1;
  if (q.fogDirty) {
    q.fogStart = g_depthStart * 1490.0f + 10.0f;
    q.fogEnd = g_depthEnd * 1490.0f + 10.0f;
    q.fogColor = g_worldOverlayColor;
    q.fogRange = g_fogRange;
    q.fogDensity = g_fogDensity;
    q.fogVertexMode = g_fogVertexMode;
    this->fog.dirty = 0;
  }
  q.fogEnabled = this->fog.enabled;
  q.twoPass = this->twoPass;
  q.lightmapOn = g_serviceOptions.Get(TT_LIGHTMAP_ON_OFF) != 0;
  q.multitexture = g_multitexture;
  q.sequence = this->m_sequence++;
  q.retainedWorld = std::move(replayWorld);
  q.batchSprites = g_fastGeometry && device->fast && OptimizeSwitch_Enabled();
}

namespace {
  void SwapQueues(CRenderer& game, PluginFrameQueues& q) {
    game.opaqueQueue.swap(q.opaque);
    game.preOpaqueQueue.swap(q.preOpaque);
    game.postOpaqueQueue.swap(q.postOpaque);
    game.secondaryOpaqueQueue.swap(q.secondaryOpaque);
    game.customBlendQueue.swap(q.customBlend);
    game.topmostCustomBlendQueue.swap(q.topmostCustomBlend);
    game.depthSortedAlphaQueue.swap(q.depthSortedAlpha);
    game.alphaTestedQueue.swap(q.alphaTested);
    game.noDepthAlphaQueue.swap(q.noDepthAlpha);
    game.alphaQueue.swap(q.alpha);
    game.secondaryAlphaQueue.swap(q.secondaryAlpha);
    game.depthSortedAdditiveQueue.swap(q.depthSortedAdditive);
    game.additiveQueue.swap(q.additive);
    game.noDepthAdditiveQueue.swap(q.noDepthAdditive);
    game.topmostAlphaQueue.swap(q.topmostAlpha);
    game.highAlphaRefQueue.swap(q.highAlphaRef);
    game.noDepthCustomBlendQueue.swap(q.noDepthCustomBlend);
    game.auxiliaryQueue.swap(q.auxiliary);
  }
}

PluginFrameQueues::~PluginFrameQueues() {
  // The vertex pool's blocks are the game's type: deleted as RenderVertexPool deletes them.
  for (auto* block : this->vertexActive) delete block;
}

RenderVertex* RendererCore_EffectVertices(unsigned count) {
  auto* r = g_worldRenderer;
  if (!r || r != g_renderer || count > EffectVertices::blockSize) return nullptr;
  auto& arena = r->effects;
  if (!arena.active || arena.used + count > EffectVertices::blockSize) {
    if (arena.active == arena.blocks.size()) arena.blocks.emplace_back();
    auto& block = arena.blocks[arena.active];
    if (block.use_count() != 1) {
      block.reset(new RenderVertex[EffectVertices::blockSize]);
      CountBuildAllocation(EffectVertices::blockSize * sizeof(RenderVertex));
    }
    ++arena.active;
    arena.used = 0;
  }
  auto* vertices = arena.blocks[arena.active - 1].get() + arena.used;
  arena.used += count;
  return vertices;
}

void PluginRenderer::Snapshot(PluginFrameQueues& q) {
  BuildTimer timer(RendererBuildSnapshot);
  SwapQueues(*this, q);
  this->lightmappedFirst.swap(q.lightmapped);

  // What the frame will hold of the game's pools: commands and vertices there need no copy.
  this->m_commandIndex.Update(this->commands.m_commands);
  this->m_primitiveIndex.Update(this->primitives.m_commands);
  q.vertexRanges.clear();
  // Transfer ownership rather than copying all projected effect vertices into q.vertices.
  std::swap(effects, q.effects);
  effects.Reset();
  for (unsigned i = 0; i < q.effects.active; ++i) {
    const auto* start = q.effects.blocks[i].get();
    q.vertexRanges.emplace_back(start, start + EffectVertices::blockSize);
  }
  for (const auto* block : this->vertices.m_active) q.vertexRanges.emplace_back(block->data(), block->data() + block->size());
  std::sort(q.vertexRanges.begin(), q.vertexRanges.end());
  const auto inVertexPool = [&](const RenderVertex* vertices) {
    auto it = std::upper_bound(q.vertexRanges.begin(), q.vertexRanges.end(), vertices,
                               [](const RenderVertex* v, const auto& range) { return v < range.first; });
    return it != q.vertexRanges.begin() && vertices < (--it)->second;
  };

  // Pass 1: what must be copied. Commands from the pools are drawn in place unless their vertices are elsewhere (a
  // triangle of an effect, SubmitTriangle, rewritten next frame) or they have indices (plugins' per-frame buffers):
  // those are patched in place, as each is one pool element. A command outside the pools (a member of an effect or a
  // window) is copied whole, once however many queues hold it: marked in padding_0016, which the game never writes.
  struct Work {
    RenderCommand* command;  // the game's
    bool whole;              // copied into q.commands
    bool vertices, indices;
  };
  thread_local std::vector<Work> work;
  thread_local std::vector<std::pair<RenderCommand**, std::size_t>> rewrite;  // queue slot -> its whole copy
  work.clear();
  rewrite.clear();
  q.originals.clear();
  const std::uint16_t tag = static_cast<std::uint16_t>(0x8000u | (q.sequence & 0x7FFFu));
  std::size_t vertexCount = 0, indexCount = 0;
  const auto* retained = q.retainedWorld.get();
  const auto* firstSaved = retained ? retained->commands.data() : nullptr;
  const auto* endSaved = firstSaved ? firstSaved + retained->commands.size() : nullptr;
  const auto visit = [&](RenderCommand*& slot) {
    RenderCommand* const command = slot;
    if (!command || (firstSaved && command >= firstSaved && command < endSaved)) return;
    const bool primitive = this->m_primitiveIndex.Contains(command);
    const bool pooled = primitive || this->m_commandIndex.Contains(command);
    const bool ownVertices = command->vertexCount <= 0 || (primitive && command->vertices == static_cast<RenderPrimitive*>(command)->quad) ||
                             inVertexPool(command->vertices);
    if (pooled) {
      if (ownVertices && !command->indices) return;
    } else {
      if (command->padding_0016 == tag) {
        const auto found = std::find(q.originals.begin(), q.originals.end(), command);
        if (found != q.originals.end()) {
          rewrite.emplace_back(&slot, found - q.originals.begin());
          return;
        }
      }
      command->padding_0016 = tag;
      rewrite.emplace_back(&slot, q.originals.size());
      q.originals.push_back(command);
    }
    const Work item{command, !pooled, !ownVertices, command->indices != nullptr};
    if (item.vertices) vertexCount += command->vertexCount;
    if (item.indices) indexCount += command->indexCount;
    work.push_back(item);
  };
  for (auto* queue : {&q.opaque, &q.preOpaque, &q.postOpaque, &q.secondaryOpaque, &q.customBlend, &q.topmostCustomBlend}) {
    for (RenderCommand*& slot : *queue) visit(slot);
  }
  for (auto* queue : {&q.depthSortedAlpha, &q.alphaTested, &q.noDepthAlpha, &q.alpha, &q.secondaryAlpha, &q.depthSortedAdditive,
                      &q.additive, &q.noDepthAdditive, &q.topmostAlpha, &q.highAlphaRef, &q.noDepthCustomBlend}) {
    for (DepthPrimitive& entry : *queue) visit(entry.primitive);
  }
  // Auxiliary commands are members of effects (NyanggrassEffect): copied whole with their vertices.
  std::size_t lightmappedVertexCount = 0;
  for (const LightmappedCommand* command : q.auxiliary) {
    if (command->vertexCount > 0) lightmappedVertexCount += command->vertexCount;
    if (command->indices) indexCount += command->indexCount;
  }

  // Pass 2: sized once, then filled (pointers into the arrays stay valid).
  const auto resize = [](auto& v, std::size_t count) {
    const auto old = v.capacity();
    v.resize(count);
    if (v.capacity() != old) CountBuildAllocation((v.capacity() - old) * sizeof(v[0]));
  };
  resize(q.commands, q.originals.size());
  resize(q.vertices, vertexCount);
  resize(q.indices, indexCount);
  resize(q.lightmappedCommands, q.auxiliary.size());
  resize(q.lightmappedVertices, lightmappedVertexCount);
  RenderCommand* whole = q.commands.data();
  RenderVertex* vertices = q.vertices.data();
  std::uint16_t* indices = q.indices.data();
  for (const Work& item : work) {
    RenderCommand* target = item.command;
    if (item.whole) {
      std::memcpy(whole, item.command, sizeof(RenderCommand));
      target = whole++;
    }
    if (item.vertices) {
      std::memcpy(vertices, target->vertices, target->vertexCount * sizeof(RenderVertex));
      target->vertices = vertices;
      vertices += target->vertexCount;
    }
    if (item.indices) {
      std::memcpy(indices, target->indices, target->indexCount * sizeof(std::uint16_t));
      target->indices = indices;
      indices += target->indexCount;
    }
  }
  for (const auto& entry : rewrite) *entry.first = &q.commands[entry.second];

  LightmappedVertex* lightmappedVertices = q.lightmappedVertices.data();
  for (std::size_t i = 0; i < q.auxiliary.size(); ++i) {
    LightmappedCommand& copy = q.lightmappedCommands[i];
    std::memcpy(&copy, q.auxiliary[i], sizeof(LightmappedCommand));
    if (copy.vertexCount > 0) {
      std::memcpy(lightmappedVertices, copy.vertices, copy.vertexCount * sizeof(LightmappedVertex));
      copy.vertices = lightmappedVertices;
      lightmappedVertices += copy.vertexCount;
    }
    if (copy.indices) {
      std::memcpy(indices, copy.indices, copy.indexCount * sizeof(std::uint16_t));
      copy.indices = indices;
      indices += copy.indexCount;
    }
    q.auxiliary[i] = &copy;
  }

  // The pools go with the frame; the game gets the ones this frame object held before (drawn, or empty: Acquire
  // grows them). Their positions point into the pools given away until ClearFrame rewinds them, right after.
  this->commands.m_commands.swap(q.commandPool);
  this->primitives.m_commands.swap(q.primitivePool);
  this->lightmapped.m_commands.swap(q.lightmappedPool);
  this->vertices.m_active.swap(q.vertexActive);
  std::swap(this->m_commandIndex, q.commandIndex);
  std::swap(this->m_primitiveIndex, q.primitiveIndex);
}

void PluginRenderer::Tuner::Frame(bool threadAllowed, int& out) {
  if (this->fixed == -2) {
    char value[4] = {};
    this->fixed = -1;
    if (GetEnvironmentVariableA("RENDERERDX12_MODE", value, sizeof(value)) && value[0] >= '0' && value[0] <= '3') {
      this->fixed = value[0] - '0';
      LogRenderer("RendererDX12: render thread %d, early submit %d (RENDERERDX12_MODE)", this->fixed & 1, this->fixed >> 1);
    } else if (GetEnvironmentVariableA("RENDERERDX12_TUNE", value, sizeof(value)) && value[0] == '0') {
      this->fixed = 3;
      LogRenderer("RendererDX12: no measuring (RENDERERDX12_TUNE=0): render thread with its setting, early submit on");
    }
  }
  if (this->fixed >= 0) {
    out = threadAllowed ? this->fixed : (this->fixed & ~1);
    return;
  }
  // A round runs the choices in short slices, interleaved (A B C D A B C D ...), so a load that changes during the
  // round (a burst of monsters arriving) weighs on every choice alike; each choice's slices are compared by their
  // median ms per frame. A slice's first frames are not counted (the render thread's pipeline fills or drains). A
  // choice replaces the one in use only after winning two rounds in a row by kMargin; rounds repeat every kPeriodMs.
  constexpr double kSliceMs = 100, kSettleMs = 20, kPeriodMs = 10000, kMargin = 0.03;
  static const auto frequency = [] { LARGE_INTEGER f; QueryPerformanceFrequency(&f); return f; }();
  LARGE_INTEGER counter;
  QueryPerformanceCounter(&counter);
  const auto ms = [&](LONGLONG from) { return double(counter.QuadPart - from) * 1000.0 / double(frequency.QuadPart); };
  if (!threadAllowed) this->choice &= ~1;
  int choices[kChoices];
  int count = 0;
  for (int c = 0; c < kChoices; ++c) {
    if (!(c & 1) || threadAllowed) choices[count++] = c;
  }

  if (this->slice < 0) {
    if (this->settledAt != 0 && ms(this->settledAt) < kPeriodMs) {
      out = this->choice;
      return;
    }
    this->slice = 0;
    this->sliceStart = counter.QuadPart;
    this->sliceFrames = 0;
    for (auto& list : this->samples) list.clear();
  } else {
    const double elapsed = ms(this->sliceStart);
    if (this->sliceFrames == 0 && elapsed >= kSettleMs) {
      this->sliceStart = counter.QuadPart;
      this->sliceFrames = 1;
    } else if (this->sliceFrames > 0) {
      ++this->sliceFrames;
      if (elapsed >= kSliceMs) {
        this->samples[choices[this->slice % count]].push_back(elapsed / double(this->sliceFrames - 1));
        ++this->slice;
        this->sliceStart = counter.QuadPart;
        this->sliceFrames = 0;
        if (this->slice == count * kSlicesPerChoice) {
          double median[kChoices] = {};
          for (int i = 0; i < count; ++i) {
            auto& list = this->samples[choices[i]];
            std::sort(list.begin(), list.end());
            median[choices[i]] = list.empty() ? 1e9 : list[list.size() / 2];
          }
          int winner = choices[0];
          for (int i = 1; i < count; ++i) {
            if (median[choices[i]] < median[winner]) winner = choices[i];
          }
          const bool better = winner != this->choice && median[winner] < median[this->choice] * (1.0 - kMargin);
          const int previous = this->choice;
          if (better && winner == this->candidate) {
            this->choice = winner;
            this->candidate = -1;
          } else {
            this->candidate = better ? winner : -1;
          }
          LogRenderer("RendererDX12: median ms per frame: %.3f one thread, %.3f render thread, %.3f one thread + early submit, "
                  "%.3f render thread + early submit; %s %s%s",
                  median[0], median[1], median[2], median[3],
                  this->choice != previous ? "now using" : this->candidate >= 0 ? "still using (one more win to switch)" : "keeping",
                  (this->choice & 1) ? "the render thread" : "one thread", (this->choice & 2) ? " with early submit" : "");
          this->slice = -1;
          // A pending switch is confirmed right away rather than after a full period.
          this->settledAt = this->candidate >= 0 ? 0 : counter.QuadPart;
          out = this->choice;
          return;
        }
      }
    }
  }
  out = choices[this->slice % count];
}

// RenderThread off: the game's own queues are drawn here, as before (swapped in and back for ClearFrame). On: they
// are moved into a frame packet (Snapshot), which the render thread draws while the game builds the next.
bool PluginRenderer::Draw() {
  RenderDevice* const device = this->device;
  // /optimize (OptimizeSwitch) takes effect here, between two frames: stopping the render thread draws every frame
  // handed over first.
  const bool optimized = OptimizeSwitch_Enabled();
  device->SetOptimized(optimized);
  auto* ext = device->extensions;
  // Native renderers' extensions are only their world callbacks: no render thread or early submit to tune.
  if (ext && !device->native) {
    int choice = 0;
    if (optimized) m_tuner.Frame(ext->ThreadAllowed(), choice);
    ext->SetEarlySubmit((choice & 2) != 0);
    const bool threaded = (choice & 1) != 0;
    if (threaded != ext->Threaded()) {
      if (threaded) ext->StartRenderThread();
      else ext->StopRenderThread();
    }
  }
  if (!ext || !ext->Threaded()) {
    PluginFrameQueues& q = this->m_direct;
    this->CaptureState(q);
    SwapQueues(*this, q);
    this->lightmappedFirst.swap(q.lightmapped);
    if (ext) ext->Publish(q.sequence);
    device->state.Begin();
    if (ext) ext->drawing = {true, q.sequence, nullptr, nullptr, nullptr};
    this->DrawQueues(q);
    effects.Reset();
    replayWorld.reset();
    if (ext) {
      ext->drawing.active = false;
      ext->FrameDrawn(q.sequence);
    }
    this->m_queues = nullptr;
    SwapQueues(*this, q);
    this->lightmappedFirst.swap(q.lightmapped);
    this->ClearFrame();
    device->state.End();
    return true;
  }

  // UINT_MAX and zero both select slot zero. Drain before the counter wraps so
  // frame parity and the driver's completion counter restart together.
  if (m_sequence == 0 && m_slots[0]) ext->SyncCall([] {});
  auto& slot = m_slots[m_sequence % 3];
  if (!slot) slot = std::make_unique<PluginFrameQueues>();
  PluginFrameQueues& q = *slot;
  this->CaptureState(q);
  this->Snapshot(q);
  this->ClearFrame();
  // Publishers keep two copies picked by index parity: the frame two back used the copy this publish overwrites, so
  // it must be drawn first. Without publishers nothing is overwritten: the slot reused here belongs to the frame
  // three back, whose packet SubmitPacket already saw finish (at most two are in flight), so the game only waits there.
  static const auto hasPublishers = [] {
    const HMODULE dx12 = GetModuleHandleA("RendererDX12.dll");
    return dx12 ? reinterpret_cast<bool (*)()>(GetProcAddress(dx12, "RendererDX12_HasPublishCallbacks")) : nullptr;
  }();
  if (q.sequence >= 2 && (!hasPublishers || hasPublishers())) {
    FenceWaitTimer wait;
    ext->WaitDrawn(q.sequence - 1);
  }
  ext->Publish(q.sequence);
  ext->Defer([this, frame = slot.get()] {
    auto* ext = this->device->extensions;
    this->device->state.Begin();
    const RenderCommand* const begin = frame->commands.data();
    ext->drawing = {true, frame->sequence, begin, begin + frame->commands.size(), frame->originals.data()};
    this->DrawQueues(*frame);
    frame->retainedWorld.reset();
    ext->drawing.active = false;
    this->m_queues = nullptr;
    this->device->state.End();
    ext->FrameDrawn(frame->sequence);
  });
  return true;
}

bool RendererCore_RequestReadback() {
  if (!g_worldRenderer || g_worldRenderer != g_renderer) return false;
  const auto request = [](const char* driver, const char* symbol) {
    const HMODULE module = GetModuleHandleA(driver);
    auto fn = module ? reinterpret_cast<bool (*)()>(GetProcAddress(module, symbol)) : nullptr;
    return fn && fn();
  };
  return request("RendererDX12.dll", "RendererDX12_RequestReadback") ||
         request("RendererVulkan.dll", "RendererVulkan_RequestReadback") ||
         request("RendererOpenGL.dll", "RendererOpenGL_RequestReadback");
}

void PluginRenderer::Present(bool) {
  BuildFrameEnd();
  if (g_modeMgr.currentMode && g_modeMgr.currentMode->screenshotRequested) RendererCore_RequestReadback();
  ++this->frame;
  ++this->frames;
  const unsigned now = timeGetTime();
  const unsigned elapsed = now - this->lastTick;

  if (elapsed >= 1000) {
    const unsigned count = this->frames;
    this->frames = 0;
    this->lastTick = now;
    this->fps = static_cast<float>(count) / (static_cast<float>(elapsed) / 1000.0f);
  }

  static constexpr char source[] = "Renderer.cpp";
  g_renderDiagnosticLine = __LINE__;
  g_renderDiagnosticFile = source;
  if (auto* ext = device->extensions; ext && ext->Threaded()) {
    // The frame is presented on the render thread; this one waits only while two frames are in flight.
    RenderDevice* const device = this->device;
    ext->Defer([device] { PresentMeasured(*device); });
    ext->SubmitPacket();
  } else {
    PresentMeasured(*device);
  }
  g_renderDiagnosticLine = __LINE__;
  g_renderDiagnosticFile = source;
}

void PluginRenderer::CaptureBackBuffer() {
  this->m_captured = this->device->ReadScene();
}

void PluginRenderer::RestoreBackBuffer() {
  if (this->m_captured.size() != static_cast<std::size_t>(this->device->width) * this->device->height) {
    this->m_captured.clear();
    return;
  }

  this->device->WriteScene(this->m_captured.data());
}

bool PluginRenderer::RenderToTexture(int width, int height, const std::list<RenderCommand*>& primitives, CTexture*& texture) {
  // Draws the game's commands as they are now: on the render thread after every frame queued so far, waited for.
  if (this->device->Deferring()) {
    bool drawn = false;
    this->device->extensions->SyncCall([&] { drawn = this->RenderToTexture(width, height, primitives, texture); });
    return drawn;
  }
  PluginTexture* target;
  if (texture) {
    target = static_cast<PluginTexture*>(texture);
  } else {
    target = new (std::nothrow) PluginTexture(*this->device);
    if (!target) {
      return false;
    }

    if (!target->CreateRenderTarget(width, height)) {
      delete target;
      return false;
    }

    texture = target;
  }

  GpuResource* resource = target->Resource();
  if (!resource) {
    return false;
  }

  this->device->SetRenderTarget(resource);
  {
    ScopedDeviceStateDX12 restore(this->device->state);
    this->device->state.SetRenderState(D3DRS_ZENABLE, D3DZB_FALSE);
    this->device->state.SetRenderState(D3DRS_FOGENABLE, 0);
    this->device->state.SetRenderState(D3DRS_ALPHAREF, 1);
    this->device->state.SetRenderState(D3DRS_ALPHATESTENABLE, 1);
    this->device->state.SetRenderState(D3DRS_ALPHABLENDENABLE, 1);
    this->device->Clear(true, false, 0);

    for (const auto& primitive : primitives) {
      this->device->state.SetTexture(0, this->Texture(primitive->texture));
      this->DrawPrimitive(primitive);
    }
  }
  this->device->SetRenderTarget(nullptr);

  return true;
}

bool PluginRenderer::SaveScreenshot(const char* filename, int format, CTexture* overlay, const tagRECT* rectangle) {
  // The overlay is drawn onto the last frame: on the render thread once every frame queued so far is drawn.
  if (this->device->Deferring()) {
    bool saved = false;
    this->device->extensions->SyncCall([&] { saved = this->SaveScreenshot(filename, format, overlay, rectangle); });
    return saved;
  }
  if (overlay) {
    unsigned x = rectangle ? static_cast<unsigned>(rectangle->right) : this->device->width;
    unsigned y = rectangle ? static_cast<unsigned>(rectangle->bottom) : this->device->height;
    x -= overlay->Width();
    y -= overlay->Height();
    ScreenshotOverlay drawing;
    drawing.Draw(x, y, overlay, 0xFFFFFFFFu, 0, 0, false);

    this->device->state.Begin();
    {
      ScopedDeviceStateDX12 restore(this->device->state);
      this->device->state.SetRenderState(D3DRS_ZENABLE, D3DZB_FALSE);
      this->device->state.SetRenderState(D3DRS_FOGENABLE, 0);
      this->device->state.SetRenderState(D3DRS_ALPHAREF, 1);
      this->device->state.SetRenderState(D3DRS_ALPHATESTENABLE, 1);
      this->device->state.SetRenderState(D3DRS_ALPHABLENDENABLE, 1);

      for (RenderCommand* command : drawing.Primitives()) {
        this->device->state.SetTexture(0, this->Texture(command->texture));
        this->DrawPrimitive(command);
      }
    }
    this->device->state.End();
  }

  const std::vector<std::uint32_t> pixels = this->device->ReadScene();
  const LONG width = static_cast<LONG>(this->device->width);
  const LONG height = static_cast<LONG>(this->device->height);
  if (pixels.size() != static_cast<std::size_t>(width) * height) {
    return false;
  }

  RECT area = rectangle ? *rectangle : RECT{0, 0, width, height};
  area.left = std::clamp<LONG>(area.left, 0, width);
  area.top = std::clamp<LONG>(area.top, 0, height);
  area.right = std::clamp<LONG>(area.right, area.left, width);
  area.bottom = std::clamp<LONG>(area.bottom, area.top, height);
  if (area.right == area.left || area.bottom == area.top) {
    return false;
  }

  // D3DXIFF_BMP = 0, D3DXIFF_JPG = 1.
  return format == 1 ? WriteJpeg(filename, pixels.data(), width, area) : WriteBitmap(filename, pixels.data(), width, area);
}

bool PluginRenderer::SaveBitmapResource(const char* filename, int format, CBitmapRes* bitmap) {
  CTexture* overlay = nullptr;

  if (bitmap) {
    const auto& image = bitmap->image;
    overlay = g_texMgr.Upload(image.width, image.height, image.pixels, image.alpha != 0, 0, false, false, false);
  }

  const bool saved = this->SaveScreenshot(filename, format, overlay, nullptr);
  delete overlay;
  return saved;
}

int PluginRenderer::SaveBitmap(const char* filename, CBitmapRes* overlay) {
  return this->SaveBitmapResource(filename, 0, overlay);
}

int PluginRenderer::SaveJpeg(const char* filename, CBitmapRes* overlay) {
  return this->SaveBitmapResource(filename, 1, overlay);
}

void PluginRenderer::CleanupTextures() {
}

bool PluginRenderer::SaveLogo(std::string filename) {
  CTexture* overlay = g_texMgr.Load(Resolve("scr_logo.bmp"), 0, false, true, false);

  return this->SaveScreenshot(filename.c_str(), 1, overlay, nullptr);
}

int PluginRenderer::LockBackBuffer() {
  this->m_lockedBackBuffer = this->device->ReadScene();
  if (this->m_lockedBackBuffer.empty()) {
    return 0;
  }

  this->backBuffer.pixels = this->m_lockedBackBuffer.data();
  this->backBuffer.pitch = static_cast<int>(this->device->width * 4);
  this->backBuffer.bitsPerPixel = 32;
  return 1;
}

void PluginRenderer::UnlockBackBuffer() {
  if (this->m_lockedBackBuffer.empty()) {
    return;
  }

  this->device->WriteScene(this->m_lockedBackBuffer.data());
  this->m_lockedBackBuffer.clear();
  this->backBuffer.pixels = nullptr;
}
