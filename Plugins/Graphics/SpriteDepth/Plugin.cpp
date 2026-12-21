// DrawQuad scopes GraphicsCore's world submission to an upright actor. BuildSpriteQuad covers
// characters built as draw lists instead. Change only projected Z: the native alpha test owns
// the silhouette and the original RHW still orders equipment and controls texture interpolation.
#include "RoPlugin.h"
#include "GraphicsCoreApi.h"
#include "Client/Mode/CGameMode.h"
#include "Client/Mode/ModeMgr.h"
#include "Contents/Actors/CharacterRender.h"
#include "Contents/Camera/Camera.h"
#include "Contents/Actors/Pc.h"
#include "Contents/Sprites/SpriteLayerDrawing.h"
#include "Render/Primitives/RenderQueues.h"
#include "Render/Primitives/SpriteQuad.h"
#include "Render/Projection/RenderProjection.h"
#include "Render/Renderer.h"
#include "Contents/Ground/GroundGeometry.h"
#include "Contents/World/World.h"
#include "Resource/Sprites/ActionResource.h"
#include "Resource/Sprites/SpriteResource.h"
#include "../SmoothTerrain/SmoothTerrainApi.h"
#include <algorithm>
#include <cmath>

namespace {
  constexpr char kName[] = "SpriteDepth";
  decltype(&CRenderObject::DrawQuad) drawQuad;
  decltype(&CCharacterRender::BuildSpriteQuad) buildQuad;
  decltype(&SpriteLayerRenderer::Render) renderLayers;
  const SpriteLayerRenderer* activeLayers;
  decltype(&CRenderObject::DrawSprite) drawSprite;
  decltype(&CRenderObject::PrepareSprite) prepareSprite;
  struct Animation {
    const CRenderObject* actor;
    float bottom;
    int order;
  } animation;
  struct Cell {
    const CRenderObject* actor;
    int layer;
  } current;

  // Eight steps of a 24-bit depth buffer separate coplanar layers even after raster interpolation.
  constexpr float kLayer = 8.0f / 16777216.0f;

  // Sample the strip's actual two triangles, including SmoothTerrain subdivisions.
  float Surface(const GroundGeometry& ground, float x, float z, float fallback) {
    const float u = x / ground.cellSize + ground.width / 2, v = z / ground.cellSize + ground.height / 2;
    if (u < 0 || v < 0 || u >= ground.width || v >= ground.height) return fallback;
    const int col = int(u), row = int(v);
    const auto* top = ground.cells[row * ground.width + col].top;
    if (!top) return fallback;
    float a = u - col, b = v - row;
    if (const auto* patch = TerrainFor(top)) {
      a *= patch->divisions;
      b *= patch->divisions;
      top = &patch->parts[int(b) * patch->divisions + int(a)];
      a -= int(a);
      b -= int(b);
    }
    const auto& p = top->vertices;
    const float y1 = p[1].position[1], y2 = p[2].position[1];
    if (a + b <= 1) return (1 - a - b) * p[0].position[1] + a * y1 + b * y2;
    return (a + b - 1) * p[3].position[1] + (1 - b) * y1 + (1 - a) * y2;
  }

