// Brightness: SpriteLayerRenderer::QueueQuad identifies the visible weapon, and Render submits one ribbon
// at its final layer depth, advancing with the actor's attack frames. ElementalTint: ApplyStatusChange tracks
// remote endows; the local player's live status list also covers enchantments restored on map entry.
#include "RoPlugin.h"
#include "GraphicsCoreApi.h"

#include "Client/Mode/CGameMode.h"
#include "Client/Session/Session.h"
#include "Contents/Actors/ActorEnums.h"
#include "Contents/Actors/Pc.h"
#include "Contents/Effects/Core/EffectTypes.h"
#include "Contents/Skills/ClientSkills.h"
#include "Contents/Sprites/SpriteLayerDrawing.h"
#include "Contents/Sprites/SpriteLayerOrder.h"
#include "Contents/World/World.h"
#include "Render/Primitives/RenderQueues.h"
#include "Render/Primitives/TextureQuad.h"
#include "Render/Renderer.h"

#include <windows.h>
#include <timeapi.h>
#include <algorithm>
#include <cmath>
#include <cstdint>
#include <iterator>
#include <unordered_map>

namespace {
  constexpr const char* kName = "WeaponTrails";
  constexpr enhanced::SettingInfo kSettings[] = {
    {"Brightness", "Weapon trail brightness", enhanced::Kind::Amount, 1.0f, 0.05f, nullptr, 0},
    {"ElementalTint", "Elemental weapon colours", enhanced::Kind::Toggle, 0, 0, nullptr, 0},
  };
  float g_brightness;
  bool g_tint;
  decltype(&SpriteLayerRenderer::QueueQuad) g_queue;
  decltype(&SpriteLayerRenderer::Render) g_render;
  decltype(&CGameMode::ApplyStatusChange) g_status;

  struct Endow {
    std::uint64_t identity;
    int status;
    std::uint32_t color;
  };
  std::unordered_map<std::uint32_t, Endow> g_endows;

  constexpr std::uint32_t kSilver = 0xC6E5FF;
  std::uint32_t Color(int status) {
    switch (status) {
    case EFST_ATTACK_PROPERTY_NOTHING: return kSilver;
    case EFST_ATTACK_PROPERTY_WATER: case EFST_PROPERTYWATER: return 0x439DFF;
    case EFST_ATTACK_PROPERTY_GROUND: case EFST_PROPERTYGROUND: return 0xE2A04C;
    case EFST_ATTACK_PROPERTY_FIRE: case EFST_PROPERTYFIRE: return 0xFF5520;
    case EFST_ATTACK_PROPERTY_WIND: case EFST_PROPERTYWIND: return 0x54FFBB;
    case EFST_ATTACK_PROPERTY_POISON: case EFST_ENCHANTPOISON: return 0xA8EF36;
    case EFST_ATTACK_PROPERTY_SAINT: case EFST_ASPERSIO: return 0xFFDF76;
    case EFST_ATTACK_PROPERTY_DARKNESS: case EFST_PROPERTYDARK: return 0xAC46FF;
    case EFST_ATTACK_PROPERTY_TELEKINESIS: case EFST_PROPERTYTELEKINESIS: return 0xFC9AE7;
    case EFST_ATTACK_PROPERTY_UNDEAD: return 0xCE356B;
    default: return 0;
    }
  }

  struct StatusHook : CGameMode {
    void StatusDetour(std::uint32_t aid, unsigned char on, int type, std::uint32_t remaining, int value1,
                      int value2, int value3, unsigned char flag, std::uint32_t total) {
      (this->*g_status)(aid, on, type, remaining, value1, value2, value3, flag, total);
      if (aid == g_session.m_aid) return;
      if (type == EFST_WEAPONPROPERTY) {
        if (value1 < 0 || value1 > EFST_ATTACK_PROPERTY_UNDEAD - EFST_ATTACK_PROPERTY_NOTHING) return;
        type = EFST_ATTACK_PROPERTY_NOTHING + value1;
      }
      const auto color = Color(type);
      if (!color) return;
      if (on) {
        if (const auto* actor = scene->GetGameActorByAID(aid)) g_endows[aid] = {actor->identity, type, color};
      } else {
        const auto it = g_endows.find(aid);
        if (it != g_endows.end() && it->second.status == type) g_endows.erase(it);
      }
    }
  };

