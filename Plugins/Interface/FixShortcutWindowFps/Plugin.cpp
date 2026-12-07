// The two shortcut bars repainted themselves on every frame: UIShortCutWnd::OnProcess and UIQuickSlotWnd::OnProcess
// end with Invalidate(), so every frame their Paint redrew each icon and outlined number (GDI text, which is what
// makes a bar with more rows cost more) and the window's texture was uploaded again (CDCBitmap::UpdateCache),
// whether or not anything had changed.
//
// Paint does two things, and only one of them is per frame:
// - it draws the bar onto the window's surface: frames, the highlighted slot, icons, levels and item counts;
// - it queues this frame's cooldown overlays (CooldownOwner::Draw), which UIWindowMgr::DrawWindows submits right
//   after drawing the window, and drops the timers that ran out.
//
// So, for each bar:
// - OnProcess: after the original, the window is made clean again when it was clean before the call (nothing else
//   invalidated it this frame) and everything Paint reads to draw the surface is as it was at the last paint. That
//   is compared as a hash (Signature): the surface, the highlighted slot, each slot's content, the skill behind a
//   skill slot (CSession::LookupSkill, as Paint) and the inventory an item slot takes its icon, count and grade
//   from; for the main bar also its rows and item bar. The game shows an item count going down only because it
//   repaints every frame: no invalidation comes with it, so the comparison is what keeps the bar right.
//   The highlight's colour is not in the hash: it is the skin's, and ShortcutWindow's HighlightColor answers it
//   differently inside Paint than outside.
// - Paint: the original, then the signature of what it drew.
// - UIWindow::FlushPrimitives, which DrawWindows calls for each top-level window between drawing it and submitting
//   the cooldown overlays: for a bar, on a frame its Paint did not run, the cooldown part of Paint runs on its own
//   (the rodecomp bodies: ShortcutPainting.cpp, and PaintCooldowns in ShortcutCooldowns.cpp).
// Any other invalidation is a repaint as before: a slot highlighted or left, a drop, a click, UM_REFRESHITEM.
#include "RoPlugin.h"

#include "Client/Session/Session.h"
#include "Contents/Items/ItemId.h"
#include "Contents/Items/ItemInfo.h"
#include "Contents/Skills/ClientSkills.h"
#include "Contents/Skills/PlayerSkillBundle.h"
#include "Contents/UserData/NormalItemSlots.h"
#include "UI/Cooldowns/CooldownOwner.h"
#include "UI/Shortcuts/ShortcutCooldowns.h"
#include "UI/Shortcuts/ShortcutGrid.h"
#include "UI/Shortcuts/UIQuickSlotWnd.h"
#include "UI/Shortcuts/UIShortCutWnd.h"
#include "UI/Window/UIWindow.h"
#include "UI/Window/UIWindowMgr.h"
#include "UI/Window/WindowId.h"

#include <algorithm>
#include <cstdint>
#include <list>
#include <string>

namespace {
  constexpr const char* kName = "FixShortcutWindowFps";

  // One bar's last paint.
  struct Painted {
    const UIWindow* window = nullptr;  // the window the signature is of
    std::uint64_t signature = 0;
    bool cooldownsDrawn = false;       // Paint ran since the window's last FlushPrimitives
  };
  Painted g_main;
  Painted g_quick;

  void (UIShortCutWnd::*g_onProcess)();
  void (UIShortCutWnd::*g_paint)();
  void (UIQuickSlotWnd::*g_quickOnProcess)();
  void (UIQuickSlotWnd::*g_quickPaint)();
  void (UIWindow::*g_flushPrimitives)();

  struct Hash {
    std::uint64_t value = 14695981039346656037ull;
    void Add(std::uint32_t word) {
      this->value = (this->value ^ word) * 1099511628211ull;
    }
    // What Paint takes from the skill a slot names.
    void AddSkill(std::uint32_t id) {
      const CSkillInfo skill = g_session.LookupSkill(id);
      this->Add(static_cast<std::uint32_t>(skill.available));
      this->Add(static_cast<std::uint32_t>(skill.id));
      this->Add(static_cast<std::uint32_t>(skill.level));
      this->Add(static_cast<std::uint32_t>(reinterpret_cast<std::uintptr_t>(skill.name)));
    }
    // CSession::LookupClientItem searches this list for an item slot's id: what it would find is in here.
    void AddInventory() {
      for (const ITEM_INFO& item : g_session.m_inventoryItems) {
        this->Add(item.identity[1]);
        this->Add(static_cast<std::uint32_t>(item.quantity));
        this->Add(item.identified);
        this->Add(static_cast<std::uint32_t>(item.grade));
        for (const char character : item.itemId) {
          this->Add(static_cast<unsigned char>(character));
        }
        this->Add(0x100);
      }
    }
  };

