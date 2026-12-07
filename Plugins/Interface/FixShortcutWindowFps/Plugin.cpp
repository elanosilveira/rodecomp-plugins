// The shortcut bar repainted itself on every frame: UIShortCutWnd::OnProcess ends with Invalidate(), so every frame
// UIShortCutWnd::Paint redrew each icon and outlined number and the window's texture was uploaded again
// (CDCBitmap::UpdateCache), whether or not anything had changed.
//
// Paint does two things, and only one of them is per frame:
// - it draws the bar onto the window's surface: frames, the highlighted slot, icons, levels and item counts;
// - it queues this frame's cooldown overlays (CooldownOwner::Draw), which UIWindowMgr::DrawWindows submits right
//   after drawing the window, and drops the timers that ran out.
//
// So:
// - UIShortCutWnd::OnProcess: after the original, the window is made clean again when it was clean before the call
//   (nothing else invalidated it this frame) and everything Paint reads to draw the surface is as it was at the last
//   paint. That is compared as a hash (Signature): the surface, rows, item bar, highlighted slot and its colour, each
//   slot's content, the skill behind a skill slot (CSession::LookupSkill, as Paint) and the inventory an item slot
//   takes its icon, count and grade from. The game shows an item count going down only because it repaints every
//   frame: no invalidation comes with it, so the comparison is what keeps the bar right.
// - UIShortCutWnd::Paint: the original, then the signature of what it drew.
// - UIWindow::FlushPrimitives, which DrawWindows calls for each window between drawing it and submitting the
//   cooldown overlays: for the shortcut window, on a frame Paint did not run, the cooldown part of Paint runs on its
//   own (the rodecomp body, ShortcutPainting.cpp).
// Any other invalidation is a repaint as before, which includes the one UIWindowMgr::ProcessMouse makes every frame
// while the pointer is over the bar. The second bar (UIQuickSlotWnd) is not changed.
#include "RoPlugin.h"

#include "Client/Session/Session.h"
#include "Contents/Items/ItemId.h"
#include "Contents/Items/ItemInfo.h"
#include "Contents/Skills/ClientSkills.h"
#include "Contents/Skills/PlayerSkillBundle.h"
#include "Contents/Skin/SkinMgr.h"
#include "Contents/UserData/NormalItemSlots.h"
#include "Resource/Bitmap/SkinPalette.h"
#include "UI/Cooldowns/CooldownOwner.h"
#include "UI/Shortcuts/ShortcutCooldowns.h"
#include "UI/Shortcuts/ShortcutGrid.h"
#include "UI/Shortcuts/UIShortCutWnd.h"
#include "UI/Window/UIWindow.h"
#include "UI/Window/UIWindowMgr.h"

#include <algorithm>
#include <cstdint>
#include <string>

namespace {
  constexpr const char* kName = "FixShortcutWindowFps";

  const UIShortCutWnd* g_painted;  // the window the signature is of
  std::uint64_t g_signature;
  bool g_cooldownsDrawn;           // Paint ran since the last FlushPrimitives of the window

  void (UIShortCutWnd::*g_onProcess)();
  void (UIShortCutWnd::*g_paint)();
  void (UIWindow::*g_flushPrimitives)();

  struct Hash {
    std::uint64_t value = 14695981039346656037ull;
    void Add(std::uint32_t word) {
      this->value = (this->value ^ word) * 1099511628211ull;
    }
  };