  std::uint32_t Tint(const CPc& pc) {
    if (!g_tint) return kSilver;
    if (pc.render.accountId == g_session.m_aid) {
      for (auto it = g_activeSkillEffects.rbegin(); it != g_activeSkillEffects.rend(); ++it) {
        if (const auto color = Color(it->id)) return color;
      }
    } else {
      const auto it = g_endows.find(pc.render.accountId);
      if (it != g_endows.end() && it->second.identity == pc.identity) return it->second.color;
    }
    return kSilver;
  }

  // Use the animation clock only within the frame actually drawn. Scripted sequences can skip or hold frames.
  float Phase(const RenderObjectState& r) {
    const int count = static_cast<int>(r.action->FrameCount(r.previousAnimation));
    float fraction = 0.5f;
    if (r.speed > 0 && !r.animationSequenceActive && !r.timedSequenceActive && !r.frameSequenceActive) {
      const float frame = static_cast<float>(double(timeGetTime() - r.motionStartTime) / 24.0) / r.speed;
      const int whole = static_cast<int>(frame);
      if (whole % count == r.curMotion) fraction = frame - whole;
    }
    return (r.curMotion + fraction) / count;
  }

  // Three concentric rows: a bright cutting edge feathered to black on both sides. The additive queue uses
  // ONE/ONE, so the fade belongs in RGB. The renderer owns the vertices until the queue is drained.
  constexpr int kSegments = 16;
  std::uint16_t g_indices[kSegments * 12];
  void BuildIndices() {
    auto* out = g_indices;
    for (int i = 0; i < kSegments; ++i) {
      for (int j = 0; j < 2; ++j) {
        const int base = 3 * i + j;
        for (int offset : {0, 1, 3, 3, 1, 4}) *out++ = static_cast<std::uint16_t>(base + offset);
      }
    }
  }

  void DrawArc(const SpriteLayerRenderer& layers, const SpriteQuad& weapon, int depth) {
    const auto& r = layers.pc->render;
    const float phase = Phase(r);
    if (phase <= 0.08f || phase >= 1.0f) return;
    const float power = g_brightness * (weapon.color >> 24) / 255.0f *
                        (std::min)({1.0f, (phase - 0.08f) * 5.0f, (1.0f - phase) * 4.0f});
    if (power < 0.005f) return;

    const float scale = layers.distanceScale * r.scale;
    const float width = weapon.right - weapon.left, height = weapon.bottom - weapon.top;
    const float reach = 0.5f * std::sqrt(width * width + height * height);
    if (reach < 1.0f || scale <= 0.0f) return;
    // The arm pivot is below the head. Follow the projected weapon centre, extending to the outer half of
    // its image. The directional sweep fills in the travel between individually painted attack poses.
    const float pivotX = layers.x, pivotY = layers.y - 27.0f * scale;
    const float dx = (weapon.left + weapon.right) * 0.5f - pivotX;
    const float dy = (weapon.top + weapon.bottom) * 0.5f - pivotY;
    const float radius = std::sqrt(dx * dx + dy * dy) + reach * 0.85f;
    const int direction = r.previousAnimation - r.animation;
    const float sign = ((direction > SPRITE_DIR_UP) != (r.animation == SPRITE_ACTION_ATTACK2)) ? -1.0f : 1.0f;
    const float facing = 1.57079633f + direction * 0.78539816f;
    const float sweep = facing + sign * (phase - 0.54f) * 2.6f;
    const float lead = std::atan2(dy + std::sin(sweep) * reach, dx + std::cos(sweep) * reach);
    const float span = (std::min)(1.75f, (phase - 0.08f) * 4.0f);
    const float thickness = (std::min)(radius * 0.38f, 13.0f * scale);
    const float flip = g_session.IsScreenShakeActive() ? -1.0f : 1.0f;
    const auto color = Tint(*layers.pc);
    auto* command = g_renderer->AcquireCommand();
    command->vertexCount = 3 * (kSegments + 1);
    command->vertices = g_renderer->vertices.Acquire(command->vertexCount);
    command->indices = g_indices;
    command->indexCount = std::size(g_indices);
    command->depthFlags = 0;
    for (int i = 0; i <= kSegments; ++i) {
      const float t = float(i) / kSegments;
      const float angle = lead - sign * span * (1.0f - t);
      const float x = std::cos(angle), y = std::sin(angle);
      const float taper = 4.0f * t * (1.0f - t);
      const float light = power * taper * t * 1.6f;
      const auto channel = [light](unsigned c) { return static_cast<unsigned>((c & 255) * light); };
      const auto rgb = (channel(color >> 16) << 16) | (channel(color >> 8) << 8) | channel(color);
      for (int j = 0; j < 3; ++j) {
        // Reverse the rows on a reverse swing to preserve triangle winding.
        const int row = sign > 0 ? j : 2 - j;
        const float distance = radius + thickness * taper * (row == 0 ? -1.0f : row == 1 ? 0.0f : 0.28f);
        auto& v = command->vertices[i * 3 + j];
        const float screenY = pivotY + y * distance;
        v.x = layers.x + flip * x * distance + 0.5f;
        v.y = layers.y + flip * (screenY - layers.y) + 0.5f;
        v.rhw = layers.depthScale * screenY + layers.depthBias + depth * 0.000001f;
        v.z = RhwToDepth(v.rhw);
        v.diffuse = 0xFF000000u | (row == 1 ? rgb : 0);
      }
    }
    g_renderer->Submit(command, RSF_ALPHA | RSF_ADDITIVE);
  }

