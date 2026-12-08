// The game side of the shadows (Shadows.h, ShadowsDX9.h).
//
// Casters:
// - The map's ground, once per map: every cell's top and cliff walls, so hills and cliffs cast.
// - The map's models (buildings, trees, fences), once per map: every face in world space with its texture, whose
//   alpha cuts foliage out. Only the ground and the models near the view are drawn into the depth map each frame.
// - Characters and monsters: CRenderObject::DrawQuad (hooked) draws every sprite cell, players' layers included;
//   the quad it submits is taken from the shared CRenderer::Submit hook and put back in the world as an upright
//   card on the actor's ground point. The card is turned to face the sun, so the shadow keeps the sprite's full
//   outline whatever the camera's angle (a card facing the camera would cast a line when the sun is beside it).
//
// The frame, in CRendererDX9::DrawQueues (hooked): the world is drawn into a depth buffer that can be read as a
// texture. CRendererDX9::DrawAuxiliaryQueue (hooked) is called by DrawQueues once the opaque models and the ground
// are drawn and before the sprites, water and effects: the shadows are applied there, so they fall on the ground and
// the buildings. The sprites are drawn after that: CRendererDX9::DrawAlphaQueues (hooked) is called by DrawQueues
// once they all are, and the same quads are drawn again there to darken those the ground or a model shades (a
// sprite's own card, and other sprites', do not shade it).
//
// The game's Shadow Display setting (TT_LIGHTMAP_ON_OFF) turns these shadows on and off along with the ground's
// lightmap, which it switches in the game. The setting itself is never faked: the ground is built and drawn with it,
// and must see one value. The game's own shadows are left out instead:
// - the round blot CRenderObject::DrawShadow (hooked) draws under every actor, while these are drawn;
// - the shadows painted on the ground, when the map loads: CGndRes::Lightmap (hooked) decodes each 8x8 lightmap tile
//   for GroundLightmapSet::Build; its first 64 bytes are the shadow mask (255 lit, 0 shadowed), which is cleared. The
//   tile's coloured lighting is untouched. Decided per map load: a map loaded without these shadows keeps its own.
#include <d3d9.h>

#include "Shadows.h"

#include "FrameState.h"
#include "ModelTriangles.h"
#include "Settings.h"
#include "ShadowsDX9.h"
#include "Water.h"
#include "WorldFrame.h"

#include "RoPlugin.h"

#include "Contents/Actors/RenderObject.h"
#include "Contents/Camera/Camera.h"
#include "Contents/Configuration/ServiceOptions.h"
#include "Contents/Ground/GroundGeometry.h"
#include "Contents/World/World.h"
#include "Contents/World/WorldModelLoading.h"
#include "Render/DX9/RendererDX9.h"
#include "Render/DX9/TextureDX9.h"
#include "Render/Primitives/RenderPrimitive.h"
#include "Render/Primitives/RenderQueues.h"
#include "Render/Primitives/SpriteQuad.h"
#include "Render/Projection/RenderProjection.h"
#include "UI/GameSettings/TalkType.h"
#include "Render/Renderer.h"

#include <algorithm>
#include <cmath>
#include <cstring>

namespace enhanced {
  namespace {
    constexpr std::size_t kMaxFixedVertices = 3000000;  // 60 MB of casters: more than any shipped map

    struct Card {
      IDirect3DTexture9* texture;
      float pivot[3];  // the actor's position: the point its sprite stands on
      struct {
        float x, y, z, rhw, u, v;
      } corner[4];     // as submitted, on screen
    };

    struct ModelRange {
      float x, z, radius;      // on the ground plane
      unsigned first, count;   // in State::batches
    };

    struct State {
      const GroundGeometry* ground = nullptr;  // the map the fixed casters were built for
      int built = 0;                           // world.models[0, built) are in them
      bool full = false;
      std::vector<ShadowBatch> batches;        // every model's, in model order
      std::vector<ModelRange> models;
      std::vector<vector3d> scratch;
      std::vector<Card> cards;
      ShadowCasters casters;
      ShadowView view{};
      bool gathering = false;  // between BeginShadowFrame and FinishShadowFrame, with the shadows turned on
      bool ready = false;      // casters and view are this frame's, not drawn yet
      bool drawing = false;    // inside DrawQueues, with the readable depth buffer bound
      bool unavailable = false;  // the device refused the last frame's shadows: the game's own are kept
    } g_state;

