// The game side of the shadows (Shadows.h, ShadowEffect.h).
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
// The frame, through RenderLayer on DirectX 9 and 12: a frame with casters asks for a readable depth buffer
// (RenderLayer_RequestDepth). RenderLayer's opaque stage runs once the opaque models and the ground are drawn and
// before the sprites, water and effects: the shadows are applied there, so they fall on the ground and the buildings.
// The sprites are drawn after that: its alpha stage runs once they all are, and the same quads are drawn again there
// to darken those the ground or a model shades (a sprite's own card, and other sprites', do not shade it).
//
// The game's Shadow Display setting (TT_LIGHTMAP_ON_OFF) decides which shadows show, with the Shadows value:
// - on, Shadows > 0: these shadows only; on, Shadows 0 (or a device that refused them): the game's own shadows;
// - off: none. The game draws its round blots whatever the setting; they are left out here too.
// The setting turns the ground's lightmap on and off in the game, and is never faked: the ground is built and drawn
// with it, and must see one value. The game's own shadows are left out instead:
// - the round blots under actors and items (CRenderObject::DrawShadow, hooked) and under NPCs that are drawn as
//   characters (CCharacterRender::DrawShadow, hooked: returns no primitive);
// - the shadows painted on the ground, when the map loads: CGndRes::Lightmap (hooked) decodes each 8x8 lightmap tile
//   for GroundLightmapSet::Build; its first 64 bytes are the shadow mask (255 lit, 0 shadowed), which is cleared. The
//   tile's coloured lighting is untouched. Decided per map load: a map loaded without these shadows keeps its own.
#include "Shadows.h"
#include "GraphicsCoreApi.h"
#include "../../System/GameControl/GameControlApi.h"

#include "ModelTriangles.h"
#include "ShadowEffect.h"
#include "../SmoothTerrain/SmoothTerrainApi.h"

#include "RenderLayerApi.h"
#include "OptimizeSwitchApi.h"

#include "RoPlugin.h"

#include "Client/Mode/GameModeEnums.h"
#include "Contents/Actors/CharacterRender.h"
#include "Contents/Actors/RenderObject.h"
#include "Contents/Camera/Camera.h"
#include "Contents/Configuration/ServiceOptions.h"
#include "Contents/Effects/Core/MsgEffect.h"
#include "Contents/Ground/GroundGeometry.h"
#include "Contents/World/World.h"
#include "Contents/World/WorldModelLoading.h"
#include "Render/Primitives/RenderPrimitive.h"
#include "Render/Primitives/RenderQueues.h"
#include "Render/Primitives/SpriteQuad.h"
#include "Render/Projection/RenderProjection.h"
#include "UI/GameSettings/TalkType.h"
#include "Render/Renderer.h"

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstring>
#include <functional>
#include <iterator>
#include <memory>
#include <optional>
#include <utility>
#include <chrono>

namespace enhanced {
  namespace {
    constexpr std::size_t kMaxFixedVertices = 3000000;  // 60 MB of casters: more than any shipped map

    struct Card {
      const CTexture* texture;
      float pivot[3];  // the actor's position: the point its sprite stands on
      struct {
        float x, y, z, rhw, u, v;
      } corner[4];     // as submitted, on screen
    };

    struct ModelRange {
      float x, z, radius;      // on the ground plane
      unsigned first, count;   // in Building::batches
    };

    struct FrameInputs {
      std::vector<Card> cards;
      ShadowCasters casters;
      ShadowView view{};
      bool ready = false;
    };

    struct Building {
      FrameInputs frame;
      bool gathering = false;  // between BeginShadowFrame and FinishShadowFrame, with the shadows turned on
      bool unavailable = false;  // the fallback decision is the same for every actor this frame
      const GroundGeometry* ground = nullptr;  // the map the fixed casters were built for
      bool terrainBuilt = false;
      bool smoothTerrain = false;
      int built = 0;                           // world.models[0, built) are in them
      bool full = false;
      std::vector<ShadowBatch> batches;        // every model's, in model order
      std::vector<ModelRange> models;
      std::vector<vector3d> scratch;
      std::shared_ptr<ShadowGeometry> fixed;
      unsigned geometryRevision = 0;
      const std::vector<ShadowBatch>* fixedBatches = nullptr;
      // Choose, sort and merge batches again only when the geometry, centre or radius changes.
      unsigned selectedGeometry = 0;
      float batchesTarget[2] = {};
      float batchesRadius = 0.0f;
    } g_building;