  void Project(CRenderer& renderer, RenderCommand& command, const vector3d& feet, float bottom, float bias, bool submit) {
    const auto* mode = g_modeMgr.GetGameMode();
    if (!mode || !mode->camera) return;
    const float* m = mode->camera->frame.view.values;
    const float y = feet.x * m[1] + feet.y * m[4] + feet.z * m[7] + m[10];
    const float z = feet.x * m[2] + feet.y * m[5] + feet.z * m[8] + m[11];
    // In view space the card spans camera-right and world vertical. Its plane is
    // m[4] Z - m[5] Y = d. Substitute screen Y/Z: reciprocal Z is affine in screen Y.
    const auto& vp = renderer.viewport;
    if (z <= g_projectionDepthOffset) return;
    float d = m[4] * z - m[5] * y;
    // Follow the lower-edge ray to the local terrain. Limit the search to the
    // footprint so a distant cliff cannot pull the actor away from its cell.
    const float ray = std::max((bottom - vp.clipCenterY) / vp.scaleY, y / z);
    const float vertical = m[4] * ray + m[5];
    if (vertical > 0.0f) {
      const auto& eye = mode->camera->frame.eye;
      const float lateral = (feet.x * m[0] + feet.y * m[3] + feet.z * m[6] + m[9]) / z;
      const float dx = m[0] * lateral + m[1] * ray + m[2], dz = m[6] * lateral + m[7] * ray + m[8];
      float depth = (feet.y - eye.y) / vertical;
      const auto* ground = mode->scene ? mode->scene->ground : nullptr;
      if (ground && ground->cellSize > 0 && !ground->cells.empty()) {
        const float span = ground->cellSize + std::abs(z - depth);
        float lo = z - span, hi = z + span;
        for (int i = 0; i < 10; ++i) {
          // Y increases downwards. GND can be the riverbed under a walkable
          // model. Never move the contact ray past the actor's support plane.
          const float h = std::min(feet.y, Surface(*ground, eye.x + dx * depth, eye.z + dz * depth, feet.y));
          const float error = eye.y + vertical * depth - h;
          if (std::abs(error) < 0.001f) break;
          if (error > 0) hi = depth; else lo = depth;
          depth = (lo + hi) * 0.5f;
        }
      }
      if (depth > g_projectionDepthOffset) {
        d = depth * (m[4] - m[5] * ray);
        if (submit) enhanced::GraphicsCore_SetSpriteContact(eye.x + dx * depth, eye.y + vertical * depth, eye.z + dz * depth);
      }
    }
    if (std::abs(d) < g_projectionDepthOffset) return;
    const float scale = 1.0067114f * g_projectionDepthOffset / d;
    const float base = (1.0067114f - scale * m[4]) * g_projectionDepthNumerator - bias;
    const float slope = scale * m[5] / vp.scaleY;
    const float center = static_cast<float>(vp.centerY) + 0.5f;
    for (int i = 0; i < 4; ++i) {
      auto& v = command.vertices[i];
      v.z = base + (v.y - center) * slope;
    }
  }

  void Submit(CRenderer& renderer, RenderCommand* command, int flags) {
    if (!current.actor || (flags & (RSF_TOPMOST | RSF_NO_DEPTH | RSF_ADDITIVE))) return;
    // GetLayerBlend can send the weapon through RSF_CUSTOM_BLEND during an attack.
    // Keep that layer on the body plane, but don't project unrelated effect quads.
    if ((flags & RSF_CUSTOM_BLEND) && (!activeLayers || activeLayers->pc != current.actor)) return;
    // DrawQueuedLayers supplies the direction-dependent priority. Use a stable
    // per-object tie-break as well: actors on the same row can share a plane.
    const auto& actor = *current.actor;
    const float tie = static_cast<float>(actor.identity % 61);
    float bottom = command->vertices[2].y - 0.5f;
    const bool queued = activeLayers && activeLayers->pc == &actor && activeLayers->bounds.bottom > activeLayers->bounds.top;
    if (queued) bottom = activeLayers->bounds.bottom;
    const bool animated = animation.actor == &actor && animation.order >= 0;
    if (animated) bottom = animation.bottom;
    const int order = animated ? animation.order : current.layer;
    // DrawQuad adds 1e-6 to reciprocal depth per queued layer before RhwToDepth.
    // Keep that separation even when the weapon and body enter different queues.
    const float step = queued ? 1.0067114f * g_projectionDepthOffset * 1e-6f : kLayer;
    Project(renderer, *command, actor.placement.position, bottom, order * step + tie * kLayer, true);
  }