    const CRenderObject* g_caster;

    bool g_terrainBuilt;  // the ground of State::ground is in the fixed casters

    void (CRenderObject::*g_objectShadow)(int, float);
    void (CRenderObject::*g_drawQuad)(const SpriteQuad&, const std::uint32_t*, int, float, float, int);
    void (CRendererDX9::*g_drawQueues)();
    void (CRendererDX9::*g_drawAuxiliaryQueue)();
    void (CRendererDX9::*g_drawAlphaQueues)();
    decltype(&CGndRes::Lightmap) g_lightmap;

    IDirect3DTexture9* Native(CTexture* texture) {
      return texture ? static_cast<CTextureDX9*>(texture)->NativeTexture() : nullptr;
    }

    void AddModel(C3dActor& model) {
      State& s = g_state;
      ModelRange range;
      range.first = static_cast<unsigned>(s.batches.size());
      std::vector<ShadowVertex>& out = s.casters.fixed;
      VisitModelFaces(model, s.scratch, [&](const C3dNode& node, int index, const vector3d& a, const vector3d& b, const vector3d& c) {
        if (out.size() + 3 > kMaxFixedVertices) {
          s.full = true;
          return;
        }
        // The face's own texture coordinates (C3dNode::Draw reads them from faceState); without them it is solid.
        const bool textured = static_cast<std::size_t>(index) < node.faceState.size() && !node.textures.empty();
        IDirect3DTexture9* texture = textured ? Native(node.textures[node.mesh->faces[index].texture % node.textures.size()]) : nullptr;
        static constexpr float none[3][2] = {};
        const float (*uv)[2] = texture ? node.faceState[index].uv : none;
        const unsigned first = static_cast<unsigned>(out.size());
        out.push_back({a.x, a.y, a.z, uv[0][0], uv[0][1]});
        out.push_back({b.x, b.y, b.z, uv[1][0], uv[1][1]});
        out.push_back({c.x, c.y, c.z, uv[2][0], uv[2][1]});
        if (s.batches.size() > range.first && s.batches.back().texture == texture) {
          s.batches.back().count += 3;
        } else {
          s.batches.push_back({texture, first, 3});
        }
      });
      range.count = static_cast<unsigned>(s.batches.size()) - range.first;
      if (range.count == 0) return;
      const float dx = (model.maximum[0] - model.minimum[0]) * 0.5f, dz = (model.maximum[2] - model.minimum[2]) * 0.5f;
      range.x = model.minimum[0] + dx;
      range.z = model.minimum[2] + dz;
      range.radius = std::sqrt(dx * dx + dz * dz);
      s.models.push_back(range);
    }

    // The ground as a caster: every cell's top and its two walls, in blocks of cells that are drawn into the depth map
    // only near the view, like the models.
    void AddTerrain(const GroundGeometry& ground) {
      State& s = g_state;
      constexpr int kBlock = 16;
      std::vector<ShadowVertex>& out = s.casters.fixed;
      const auto add = [&](const GroundQuad* quad, bool wall) {
        if (!quad) return;
        const GroundVertex* v = quad->vertices;
        // A wall between two cells at the same height has no area.
        if (wall && v[0].position[1] == v[2].position[1] && v[1].position[1] == v[3].position[1]) return;
        if (out.size() + 6 > kMaxFixedVertices) {
          s.full = true;
          return;
        }
        static constexpr int order[6] = {0, 1, 2, 2, 1, 3};  // GroundQuad is a strip
        for (int index : order) out.push_back({v[index].position[0], v[index].position[1], v[index].position[2], 0.0f, 0.0f});
      };
      for (int row = 0; row < ground.height; row += kBlock) {
        for (int column = 0; column < ground.width; column += kBlock) {
          const int rowEnd = std::min(row + kBlock, ground.height), columnEnd = std::min(column + kBlock, ground.width);
          const unsigned first = static_cast<unsigned>(out.size());
          for (int r = row; r < rowEnd; ++r) {
            for (int c = column; c < columnEnd; ++c) {
              const GroundCell& cell = ground.cells[static_cast<std::size_t>(r) * ground.width + c];
              add(cell.top, false);
              add(cell.side1, true);
              add(cell.side2, true);
            }
          }
          const unsigned count = static_cast<unsigned>(out.size()) - first;
          if (count == 0) continue;
          const float columns = static_cast<float>(columnEnd - column), rows = static_cast<float>(rowEnd - row);
          ModelRange range;
          range.x = (static_cast<float>(column - ground.width / 2) + columns * 0.5f) * ground.cellSize;
          range.z = (static_cast<float>(row - ground.height / 2) + rows * 0.5f) * ground.cellSize;
          range.radius = 0.5f * ground.cellSize * std::sqrt(columns * columns + rows * rows);
          range.first = static_cast<unsigned>(s.batches.size());
          range.count = 1;
          s.batches.push_back({nullptr, first, count});
          s.models.push_back(range);
        }
      }
    }