  struct Capture {
    const SpriteLayerRenderer* owner;
    const SpriteQuad* weapon;
    float area;
  };
  Capture* g_capture;

  struct LayerHook : SpriteLayerRenderer {
    void QueueDetour(int layer, const SpriteQuad* quad, const std::uint32_t* palette, int blend) {
      if (!g_capture || g_capture->owner != this || layer != SPRITE_LAYER_WEAPON) {
        (this->*g_queue)(layer, quad, palette, blend);
        return;
      }
      const auto before = quads.size();
      (this->*g_queue)(layer, quad, palette, blend);
      if (quads.size() == before) return;  // priority script rejected the layer
      const float area = std::abs((quad->right - quad->left) * (quad->bottom - quad->top));
      if (area <= g_capture->area) return;
      for (const auto& entry : quads) {
        const auto& q = entry.second.quad;
        if (q.image == quad->image && q.left == quad->left && q.top == quad->top) {
          g_capture->weapon = &q;
          g_capture->area = area;
          break;
        }
      }
    }

    void RenderDetour(const float* matrix, int blend, char variant) {
      if (!g_brightness || !pc || (pc->render.animation != SPRITE_ACTION_ATTACK && pc->render.animation != SPRITE_ACTION_ATTACK2) ||
          pc->render.isMotionFinished || pc->render.isMotionFreezed || !pc->render.action || !enhanced::GraphicsCore_InWorldRender()) {
        (this->*g_render)(matrix, blend, variant);
        return;
      }
      Capture capture{this};
      auto* previous = g_capture;
      g_capture = &capture;
      (this->*g_render)(matrix, blend, variant);
      g_capture = previous;
      if (!capture.weapon) return;
      int depth = 0;
      for (const auto& entry : quads) {
        if (&entry.second.quad == capture.weapon) {
          DrawArc(*this, entry.second.quad, depth);
          break;
        }
        ++depth;
      }
    }
  };
}

RO_PLUGIN_EXPORT const wchar_t* GameControl_PageV1() { return L"Character effects"; }

RO_PLUGIN_EXPORT bool RoPlugin_Init(const RoHostApi* host) {
  BuildIndices();
  return enhanced::GraphicsCore_RegisterSettings(kName, kSettings, std::size(kSettings), [](int index, float value) {
           if (index == 0) g_brightness = value;
           else g_tint = value != 0;
         }) && enhanced::GraphicsCore_RegisterCleanup([] { g_endows.clear(); }) &&
         ro::Hook(host, &CGameMode::ApplyStatusChange, &StatusHook::StatusDetour, g_status, kName) &&
         ro::Hook(host, &SpriteLayerRenderer::QueueQuad, &LayerHook::QueueDetour, g_queue, kName) &&
         ro::Hook(host, &SpriteLayerRenderer::Render, &LayerHook::RenderDetour, g_render, kName);
}