  struct ShortcutHook : UIShortCutWnd {
    // What Paint draws on the surface, as a number: equal signatures, equal picture.
    std::uint64_t Signature() {
      Hash hash;
      const ShortcutGrid& grid = this->m_grid;
      const bool itemBar = g_session.ItemSlotActive();
      hash.Add(static_cast<std::uint32_t>(reinterpret_cast<std::uintptr_t>(this->geometry.surface)));
      hash.Add(static_cast<std::uint32_t>(grid.rows));
      hash.Add(itemBar);
      if (grid.row != -1 && grid.hovered != -1) {
        hash.Add(static_cast<std::uint32_t>(grid.hovered));
        hash.Add(g_session.m_hotkeyPage);
        const SkinPaletteCell cell{2, 2};
        hash.Add(g_skinInfo.PaletteColor(cell, g_skinInfo.Selected()));
      } else {
        hash.Add(0xFFFFFFFFu);
      }

      bool items = false;
      for (int index = 0; index < grid.rows * 9 && index < 36; ++index) {
        const NormalItemSlot* slot = this->m_slots[index];
        // Null until the window's first UM_REFRESHITEM.
        if (slot == nullptr || slot->itemId == ITEMID_NONE) {
          hash.Add(0);
          continue;
        }
        hash.Add(slot->itemId);
        hash.Add(slot->enabled);
        if (slot->enabled != 0) {
          const CSkillInfo skill = g_session.LookupSkill(slot->itemId);
          hash.Add(static_cast<std::uint32_t>(slot->value));
          hash.Add(static_cast<std::uint32_t>(skill.available));
          hash.Add(static_cast<std::uint32_t>(skill.id));
          hash.Add(static_cast<std::uint32_t>(skill.level));
          hash.Add(static_cast<std::uint32_t>(reinterpret_cast<std::uintptr_t>(skill.name)));
        } else {
          items = true;
        }
      }
      if (itemBar) {
        for (const NormalItemSlot* slot : this->m_itemSlots) {
          const std::uint32_t id = slot != nullptr ? slot->itemId : ITEMID_NONE;
          hash.Add(id);
          items = items || id != ITEMID_NONE;
        }
      }
      // CSession::LookupClientItem searches this list for an item slot's id: what it would find is in here.
      if (items) {
        for (const ITEM_INFO& item : g_session.m_inventoryItems) {
          hash.Add(item.identity[1]);
          hash.Add(static_cast<std::uint32_t>(item.quantity));
          hash.Add(item.identified);
          hash.Add(static_cast<std::uint32_t>(item.grade));
          for (const char character : item.itemId) {
            hash.Add(static_cast<unsigned char>(character));
          }
          hash.Add(0x100);
        }
      }
      return hash.value;
    }

    void OnProcessDetour() {
      const int dirty = this->m_dirty;
      (this->*g_onProcess)();
      if (dirty == 0 && g_painted == this && this->Signature() == g_signature) {
        this->m_dirty = 0;
      }
    }

    void PaintDetour() {
      (this->*g_paint)();
      g_painted = this;
      g_signature = this->Signature();
      g_cooldownsDrawn = true;
    }

    // The end of UIShortCutWnd::Paint: this frame's cooldown overlays, from the icons the last Paint listed.
    void DrawCooldowns() {
      const std::uint32_t now = CooldownNow();
      for (auto entry = g_session.m_requestTimers.begin(); entry != g_session.m_requestTimers.end();) {
        if (entry->end > now) {
          for (auto icon = g_session.m_mainCooldownIcons.begin(); icon != g_session.m_mainCooldownIcons.end(); ++icon) {
            if (entry->id == icon->id || (entry->id == 577 && !g_session.IsHomunculusSkill(icon->id))) {
              const auto previous = std::find_if(entry->main.begin(), entry->main.end(), [&](const CooldownState& state) { return state.slot == icon->slot; });
              if (previous == entry->main.end()) {
                entry->main.push_back(CooldownState(icon->slot, icon->x, icon->y, entry->duration, entry->end - entry->duration, 0, 0));
              }
            }

            if ((g_session.IsHomunculusSkill(icon->id) || g_session.IsMercenarySkill(icon->id)) && entry->id == 9999) {
              const auto previous = std::find_if(entry->main.begin(), entry->main.end(), [&](const CooldownState& state) { return state.slot == icon->slot; });
              if (previous == entry->main.end()) {
                entry->main.push_back(CooldownState(icon->slot, icon->x, icon->y, entry->duration, entry->end - entry->duration, 0, 0));
              }
            }
          }

          for (auto state = entry->main.begin(); state != entry->main.end(); ++state) {
            g_cooldownOwner->Draw(0, 0, 12, 12, *state, this->m_grid.rows * 33 + 4, this->geometry.x, this->geometry.y);
          }

          ++entry;
        } else {
          entry = g_session.m_requestTimers.erase(entry);
        }
      }
    }
  };

  struct WindowHook : UIWindow {
    void FlushPrimitivesDetour() {
      if (static_cast<UIWindow*>(this) == static_cast<UIWindow*>(g_windowMgr.shortCutWnd)) {
        if (!g_cooldownsDrawn) {
          static_cast<ShortcutHook*>(static_cast<UIShortCutWnd*>(static_cast<UIWindow*>(this)))->DrawCooldowns();
        }
        g_cooldownsDrawn = false;
      }
      (this->*g_flushPrimitives)();
    }
  };
}

RO_PLUGIN_EXPORT bool RoPlugin_Init(const RoHostApi* host) {
  return ro::HookVirtual<&UIShortCutWnd::OnProcess>(host, &ShortcutHook::OnProcessDetour, g_onProcess, kName) &&
         ro::HookVirtual<&UIShortCutWnd::Paint>(host, &ShortcutHook::PaintDetour, g_paint, kName) &&
         ro::Hook(host, &UIWindow::FlushPrimitives, &WindowHook::FlushPrimitivesDetour, g_flushPrimitives, kName);
}