  struct Layers : SpriteLayerRenderer {
    void DrawLayers(const float* matrix, int blend, char variant) {
      const auto* previous = activeLayers;
      activeLayers = this;
      (this->*renderLayers)(matrix, blend, variant);
      activeLayers = previous;
    }
  };

  struct Actor : CRenderObject {
    void Sprite(int matrix, bool seasonal, float offset) {
      const auto previous = animation;
      animation = {!seasonal && render.shadowVisible && !render.flatDepth && !render.isLieOnGround ? this : nullptr, 0, -1};
      (this->*drawSprite)(matrix, seasonal, offset);
      animation = previous;
    }

    bool Prepare(int index, int layer, float scale, const SpriteFrameCell& cell, float x, float y, const float* pos,
                 float shift, float* bottom, float* top, const SpriteRleImage* image, SpriteQuad* quad, tagRECT* box,
                 std::uint32_t* color, int ox, int oy, bool behind) {
      const bool drawn = (this->*prepareSprite)(index, layer, scale, cell, x, y, pos, shift, bottom, top, image, quad, box, color, ox, oy, behind);
      if (!drawn || animation.actor != this) return drawn;
      // DrawSprite submits every part with depthOffset zero. PrepareSprite still
      // has the ACT order and the actual scale, including monster size effects.
      if (animation.order < 0) {
        animation.bottom = quad->bottom;
        const auto& frame = render.action->Frame(render.previousAnimation, render.curMotion);
        for (int i = index + 1; i < frame.cellCount; ++i) {
          const auto& part = frame.Cell(i);
          if (part.image < 0) continue;
          const auto* img = render.sprite->images[part.imageType][part.image];
          const float edge = (part.y + (img->doubleHeight + 1) * img->height) * scale * part.scaleY * render.scale;
          animation.bottom = std::max(animation.bottom, y + edge + 1.0f);
        }
      }
      animation.order = layer;
      return drawn;
    }

    void Draw(const SpriteQuad& quad, const std::uint32_t* palette, int blend, float dx, float dy, int layer) {
      const Cell previous = current;
      current = {render.shadowVisible && !render.flatDepth && !render.isLieOnGround ? this : nullptr, layer};
      (this->*drawQuad)(quad, palette, blend, dx, dy, layer);
      current = previous;
    }
  };

  struct Character : CCharacterRender {
    RenderPrimitive* Build(const SpriteQuad& quad, const std::uint32_t* palette, int blend, float dx, float dy) const {
      auto* primitive = (this->*buildQuad)(quad, palette, blend, dx, dy);
      if (primitive && blend != 5 && enhanced::GraphicsCore_InWorldRender()) {
        // Draw lists encode priority in RHW instead of passing a layer index.
        // Subtract the unlayered projection so the old billboard tilt isn't restored.
        const float z = 1.0f / renderBounds.offset;
        const float residual = quad.bottomRhw - 1.0f / (z + (quad.bottom - screenY) * g_tangent);
        Project(*g_renderer, *primitive, position, renderBounds.bottom, residual * (kLayer / 0.000001f), false);
      }
      return primitive;
    }
  };
}

RO_PLUGIN_EXPORT bool RoPlugin_Init(const RoHostApi* host) {
  return ro::Hook(host, &SpriteLayerRenderer::Render, &Layers::DrawLayers, renderLayers, kName) &&
         ro::Hook(host, &CRenderObject::DrawSprite, &Actor::Sprite, drawSprite, kName) &&
         ro::HookVirtual<&CRenderObject::PrepareSprite>(host, &Actor::Prepare, prepareSprite, kName) &&
         ro::Hook(host, &CRenderObject::DrawQuad, &Actor::Draw, drawQuad, kName) &&
         ro::Hook(host, &CCharacterRender::BuildSpriteQuad, &Character::Build, buildQuad, kName) &&
         enhanced::GraphicsCore_RegisterSpriteDepth(Submit);
}