    void ResetWorld(const GroundGeometry* ground) {
      State& s = g_state;
      s.ground = ground;
      s.built = 0;
      s.full = false;
      g_terrainBuilt = false;
      s.batches.clear();
      s.models.clear();
      s.casters.fixed.clear();
      s.casters.fixedBatches.clear();
      ++s.casters.fixedRevision;
    }

    // The height of the drawn ground at (x, z), from the cell's four corner heights; `fallback` outside the map.
    float GroundHeight(const GroundGeometry& ground, float x, float z, float fallback) {
      if (ground.width <= 0 || ground.cellSize <= 0.0f || ground.cells.size() != static_cast<std::size_t>(ground.width) * ground.height) return fallback;
      const float fx = x / ground.cellSize + static_cast<float>(ground.width / 2), fz = z / ground.cellSize + static_cast<float>(ground.height / 2);
      const int column = static_cast<int>(std::floor(fx)), row = static_cast<int>(std::floor(fz));
      if (column < 0 || row < 0 || column >= ground.width || row >= ground.height) return fallback;
      const GroundCell& cell = ground.cells[static_cast<std::size_t>(row) * ground.width + column];
      if (!cell.top) return fallback;
      const float u = fx - static_cast<float>(column), v = fz - static_cast<float>(row);
      const float front = cell.heights[0] + (cell.heights[1] - cell.heights[0]) * u, back = cell.heights[2] + (cell.heights[3] - cell.heights[2]) * u;
      return front + (back - front) * v;
    }