    struct PublishedFrame {
      FrameInputs inputs;
      std::shared_ptr<const ShadowGeometry> fixed;
      const std::vector<ShadowBatch>* fixedBatches = nullptr;
    } g_published[2];

    // Publish and the builder share the main thread. Both published slots may hold the same selection; a third
    // buffer gives the builder somewhere to write a new one without changing either published frame.
    std::vector<ShadowBatch> g_fixedBatchBuffers[3];
    std::optional<unsigned> g_drawnIndex;      // render side: the opaque stage drew shadows for this publish
    std::atomic<bool> g_unavailable{false};   // render result used by the game to decide whether to keep its shadows
    const CRenderObject* g_caster;
    const CRenderObject* g_bird;
    decltype(&CMsgEffect::Render) g_renderEffect;

    void (CRenderObject::*g_objectShadow)(int, float);
    RenderPrimitive* (CCharacterRender::*g_characterShadow)(const float*, float) const;
    void (CRenderObject::*g_drawQuad)(const SpriteQuad&, const std::uint32_t*, int, float, float, int);
    decltype(&CGndRes::Lightmap) g_lightmap;

    void AddModel(C3dActor& model) {
      Building& s = g_building;
      ModelRange range;
      range.first = static_cast<unsigned>(s.batches.size());
      std::vector<ShadowVertex>& out = s.fixed->vertices;
      VisitModelFaces(model, s.scratch, [&](const C3dNode& node, int index, const vector3d& a, const vector3d& b, const vector3d& c) {
        if (out.size() + 3 > kMaxFixedVertices) {
          s.full = true;
          return;
        }
        // The face's own texture coordinates (C3dNode::Draw reads them from faceState); without them it is solid.
        const bool textured = static_cast<std::size_t>(index) < node.faceState.size() && !node.textures.empty();
        const CTexture* texture = textured ? node.textures[node.mesh->faces[index].texture % node.textures.size()] : nullptr;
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
      Building& s = g_building;
      constexpr int kBlock = 16;
      std::vector<ShadowVertex>& out = s.fixed->vertices;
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
              if (const auto* patch = TerrainFor(cell.top)) {
                s.smoothTerrain = true;
                for (const auto& part : *patch) add(&part, false);
              } else {
                add(cell.top, false);
              }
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
      Building& s = g_building;
      s.ground = ground;
      s.built = 0;
      s.full = false;
      s.terrainBuilt = false;
      s.smoothTerrain = false;
      s.batches.clear();
      s.models.clear();
      s.fixed.reset();
      s.fixedBatches = nullptr;
    }

    bool GroundUsable(const GroundGeometry& ground) {
      return ground.width > 0 && ground.cellSize > 0.0f && ground.cells.size() == static_cast<std::size_t>(ground.width) * ground.height;
    }

    // The height of the drawn ground at (x, z), from the cell's four corner heights; `fallback` outside the map.
    // The ground must be GroundUsable.
    float GroundHeight(const GroundGeometry& ground, float x, float z, float fallback) {
      const float fx = x / ground.cellSize + static_cast<float>(ground.width / 2), fz = z / ground.cellSize + static_cast<float>(ground.height / 2);
      // Left of or above the map is outside it; inside, truncation is the floor.
      if (!(fx >= 0.0f) || !(fz >= 0.0f)) return fallback;
      const int column = static_cast<int>(fx), row = static_cast<int>(fz);
      if (column >= ground.width || row >= ground.height) return fallback;
      const GroundCell& cell = ground.cells[static_cast<std::size_t>(row) * ground.width + column];
      if (!cell.top) return fallback;
      const float u = fx - static_cast<float>(column), v = fz - static_cast<float>(row);
      if (const auto* patch = TerrainFor(cell.top)) {
        const int n = patch->divisions;
        const int right = static_cast<int>(u * n), back = static_cast<int>(v * n);
        const auto& p = patch->parts[n * back + right].vertices;
        const float a = u * n - right, b = v * n - back;
        const float y1 = p[1].position[1], y2 = p[2].position[1];
        if (a + b <= 1) return (1 - a - b) * p[0].position[1] + a * y1 + b * y2;
        return (a + b - 1) * p[3].position[1] + (1 - b) * y1 + (1 - a) * y2;
      }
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
    // `cached`: the actor's projection is computed once per run of cards with the same pivot (the optimization);
    // otherwise once per card, as before. Both give the same casters.
    void BuildCards(const GroundGeometry& ground, ShadowCasters& casters, bool cached) {
      FrameInputs& s = g_building.frame;
      const ShadowView& view = s.view;
      const float* m = view.view;
      std::vector<ShadowVertex>& out = casters.moving;
      float rightX = m[0], rightZ = m[6];
      const float rightLength = std::sqrt(rightX * rightX + rightZ * rightZ);
      if (s.cards.empty() || rightLength < 1e-4f) return;
      rightX /= rightLength;
      rightZ /= rightLength;
      // Keep a fixed winding around the sun. Matching camera right mirrors asymmetric sprites at side light.
      float acrossX = view.towardsLight[2], acrossZ = -view.towardsLight[0];
      const float acrossLength = std::sqrt(acrossX * acrossX + acrossZ * acrossZ);
      if (acrossLength < 0.05f) {
        acrossX = rightX, acrossZ = rightZ;  // sun overhead
      } else {
        acrossX /= acrossLength;
        acrossZ /= acrossLength;
      }
      std::vector<ShadowReceiverVertex>& receivers = casters.receivers;
      const bool usable = GroundUsable(ground);
      const auto height = [&](float x, float z, float fallback) { return usable ? GroundHeight(ground, x, z, fallback) : fallback; };
      // An actor's layers share its point, and a card's top and bottom corners its sides: the same lookup is reused.
      // The projection and the ground lookup depend on the pivot only: computed once per actor (its cells and
      // layers follow each other in the list), with the same arithmetic.
      float lastPivotX = 0.0f, lastPivotY = 0.0f, lastPivotZ = 0.0f, lastGroundY = 0.0f;
      float unitX = 0.0f, unitY = 0.0f, screenX = 0.0f, screenY = 0.0f;
      bool havePivot = false, pivotVisible = false;
      const float riseSign = m[4] < 0.0f ? -1.0f : 1.0f;
      out.reserve(s.cards.size() * 6);
      receivers.reserve(s.cards.size() * 6);
      for (const Card& card : s.cards) {
        const float* p = card.pivot;
        if (!cached || !havePivot || p[0] != lastPivotX || p[1] != lastPivotY || p[2] != lastPivotZ) {
          lastPivotX = p[0], lastPivotY = p[1], lastPivotZ = p[2];
          havePivot = true;
          // The actor's point on screen, as CRenderer::Project places it.
          const float depth = m[2] * p[0] + m[5] * p[1] + m[8] * p[2] + m[11];
          pivotVisible = false;
          if (!(depth > 0.0f)) continue;
          const float rhw = view.numerator / depth;
          unitX = rhw * view.scaleX, unitY = rhw * view.scaleY;  // pixels per world unit there
          if (std::fabs(unitX) < 1e-6f || std::fabs(unitY) < 1e-6f) continue;
          screenX = (m[0] * p[0] + m[3] * p[1] + m[6] * p[2] + m[9]) * unitX + view.centerX;
          screenY = (m[1] * p[0] + m[4] * p[1] + m[7] * p[2] + m[10]) * unitY + view.centerY;
          // World y grows downwards: a ground above the actor has the smaller y.
          lastGroundY = height(p[0], p[2], p[1]);
          pivotVisible = true;
        }
        if (!pivotVisible) continue;
        const float groundY = lastGroundY;
        float lastLateral = 0.0f, lastSlope = 0.0f;
        bool haveLateral = false;
        const float base = std::min(p[1], groundY);
        ShadowVertex corner[4];
        ShadowReceiverVertex receiver[4];
        bool receives = true;
        for (int i = 0; i < 4; ++i) {
          const auto& c = card.corner[i];
          const float lateral = (c.x - screenX) / unitX;
          // The card stands upright with the sprite's full height: view y to world y by the sign alone (m[4] is how
          // world y shows in view y). World y grows downwards; what hangs below the actor's point stays on the ground.
          const float rise = std::min((c.y - screenY) / unitY * riseSign, 0.0f);
          const float x = p[0] + acrossX * lateral, z = p[2] + acrossZ * lateral;
          // No steeper than 45 degrees: beside a cliff the card does not climb it.
          if (!haveLateral || lateral != lastLateral) {
            lastSlope = std::clamp(height(x, z, groundY) - groundY, -std::fabs(lateral), std::fabs(lateral));
            lastLateral = lateral;
            haveLateral = true;
          }
          const float slope = lastSlope;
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
        std::vector<ShadowBatch>& batches = casters.movingBatches;
        if (!batches.empty() && batches.back().texture == card.texture) {
          batches.back().count += 6;
        } else {
          batches.push_back({card.texture, first, 6});
        }
        if (receives) {
          const unsigned firstReceiver = static_cast<unsigned>(receivers.size());
          for (int index : order) receivers.push_back(receiver[index]);
          std::vector<ShadowBatch>& receiverBatches = casters.receiverBatches;
          if (!receiverBatches.empty() && receiverBatches.back().texture == card.texture) {
            receiverBatches.back().count += 6;
          } else {
            receiverBatches.push_back({card.texture, firstReceiver, 6});
          }
        }
      }
    }

    template <class T>
    bool SameBytes(const std::vector<T>& a, const std::vector<T>& b) {
      return a.size() == b.size() && (a.empty() || std::memcmp(a.data(), b.data(), a.size() * sizeof(T)) == 0);
    }

    bool SameBatches(const std::vector<ShadowBatch>& a, const std::vector<ShadowBatch>& b) {
      if (a.size() != b.size()) return false;
      for (std::size_t i = 0; i < a.size(); ++i) {
        if (a[i].texture != b[i].texture || a[i].first != b[i].first || a[i].count != b[i].count) return false;
      }
      return true;
    }

    // Verify: builds the frame's casters again without the per-actor reuse and compares them bit for bit.
    void VerifyCards(const GroundGeometry& ground) {
      static ShadowCasters reference;
      static std::uint64_t cards, vertices, mismatches;
      static unsigned logged;
      static std::chrono::steady_clock::time_point lastReport;
      reference.moving.clear();
      reference.movingBatches.clear();
      reference.receivers.clear();
      reference.receiverBatches.clear();
      BuildCards(ground, reference, false);
      const ShadowCasters& built = g_building.frame.casters;
      cards += g_building.frame.cards.size();
      vertices += built.moving.size() + built.receivers.size();
      if (!SameBytes(reference.moving, built.moving) || !SameBytes(reference.receivers, built.receivers) ||
          !SameBatches(reference.movingBatches, built.movingBatches) || !SameBatches(reference.receiverBatches, built.receiverBatches)) {
        ++mismatches;
        if (logged < 20) {
          ++logged;
          g_host->Log("%s: verify: mismatch: original %u casters / %u receivers, new %u / %u", kName,
                      static_cast<unsigned>(reference.moving.size()), static_cast<unsigned>(reference.receivers.size()),
                      static_cast<unsigned>(built.moving.size()), static_cast<unsigned>(built.receivers.size()));
        }
      }
      const auto now = std::chrono::steady_clock::now();
      if (now - lastReport >= std::chrono::seconds(1)) {
        lastReport = now;
        g_host->Log("%s: verify: %llu cards, %llu vertices compared, %llu frames mismatched", kName, cards, vertices, mismatches);
        cards = vertices = mismatches = 0;
      }
    }

    // The game's round shadows: with Shadow Display on and these shadows not drawn in this frame.
    bool GameShadows() {
      return ServiceOptions::Get(TT_LIGHTMAP_ON_OFF) && !(g_building.gathering && !g_building.unavailable);
    }

    // Companion birds lack a native ground shadow. Identify them only while drawing, without enabling the round blot.
    struct MsgEffectHook : CMsgEffect {
      void RenderDetour(int argument) {
        const CRenderObject* previous = g_bird;
        g_bird = m_type == MET_BIRD ? this : nullptr;
        (this->*g_renderEffect)(argument);
        g_bird = previous;
      }
    };

    struct RenderObjectHook : CRenderObject {
      void DrawQuadDetour(const SpriteQuad& quad, const std::uint32_t* palette, int blend, float offsetX, float offsetY, int depthOffset) {
        // Sprite cells only: no additive or custom-blend overlays (auras, flashes, outlines), nothing half faded, and
        // only native shadow casters and companion birds, never particles such as a warp's sparkles.
        const bool cast = g_building.gathering && (blend & (RSF_ADDITIVE | RSF_CUSTOM_BLEND)) == 0 && (quad.color >> 24) >= 0x80 &&
                          this->render.visible != 0 && (this->render.shadowVisible != 0 || this == g_bird);
        const CRenderObject* previous = g_caster;
        g_caster = cast ? this : nullptr;
        (this->*g_drawQuad)(quad, palette, blend, offsetX, offsetY, depthOffset);
        g_caster = previous;
      }

      void DrawShadowDetour(int argument, float scale) {
        if (!GameShadows()) return;
        (this->*g_objectShadow)(argument, scale);
      }
    };

    struct CharacterRenderHook : CCharacterRender {
      RenderPrimitive* DrawShadowDetour(const float* matrix, float scale) const {
        return GameShadows() ? (this->*g_characterShadow)(matrix, scale) : nullptr;
      }
    };

    void Publish(void*) {
      Building& s = g_building;
      PublishedFrame& out = g_published[RenderLayer_PublishIndex() & 1];
      out.inputs.ready = std::exchange(s.frame.ready, false);
      if (!out.inputs.ready) {
        out.fixed.reset();
        out.fixedBatches = nullptr;
        return;
      }
      // Swap with the retired slot to reuse its sprite storage for the next frame.
      out.inputs.cards.swap(s.frame.cards);
      std::swap(out.inputs.casters, s.frame.casters);
      out.inputs.view = s.frame.view;
      if (out.fixed != s.fixed) out.fixed = s.fixed;
      out.fixedBatches = s.fixedBatches;
    }

    bool NeedsShadows(unsigned published, unsigned stage) {
      return stage == RenderLayerStage_Opaque ? g_published[published & 1].inputs.ready : g_drawnIndex == published;
    }

    void Stage(const RenderLayerFrame& frame, RenderLayerStage stage, void*) {
      const PublishedFrame& published = g_published[frame.publishedIndex & 1];
      const FrameInputs& inputs = published.inputs;
      if (stage == RenderLayerStage_Opaque) {
        g_drawnIndex.reset();
        if (!inputs.ready) return;
        const bool drawn = DrawShadows(frame, inputs.view, inputs.casters, *published.fixed, *published.fixedBatches);
        if (drawn) g_drawnIndex = frame.publishedIndex;
        g_unavailable.store(!drawn, std::memory_order_relaxed);
      } else if (g_drawnIndex == frame.publishedIndex) {
        g_drawnIndex.reset();
        DrawSpriteShadows(frame, inputs.view, inputs.casters);
      }
    }

    void Release(reshade::api::device* device, void*) {
      ReleaseShadowEffect(device);
      g_drawnIndex.reset();
      g_unavailable.store(false, std::memory_order_relaxed);
    }

    struct GroundResourceHook : CGndRes {
      void LightmapDetour(int index, unsigned char* decoded) const {
        (this->*g_lightmap)(index, decoded);
        // Maps load on the active renderer; a device that refused the shadows keeps the game's.
        if (!g_unavailable.load(std::memory_order_relaxed) && RenderLayer_Active()) std::memset(decoded, 255, 64);
      }
    };
  }

  void BeginShadowFrame() {
    FrameInputs& s = g_building.frame;
    s.cards.clear();
    s.casters.moving.clear();
    s.casters.movingBatches.clear();
    s.casters.receivers.clear();
    s.casters.receiverBatches.clear();
    s.ready = false;
    g_building.gathering = ServiceOptions::Get(TT_LIGHTMAP_ON_OFF);
    g_building.unavailable = g_unavailable.load(std::memory_order_relaxed);
  }

  void OnShadowSubmit(RenderCommand* command, int flags) {
    const CRenderObject* caster = g_caster;
    if (!caster || command->vertexCount != 4 || !command->texture || (flags & RSF_NO_DEPTH)) return;
    Card card;
    card.texture = command->texture;
    if (!GraphicsCore_GetSpriteContact(card.pivot)) {
      card.pivot[0] = caster->placement.position.x;
      card.pivot[1] = caster->placement.position.y;
      card.pivot[2] = caster->placement.position.z;
    }
    for (int i = 0; i < 4; ++i) {
      const RenderVertex& v = command->vertices[i];
      card.corner[i] = {v.x, v.y, v.z, v.rhw, v.u, v.v};
    }
    g_building.frame.cards.push_back(card);
  }

  namespace {
    // The light is parallel: a visible point is shaded only by what lies on its own ray to the sun, so the depth map
    // needs to hold the visible receivers' footprint across the light and nothing more. The screen's corners are
    // traced onto the ground near the camera target (from a little below it to roofs above it), and the square map is
    // centred on those points' bounds across the light and sized to their widest half (plus the widest penumbra). In
    // steps of 1/8: the map's texel grid changes only when a step is crossed.
    void FitDepthMap(ShadowView& out, const RendererViewport& viewport, const vector3d& target) {
      // view = B p + t (ShadowEffect.h); a world point from a view one is p = B^-1 (view - t).
      const float* m = out.view;
      const double b[3][3] = {{m[0], m[3], m[6]}, {m[1], m[4], m[7]}, {m[2], m[5], m[8]}};
      const double det = b[0][0] * (b[1][1] * b[2][2] - b[1][2] * b[2][1]) - b[0][1] * (b[1][0] * b[2][2] - b[1][2] * b[2][0]) +
                         b[0][2] * (b[1][0] * b[2][1] - b[1][1] * b[2][0]);
      const float* l = out.towardsLight;
      // Light axes as ShadowEffect's Build: right and up across the rays (any orthonormal pair gives the same square
      // up to rotation; a bound in these axes matches the map's).
      const float fx = -l[0], fy = -l[1], fz = -l[2];
      const bool vertical = std::fabs(fy) >= 0.99f;
      const float hx = vertical ? 1.0f : 0.0f, hy = vertical ? 0.0f : 1.0f;
      float rx = hy * fz, ry = -hx * fz, rz = hx * fy - hy * fx;
      const float rl = std::sqrt(rx * rx + ry * ry + rz * rz);
      const float scale = out.numerator * viewport.scaleX, scaleY = out.numerator * viewport.scaleY;
      if (std::fabs(det) < 1e-12 || !(rl > 1e-6f) || std::fabs(scale) < 1e-6f || std::fabs(scaleY) < 1e-6f) {
        out.focus[0] = target.x, out.focus[1] = target.y, out.focus[2] = target.z;
        out.radius = 1600.0f;
        return;
      }
      rx /= rl, ry /= rl, rz /= rl;
      const float ux = fy * rz - fz * ry, uy = fz * rx - fx * rz, uz = fx * ry - fy * rx;
      double inverse[3][3];
      for (int i = 0; i < 3; ++i) {
        for (int j = 0; j < 3; ++j) {
          const int r0 = (j + 1) % 3, r1 = (j + 2) % 3, c0 = (i + 1) % 3, c1 = (i + 2) % 3;
          inverse[i][j] = (b[r0][c0] * b[r1][c1] - b[r0][c1] * b[r1][c0]) / det;
        }
      }
      auto toWorld = [&](const double v[3], double p[3]) {
        for (int i = 0; i < 3; ++i) p[i] = inverse[i][0] * v[0] + inverse[i][1] * v[1] + inverse[i][2] * v[2];
      };
      const double origin[3] = {-m[9], -m[10], -m[11]};
      double eye[3];
      toWorld(origin, eye);
      // y grows downwards: roofs up to 80 units above the target, dips down to 20 below.
      const float planes[2] = {target.y - 80.0f, target.y + 20.0f};
      const float corners[4][2] = {{0.0f, 0.0f},
                                   {static_cast<float>(viewport.width), 0.0f},
                                   {0.0f, static_cast<float>(viewport.height)},
                                   {static_cast<float>(viewport.width), static_cast<float>(viewport.height)}};
      float minU = 1e30f, maxU = -1e30f, minV = 1e30f, maxV = -1e30f;
      for (const auto& corner : corners) {
        const double v[3] = {(corner[0] - viewport.centerX) / scale, (corner[1] - viewport.centerY) / scaleY, 1.0};
        double direction[3];
        toWorld(v, direction);
        for (const float plane : planes) {
          // A ray that runs level or away from the plane (towards the horizon) is cut off 2000 units out.
          double t = 2000.0 / std::sqrt(direction[0] * direction[0] + direction[1] * direction[1] + direction[2] * direction[2]);
          if (std::fabs(direction[1]) > 1e-9) {
            const double hit = (plane - eye[1]) / direction[1];
            if (hit > 0.0) t = std::min(t, hit);
          }
          const float p[3] = {static_cast<float>(eye[0] + t * direction[0]), static_cast<float>(eye[1] + t * direction[1]),
                              static_cast<float>(eye[2] + t * direction[2])};
          const float u = p[0] * rx + p[1] * ry + p[2] * rz, w = p[0] * ux + p[1] * uy + p[2] * uz;
          minU = std::min(minU, u), maxU = std::max(maxU, u);
          minV = std::min(minV, w), maxV = std::max(maxV, w);
        }
      }
      // The centre across the light, on the plane through the target along it.
      const float cu = 0.5f * (minU + maxU), cv = 0.5f * (minV + maxV);
      const float tu = target.x * rx + target.y * ry + target.z * rz, tv = target.x * ux + target.y * uy + target.z * uz;
      out.focus[0] = target.x + (cu - tu) * rx + (cv - tv) * ux;
      out.focus[1] = target.y + (cu - tu) * ry + (cv - tv) * uy;
      out.focus[2] = target.z + (cu - tu) * rz + (cv - tv) * uz;
      const float wanted = std::clamp(0.5f * std::max(maxU - minU, maxV - minV) + 6.0f, 100.0f, 1600.0f);
      constexpr float kStep = 1.125f;
      out.radius = 100.0f * std::pow(kStep, std::ceil(std::log(wanted / 100.0f) / std::log(kStep)));
    }
  }

  void FinishShadowFrame(const CView& view, const float towards[3], float strength) {
    Building& s = g_building;
    if (!s.gathering) return;
    s.gathering = false;
    CWorld* world = view.scene;
    if (!world || !world->ground || !g_renderer) return;
    if (s.ground != world->ground) ResetWorld(world->ground);
    const GroundGeometry& ground = *world->ground;
    const bool addTerrain = !s.terrainBuilt && ground.width > 0 && ground.cells.size() == static_cast<std::size_t>(ground.width) * ground.height;
    // Models load on a worker thread; the game publishes them in order (CWorld::OnProcess), and only those are safe.
    const int published = std::min(world->published, static_cast<int>(world->models.size()));
    if (!s.fixed || addTerrain || s.built < published) {
      // A preceding frame may still be drawing the old revision. Clone only to extend geometry it shares.
      if (!s.fixed) {
        s.fixed = std::make_shared<ShadowGeometry>();
      } else if (s.fixed.use_count() > 1) {
        auto next = std::make_shared<ShadowGeometry>();
        const auto& old = s.fixed->vertices;
        // Leave the usual growth room so the first append does not copy the same vertices again.
        next->vertices.reserve(std::min(kMaxFixedVertices, std::max(old.capacity(), old.size() + old.size() / 2)));
        next->vertices.assign(old.begin(), old.end());
        s.fixed = std::move(next);
      }
      if (addTerrain) {
        AddTerrain(ground);
        s.terrainBuilt = true;
        if (s.full) g_host->Log("%s: this map has more ground than the shadows hold; part of it casts none", kName);
      }
      const bool wasFull = s.full;
      for (; s.built < published; ++s.built) {
        if (C3dActor* model = world->models[s.built]) AddModel(*model);
      }
      if (s.full && !wasFull) g_host->Log("%s: this map has more model geometry than the shadows hold; some models cast none", kName);
      s.fixed->revision = ++s.geometryRevision;
    }

    ShadowView& out = s.frame.view;
    // Panel edits fade in over about half a second instead of jumping.
    static gamecontrol::Eased opacity, softness, radius, contact;
    const ULONGLONG now = GetTickCount64();
    out.normalRadius = s.smoothTerrain ? ground.cellSize * radius.Step(g_radius, now, 0.18f) : 0.0f;
    std::copy_n(view.frame.view.values, 12, out.view);
    const RendererViewport& viewport = g_renderer->viewport;
    out.scaleX = viewport.scaleX;
    out.scaleY = viewport.scaleY;
    out.centerX = static_cast<float>(viewport.centerX);
    out.centerY = static_cast<float>(viewport.centerY);
    out.numerator = g_projectionDepthNumerator;
    out.offset = g_projectionDepthOffset;
    // The light comes from the time of day's sun or moon (Sun.h), or the map's own light without it: g_worldLightDirection
    // is the way that light travels (GroundGeometry::Build). y grows downwards, so a light above the map has a
    // negative y towards it. Kept high enough that shadows stay finite: at most about 1.8 times as long as what casts
    // them under the moving sun, and a level map light is given a sun 20 degrees up.
    std::copy_n(towards, 3, out.towardsLight);
    const vector3d& target = view.camera.target;
    FitDepthMap(out, viewport, target);
    // The setting's 75% default draws what 50% used to: darkness scales by 2/3.
    out.opacity = opacity.Step(g_opacity * (2.0f / 3.0f), now, 0.18f) * strength;
    out.contact = contact.Step(g_contact, now, 0.18f);
    // Capture the same sky as the light direction, before the render thread consumes the frame.
    // The neutral map sky keeps the original cool fill. Subtract the direct light's tint so
    // warm sunlight leaves cooler shade, even as the horizon itself turns orange.
    const DayLook& look = GraphicsCore_SkyLook();
    constexpr float base[] = {0.26f, 0.30f, 0.42f};
    constexpr float neutral[] = {0.62f, 0.78f, 0.95f};
    constexpr float sun[] = {1.0f, 0.95f, 0.85f};
    for (int i = 0; i < 3; ++i) {
      out.shade[i] = base[i] + 0.18f * (look.sky[i] - neutral[i]) - 0.28f * (look.sun[i] - sun[i]);
    }
    out.softness = softness.Step(g_softness, now, 0.18f);

    if (!s.fixedBatches || s.selectedGeometry != s.fixed->revision || s.batchesTarget[0] != out.focus[0] || s.batchesTarget[1] != out.focus[2] ||
        s.batchesRadius != out.radius) {
      s.selectedGeometry = s.fixed->revision;
      s.batchesTarget[0] = out.focus[0], s.batchesTarget[1] = out.focus[2];
      s.batchesRadius = out.radius;
      auto& fixed = *std::find_if(std::begin(g_fixedBatchBuffers), std::end(g_fixedBatchBuffers), [](const auto& buffer) {
        return &buffer != g_published[0].fixedBatches && &buffer != g_published[1].fixedBatches;
      });
      s.fixedBatches = &fixed;
      // A model up to one radius outside the area still reaches into it with its shadow.
      fixed.clear();
      for (const ModelRange& model : s.models) {
        const float dx = model.x - out.focus[0], dz = model.z - out.focus[2], reach = 2.0f * out.radius + model.radius;
        if (dx * dx + dz * dz > reach * reach) continue;
        fixed.insert(fixed.end(), s.batches.begin() + model.first, s.batches.begin() + model.first + model.count);
      }
      // The depth map keeps the nearest caster whatever the order: drawn grouped by texture, a texture is bound once
      // per frame instead of at every change between models, and batches that touch in the buffer merge into one draw.
      std::sort(fixed.begin(), fixed.end(), [](const ShadowBatch& a, const ShadowBatch& b) {
        return a.texture != b.texture ? std::less<const void*>()(a.texture, b.texture) : a.first < b.first;
      });
      std::size_t merged = 0;
      for (std::size_t i = 0; i < fixed.size(); ++i) {
        if (merged > 0 && fixed[merged - 1].texture == fixed[i].texture && fixed[merged - 1].first + fixed[merged - 1].count == fixed[i].first) {
          fixed[merged - 1].count += fixed[i].count;
        } else {
          fixed[merged++] = fixed[i];
        }
      }
      fixed.resize(merged);
    }
    const bool optimized = OptimizeSwitch_Enabled();
    BuildCards(ground, s.frame.casters, optimized);
    if (g_verify && optimized) VerifyCards(ground);
    s.frame.ready = true;
    RenderLayer_RequestDepth();
  }

  void ForgetShadowWorld() {
    ResetWorld(nullptr);
    g_building.frame.ready = false;
  }

  bool InstallShadows(const RoHostApi* host) {
    PrepareShadowEffect();
    RenderLayer_SetStageDemand(&Stage, &NeedsShadows);
    return ro::Hook(host, &CGndRes::Lightmap, &GroundResourceHook::LightmapDetour, g_lightmap, kName) &&
           ro::HookVirtual<&CMsgEffect::Render>(host, &MsgEffectHook::RenderDetour, g_renderEffect, kName) &&
           ro::Hook(host, &CRenderObject::DrawQuad, &RenderObjectHook::DrawQuadDetour, g_drawQuad, kName) &&
           ro::Hook(host, &CRenderObject::DrawShadow, &RenderObjectHook::DrawShadowDetour, g_objectShadow, kName) &&
           ro::Hook(host, &CCharacterRender::DrawShadow, &CharacterRenderHook::DrawShadowDetour, g_characterShadow, kName) &&
           RenderLayer_AddPublishCallback(&Publish, nullptr) && RenderLayer_AddStageCallback(&Stage, nullptr) &&
           RenderLayer_AddReleaseCallback(&Release, nullptr);
  }
}