  // The end of both Paints (PaintCooldowns): this frame's cooldown overlays, from the icons the last Paint listed.
  void DrawCooldowns(const std::list<ShortcutCooldownIcon>& icons, std::list<CooldownState> ShortcutCooldownRecord::* values, int limit, int x, int y) {
    const std::uint32_t now = CooldownNow();
    for (auto entry = g_session.m_requestTimers.begin(); entry != g_session.m_requestTimers.end();) {
      if (entry->end > now) {
        std::list<CooldownState>& states = (*entry).*values;
        for (auto icon = icons.begin(); icon != icons.end(); ++icon) {
          if (entry->id == icon->id || (entry->id == 577 && !g_session.IsHomunculusSkill(icon->id))) {
            const auto previous = std::find_if(states.begin(), states.end(), [&](const CooldownState& state) { return state.slot == icon->slot; });
            if (previous == states.end()) {
              states.push_back(CooldownState(icon->slot, icon->x, icon->y, entry->duration, entry->end - entry->duration, 0, 0));
            }
          }

          if ((g_session.IsHomunculusSkill(icon->id) || g_session.IsMercenarySkill(icon->id)) && entry->id == 9999) {
            const auto previous = std::find_if(states.begin(), states.end(), [&](const CooldownState& state) { return state.slot == icon->slot; });
            if (previous == states.end()) {
              states.push_back(CooldownState(icon->slot, icon->x, icon->y, entry->duration, entry->end - entry->duration, 0, 0));
            }
          }
        }

        for (auto state = states.begin(); state != states.end(); ++state) {
          g_cooldownOwner->Draw(0, 0, 12, 12, *state, limit, x, y);
        }

        ++entry;
      } else {
        entry = g_session.m_requestTimers.erase(entry);
      }
    }
  }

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
          hash.Add(static_cast<std::uint32_t>(slot->value));
          hash.AddSkill(slot->itemId);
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
      if (items) {
        hash.AddInventory();
      }
      return hash.value;
    }

    void OnProcessDetour() {
      const int dirty = this->m_dirty;
      (this->*g_onProcess)();
      if (dirty == 0 && g_main.window == this && this->Signature() == g_main.signature) {
        this->m_dirty = 0;
      }
    }

    void PaintDetour() {
      (this->*g_paint)();
      g_main.window = this;
      g_main.signature = this->Signature();
      g_main.cooldownsDrawn = true;
    }
  };

  struct QuickSlotHook : UIQuickSlotWnd {
    std::uint64_t Signature() {
      Hash hash;
      hash.Add(static_cast<std::uint32_t>(reinterpret_cast<std::uintptr_t>(this->geometry.surface)));
      hash.Add(static_cast<std::uint32_t>(this->m_selected));
      bool items = false;
      for (const QuickSlotEntry& entry : this->m_entries) {
        hash.Add(entry.id);
        if (entry.id == 0) {
          continue;
        }
        hash.Add(entry.skill);
        if (entry.skill) {
          hash.Add(static_cast<std::uint32_t>(entry.count));
          hash.AddSkill(entry.id);
        } else {
          items = true;
        }
      }
      if (items) {
        hash.AddInventory();
      }
      return hash.value;
    }

    void OnProcessDetour() {
      const int dirty = this->m_dirty;
      (this->*g_quickOnProcess)();
      if (dirty == 0 && g_quick.window == this && this->Signature() == g_quick.signature) {
        this->m_dirty = 0;
      }
    }

    void PaintDetour() {
      (this->*g_quickPaint)();
      g_quick.window = this;
      g_quick.signature = this->Signature();
      g_quick.cooldownsDrawn = true;
    }
  };

  struct WindowHook : UIWindow {
    void FlushPrimitivesDetour() {
      UIWindow* window = this;
      if (window == static_cast<UIWindow*>(g_windowMgr.shortCutWnd)) {
        if (!g_main.cooldownsDrawn) {
          const UIShortCutWnd* bar = static_cast<UIShortCutWnd*>(window);
          DrawCooldowns(g_session.m_mainCooldownIcons, &ShortcutCooldownRecord::main, bar->m_grid.rows * 33 + 4, this->geometry.x, this->geometry.y);
        }
        g_main.cooldownsDrawn = false;
      } else if (this->geometry.id == WID_QUIKSLOTWND) {
        // Only top-level windows are flushed, and their id is their WID_: this is the second bar.
        if (!g_quick.cooldownsDrawn) {
          DrawCooldowns(g_session.m_alternateCooldownIcons, &ShortcutCooldownRecord::alternate, 0, this->geometry.x, this->geometry.y);
        }
        g_quick.cooldownsDrawn = false;
      }
      (this->*g_flushPrimitives)();
    }
  };
}

RO_PLUGIN_EXPORT bool RoPlugin_Init(const RoHostApi* host) {
  return ro::HookVirtual<&UIShortCutWnd::OnProcess>(host, &ShortcutHook::OnProcessDetour, g_onProcess, kName) &&
         ro::HookVirtual<&UIShortCutWnd::Paint>(host, &ShortcutHook::PaintDetour, g_paint, kName) &&
         ro::HookVirtual<&UIQuickSlotWnd::OnProcess>(host, &QuickSlotHook::OnProcessDetour, g_quickOnProcess, kName) &&
         ro::HookVirtual<&UIQuickSlotWnd::Paint>(host, &QuickSlotHook::PaintDetour, g_quickPaint, kName) &&
         ro::Hook(host, &UIWindow::FlushPrimitives, &WindowHook::FlushPrimitivesDetour, g_flushPrimitives, kName);
}