    // The gathered sprite quads as upright cards facing the sun. A sprite is a flat picture drawn at its actor's
    // point: a pixel's offset from that point on screen, at that point's depth, is its place on the card. The depth
    // the game gives a sprite's vertices is not used: it is a drawing order (it differs per layer, and with the
    // zoom), not a distance.
    // The card stands on the drawn ground, which is a caster too: what of a card is under it casts nothing. An actor's
    // own height comes from the walkability map, which can lie below the drawn ground (the game's round shadow asks
    // the terrain for the same reason), so a card whose actor is under the ground is lifted onto it, and its foot
    // follows the ground's slope across the card.
    void BuildCards(const GroundGeometry& ground) {
      State& s = g_state;
      const ShadowView& view = s.view;
      const float* m = view.view;
      std::vector<ShadowVertex>& out = s.casters.moving;
      float rightX = m[0], rightZ = m[6];
      const float rightLength = std::sqrt(rightX * rightX + rightZ * rightZ);
      if (s.cards.empty() || rightLength < 1e-4f) return;
      rightX /= rightLength;
      rightZ /= rightLength;
      // Across the sun's direction on the ground, on the same side as the camera's right: the outline is not mirrored.
      float acrossX = view.towardsLight[2], acrossZ = -view.towardsLight[0];
      const float acrossLength = std::sqrt(acrossX * acrossX + acrossZ * acrossZ);
      if (acrossLength < 0.05f) {
        acrossX = rightX, acrossZ = rightZ;  // sun overhead
      } else {
        const float side = acrossX * rightX + acrossZ * rightZ < 0.0f ? -1.0f : 1.0f;
        acrossX *= side / acrossLength;
        acrossZ *= side / acrossLength;
      }
      std::vector<ShadowReceiverVertex>& receivers = s.casters.receivers;
      for (const Card& card : s.cards) {
        // The actor's point on screen, as CRenderer::Project places it.
        const float* p = card.pivot;
        const float depth = m[2] * p[0] + m[5] * p[1] + m[8] * p[2] + m[11];
        if (!(depth > 0.0f)) continue;
        const float rhw = view.numerator / depth;
        const float unitX = rhw * view.scaleX, unitY = rhw * view.scaleY;  // pixels per world unit there
        if (std::fabs(unitX) < 1e-6f || std::fabs(unitY) < 1e-6f) continue;
        const float screenX = (m[0] * p[0] + m[3] * p[1] + m[6] * p[2] + m[9]) * unitX + view.centerX;
        const float screenY = (m[1] * p[0] + m[4] * p[1] + m[7] * p[2] + m[10]) * unitY + view.centerY;
        // World y grows downwards: a ground above the actor has the smaller y.
        const float groundY = GroundHeight(ground, p[0], p[2], p[1]);
        const float base = std::min(p[1], groundY);
        ShadowVertex corner[4];
        ShadowReceiverVertex receiver[4];
        bool receives = true;
        for (int i = 0; i < 4; ++i) {
          const auto& c = card.corner[i];
          const float lateral = (c.x - screenX) / unitX;
          // The card stands upright with the sprite's full height: view y to world y by the sign alone (m[4] is how
          // world y shows in view y). World y grows downwards; what hangs below the actor's point stays on the ground.
          const float rise = std::min((c.y - screenY) / unitY * (m[4] < 0.0f ? -1.0f : 1.0f), 0.0f);
          const float x = p[0] + acrossX * lateral, z = p[2] + acrossZ * lateral;
          // No steeper than 45 degrees: beside a cliff the card does not climb it.
          const float slope = std::clamp(GroundHeight(ground, x, z, groundY) - groundY, -std::fabs(lateral), std::fabs(lateral));
          corner[i] = {x, base + rise + slope, z, c.u, c.v};
          // As a receiver the card faces the camera, as the sprite is seen. Its lowest part is compared from a little
          // above the ground, higher the further it is from the actor's point: on a slope the ground beside the actor
          // rises above its feet, and would shade them.
          const float lifted = std::min(rise, -(2.0f + 0.5f * std::fabs(lateral)));
          receiver[i] = {c.x, c.y, c.z, c.rhw, c.u, c.v, p[0] + rightX * lateral, base + lifted, p[2] + rightZ * lateral};
          receives = receives && c.rhw > 0.0f;
        }
        const unsigned first = static_cast<unsigned>(out.size());
        static constexpr int order[6] = {0, 1, 2, 2, 1, 3};  // the quad is a strip: 0-1 top, 2-3 bottom
        for (int index : order) out.push_back(corner[index]);
        std::vector<ShadowBatch>& batches = s.casters.movingBatches;
        if (!batches.empty() && batches.back().texture == card.texture) {
          batches.back().count += 6;
        } else {
          batches.push_back({card.texture, first, 6});
        }
        if (receives) {
          const unsigned firstReceiver = static_cast<unsigned>(receivers.size());
          for (int index : order) receivers.push_back(receiver[index]);
          std::vector<ShadowBatch>& receiverBatches = s.casters.receiverBatches;
          if (!receiverBatches.empty() && receiverBatches.back().texture == card.texture) {
            receiverBatches.back().count += 6;
          } else {
            receiverBatches.push_back({card.texture, firstReceiver, 6});
          }
        }
      }
    }

    struct RenderObjectHook : CRenderObject {
      void DrawQuadDetour(const SpriteQuad& quad, const std::uint32_t* palette, int blend, float offsetX, float offsetY, int depthOffset) {
        // Sprite cells only: no additive or custom-blend overlays (auras, flashes, outlines), nothing half faded.
        const bool cast = g_state.gathering && (blend & (RSF_ADDITIVE | RSF_CUSTOM_BLEND)) == 0 && (quad.color >> 24) >= 0x80 && this->render.visible != 0;
        const CRenderObject* previous = g_caster;
        g_caster = cast ? this : nullptr;
        (this->*g_drawQuad)(quad, palette, blend, offsetX, offsetY, depthOffset);
        g_caster = previous;
      }

      void DrawShadowDetour(int argument, float scale) {
        if (g_state.gathering && !g_state.unavailable) return;
        (this->*g_objectShadow)(argument, scale);
      }
    };

    struct RendererHook : CRendererDX9 {
      void DrawQueuesDetour() {
        State& s = g_state;
        // The readable depth buffer serves the shadows, the water pass (run from the queues the original draws) and
        // the tilt-shift, which reads it in the post-processing pass (run inside the original, before the interface).
        const bool wanted = s.ready || WaterPending() || (g_settings.tiltShift > 0.0f && g_frame.pending);
        const bool bound = wanted && BeginSceneDepthDX9(this->nativeDevice);
        s.drawing = bound && s.ready;
        if (s.ready) s.unavailable = !bound;
        s.ready = false;
        (this->*g_drawQueues)();
        s.drawing = false;
        if (bound) EndSceneDepthDX9(this->nativeDevice);
      }

      void DrawAuxiliaryQueueDetour() {
        (this->*g_drawAuxiliaryQueue)();
        if (g_state.drawing) DrawShadowsDX9(this->nativeDevice, g_state.view, g_state.casters);
      }

      void DrawAlphaQueuesDetour() {
        (this->*g_drawAlphaQueues)();
        if (g_state.drawing) DrawSpriteShadowsDX9(this->nativeDevice, g_state.view, g_state.casters);
      }
    };

    struct GroundResourceHook : CGndRes {
      void LightmapDetour(int index, unsigned char* decoded) const {
        (this->*g_lightmap)(index, decoded);
        // Maps load on the active renderer; a device that refused the shadows keeps the game's.
        if (g_settings.shadows > 0.0f && !g_state.unavailable && ShadowBackend()) std::memset(decoded, 255, 64);
      }
    };
  }

  void BeginShadowFrame() {
    State& s = g_state;
    s.cards.clear();
    s.casters.moving.clear();
    s.casters.movingBatches.clear();
    s.casters.receivers.clear();
    s.casters.receiverBatches.clear();
    s.ready = false;
    s.gathering = g_settings.shadows > 0.0f && ServiceOptions::Get(TT_LIGHTMAP_ON_OFF);
  }

  void OnShadowSubmit(CRenderer&, RenderCommand* command, int flags) {
    const CRenderObject* caster = g_caster;
    if (!caster || command->vertexCount != 4 || !command->texture || (flags & RSF_NO_DEPTH)) return;
    Card card;
    card.texture = Native(command->texture);
    card.pivot[0] = caster->render.position.x;
    card.pivot[1] = caster->render.position.y;
    card.pivot[2] = caster->render.position.z;
    for (int i = 0; i < 4; ++i) {
      const RenderVertex& v = command->vertices[i];
      card.corner[i] = {v.x, v.y, v.z, v.rhw, v.u, v.v};
    }
    g_state.cards.push_back(card);
  }

  void FinishShadowFrame(const CView& view) {
    State& s = g_state;
    if (!s.gathering) return;
    s.gathering = false;
    CWorld* world = view.scene;
    if (!world || !world->ground || !g_renderer) return;
    if (s.ground != world->ground) ResetWorld(world->ground);
    const GroundGeometry& ground = *world->ground;
    if (!g_terrainBuilt && ground.width > 0 && ground.cells.size() == static_cast<std::size_t>(ground.width) * ground.height) {
      AddTerrain(ground);
      g_terrainBuilt = true;
      ++s.casters.fixedRevision;
      if (s.full) g_host->Log("%s: this map has more ground than the shadows hold; part of it casts none", kName);
    }
    // Models load on a worker thread; the game publishes them in order (CWorld::OnProcess), and only those are safe.
    const int published = std::min(world->published, static_cast<int>(world->models.size()));
    if (s.built < published) {
      const bool wasFull = s.full;
      for (; s.built < published; ++s.built) {
        if (C3dActor* model = world->models[s.built]) AddModel(*model);
      }
      ++s.casters.fixedRevision;
      if (s.full && !wasFull) g_host->Log("%s: this map has more model geometry than the shadows hold; some models cast none", kName);
    }

    ShadowView& out = s.view;
    std::copy_n(view.frame.view.values, 12, out.view);
    const RendererViewport& viewport = g_renderer->viewport;
    out.scaleX = viewport.scaleX;
    out.scaleY = viewport.scaleY;
    out.centerX = static_cast<float>(viewport.centerX);
    out.centerY = static_cast<float>(viewport.centerY);
    out.numerator = g_projectionDepthNumerator;
    out.offset = g_projectionDepthOffset;
    // g_worldLightDirection is the way the map's light travels: the ground is lit where its inward normal agrees with
    // it (GroundGeometry::Build). y grows downwards, so a sun above the map has a negative y towards it; a map whose
    // light is level or below is given a sun 20 degrees up, so shadows stay finite.
    float towards[3] = {-g_worldLightDirection.x, -g_worldLightDirection.y, -g_worldLightDirection.z};
    float length = std::sqrt(towards[0] * towards[0] + towards[1] * towards[1] + towards[2] * towards[2]);
    if (length < 1e-4f) {
      towards[0] = 0.0f, towards[1] = -1.0f, towards[2] = 0.0f;
      length = 1.0f;
    }
    for (float& value : towards) value /= length;
    towards[1] = std::min(towards[1], -0.34f);
    length = std::sqrt(towards[0] * towards[0] + towards[1] * towards[1] + towards[2] * towards[2]);
    for (int i = 0; i < 3; ++i) out.towardsLight[i] = towards[i] / length;
    const vector3d& target = view.camera.target;
    out.focus[0] = target.x, out.focus[1] = target.y, out.focus[2] = target.z;
    // The depth map covers the ground in view and no more, so its texels stay small on screen: half the view's
    // width at the target, or its height laid on the ground (the camera looks down at an angle, so that is longer),
    // with room for what stands just outside and casts into view. In steps: the map's texel grid changes only when
    // a step is crossed.
    const float halfWidth = viewport.width * 0.5f / std::fabs(viewport.scaleX * out.numerator);
    const float halfHeight = viewport.height * 0.5f / std::fabs(viewport.scaleY * out.numerator);
    const float wanted = std::clamp(view.camera.distance * std::max(halfWidth, 2.0f * halfHeight) * 1.8f, 200.0f, 1600.0f);
    out.radius = 200.0f * std::pow(1.25f, std::ceil(std::log(wanted / 200.0f) / std::log(1.25f)));
    out.opacity = g_settings.shadows;
    out.softness = g_settings.shadowSoftness;

    // A model up to one radius outside the area still reaches into it with its shadow.
    s.casters.fixedBatches.clear();
    for (const ModelRange& model : s.models) {
      const float dx = model.x - target.x, dz = model.z - target.z, reach = 2.0f * out.radius + model.radius;
      if (dx * dx + dz * dz > reach * reach) continue;
      s.casters.fixedBatches.insert(s.casters.fixedBatches.end(), s.batches.begin() + model.first, s.batches.begin() + model.first + model.count);
    }
    BuildCards(ground);
    s.ready = true;
  }

  void ForgetShadowWorld() {
    ResetWorld(nullptr);
    g_state.ready = false;
  }

  bool InstallShadows(const RoHostApi* host) {
    return ro::Hook(host, &CGndRes::Lightmap, &GroundResourceHook::LightmapDetour, g_lightmap, kName) &&
           ro::Hook(host, &CRenderObject::DrawQuad, &RenderObjectHook::DrawQuadDetour, g_drawQuad, kName) &&
           ro::Hook(host, &CRenderObject::DrawShadow, &RenderObjectHook::DrawShadowDetour, g_objectShadow, kName) &&
           ro::Hook(host, &CRendererDX9::DrawQueues, &RendererHook::DrawQueuesDetour, g_drawQueues, kName) &&
           ro::Hook(host, &CRendererDX9::DrawAuxiliaryQueue, &RendererHook::DrawAuxiliaryQueueDetour, g_drawAuxiliaryQueue, kName) &&
           ro::Hook(host, &CRendererDX9::DrawAlphaQueues, &RendererHook::DrawAlphaQueuesDetour, g_drawAlphaQueues, kName);
  }
}
