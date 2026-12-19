#include "Controls.h"
#include "Client/Session/Session.h"
#include "Contents/Items/EnchantMgr.h"
#include "Contents/Items/ItemInfo.h"
#include "Contents/RuneSystem/RuneSystem.h"
#include "Contents/Tables/MessageTable.h"
#include "Resource/MSGSTRINGID.h"
#include "UI/Enchant/EnchantUI.h"
#include "UI/RuneSystem/UIRuneSystemWnd.h"
#include "UI/Window/UIEnums.h"
#include "UI/Window/WindowId.h"

#include <cstdio>
#include <timeapi.h>

namespace {
  using namespace cui;
  using std::to_string;

  std::string Name(int id) {
    ITEM_INFO item;
    item.SetItemId(id); item.identified = 1; item.quantity = 1;
    return ItemTitle(item);
  }
  bool Affordable(const EnchantPerfectInfo& cost) {
    if (static_cast<std::uint64_t>(g_session.m_zeny) < cost.cost) return false;
    for (const auto& [id, count] : cost.materials) if (g_session.GetInventoryItemCount(id) < count) return false;
    return true;
  }
  void Price(Controls& c, const EnchantPerfectInfo& cost) {
    c.Label("Cost: " + to_string(cost.cost) + " z (carried " + to_string(g_session.m_zeny) + ")");
    for (const auto& [id, count] : cost.materials)
      c.Label(Name(id) + " x" + to_string(count) + " (owned: " + to_string(g_session.GetInventoryItemCount(id)) + ")");
  }

  // CUIEnchantUI: same option tables and CEnchantMgr requests as its pages' RequestEnchant (UIEnchantUI.cpp:991-1045).
  class Enchant final : public ControlsWindow {
  public:
    using ControlsWindow::ControlsWindow;
    std::uint64_t Stamp(UIWindow& window) const override {
      auto& w = static_cast<CUIEnchantUI&>(window);
      Hash h; h.Add(m_target); h.Add(m_slot); h.Add(g_session.m_zeny); h.Add(g_session.m_weight); h.Add(w.group);
      h.Add(CEnchantMgr::GetInstance()->m_inputBlocked);
      for (const auto& item : g_session.m_inventoryItems) { h.Add(item.itemIndex); h.Add(item.quantity); for (int card : item.cards) h.Add(card); }
      for (const auto& item : w.targetList->data) h.Add(item.itemIndex);
      return h.value;
    }
    void Build(Controls& c, UIWindow& window) override {
      auto& w = static_cast<CUIEnchantUI&>(window);
      if (!w.enchantInfo) return;
      const auto& info = *w.enchantInfo;
      if (!info.caution.empty()) c.Rich(RichText(info.caution.c_str()));
      c.BeginList();
      const ITEM_INFO* target = nullptr;
      for (const auto& item : w.targetList->data) {
        if (item.itemIndex == static_cast<unsigned>(m_target)) target = &item;
        c.Row(ItemTitle(item), item.itemIndex == static_cast<unsigned>(m_target), [this, index = item.itemIndex](UIWindow&) {
          m_target = static_cast<int>(index); m_slot = -1; Refresh();
        }, {}, ItemIcon(item));
      }
      c.EndList();
      if (!target) { c.Label("Select equipment to enchant."); c.Button("Close", [](UIWindow&) { CloseEnchantWindow(); }); return; }
      const ITEM_INFO item = g_session.LookupClientItemByIdentity(target->itemIndex);
      c.Item(item);
      const bool busy = CEnchantMgr::GetInstance()->m_inputBlocked || g_session.HasSwapEquipmentItem(item.itemIndex);
      if (g_session.m_maxWeight > 0 && 100LL * g_session.m_weight >= 70LL * g_session.m_maxWeight)
        c.Rich(RichText(LookupMessage(MSI_ENCHANT_FAILED_OVER_WEIGHT)));
      auto* mgr = CEnchantMgr::GetInstance();
      const auto group = w.group;
      const auto index = static_cast<std::int16_t>(item.itemIndex);
      int empty = -1;
      for (int slot : info.slots) if (slot >= 0 && slot < 4 && !item.cards[slot]) { empty = slot; break; }
      if (empty >= 0) {
        const auto option = info.options.find(empty);
        if (option != info.options.end()) {
          const auto& o = option->second;
          c.Label("Slot " + to_string(empty + 1) + ": new enchantment");
          const auto grade = o.enchants.find(item.grade);
          if (grade != o.enchants.end()) {
            std::string pool = "Random result from:";
            for (const auto& [id, rate] : grade->second) pool += "\n  " + Name(id);
            c.Label(pool);
            Price(c, o.require);
            c.Button("Random enchant", [mgr, group, index, empty](UIWindow&) { mgr->RequestRandomEnchant(group, index, static_cast<std::int16_t>(empty)); },
                     !busy && Affordable(o.require));
          }
          for (const auto& [id, cost] : o.perfectEnchants) {
            c.Label("Choose: " + Name(id));
            Price(c, cost);
            c.Button("Enchant " + Name(id), [mgr, group, index, empty, id = id](UIWindow&) {
              mgr->RequestPerfectEnchant(group, index, static_cast<std::int16_t>(empty), id);
            }, !busy && Affordable(cost));
          }
        }
      }
      for (const auto& [slot, o] : info.options) {
        if (slot >= 4 || !item.cards[slot]) continue;
        const int base = item.cards[slot];
        c.Check("Slot " + to_string(slot + 1) + ": " + Name(base), m_slot == static_cast<int>(slot),
                [this, s = static_cast<int>(slot)](UIWindow&) { m_slot = s; Refresh(); });
        if (m_slot != static_cast<int>(slot)) continue;
        const auto s16 = static_cast<std::int16_t>(slot);
        const auto random = o.randomUpgrades.find(base);
        if (random != o.randomUpgrades.end()) {
          std::string pool = "Random upgrade to:";
          for (const auto& [id, rate] : random->second.rates) pool += "\n  " + Name(id);
          c.Label(pool);
          Price(c, random->second.require);
          c.Button("Random upgrade", [mgr, group, index, s16](UIWindow&) { mgr->RequestUpgradeRandomEnchant(group, index, s16); },
                   !busy && Affordable(random->second.require));
        }
        const auto perfect = o.perfectUpgrades.find(base);
        if (perfect != o.perfectUpgrades.end()) {
          for (const auto& [id, cost] : perfect->second) {
            c.Label("Upgrade to " + Name(id));
            Price(c, cost);
            const bool upgrade = o.isUpgrade;
            c.Button("Upgrade to " + Name(id), [mgr, group, index, s16, id = id, upgrade](UIWindow&) {
              if (upgrade) mgr->RequestUpgradeEnchant(group, index, s16);
              else mgr->RequestUpgradePerfectEnchant(group, index, s16, id);
            }, !busy && Affordable(cost));
          }
        }
      }
      bool enchanted = false;
      for (int slot : info.slots) if (slot >= 0 && slot < 4 && item.cards[slot]) enchanted = true;
      if (info.resetEnabled && enchanted) {
        c.Label("Reset removes every enchantment on this item.");
        Price(c, info.reset);
        c.Button("Reset enchantments", [mgr, group, index](UIWindow&) { mgr->RequestResetEnchant(group, index); }, !busy && Affordable(info.reset));
      }
      c.Button("Close", [](UIWindow&) { CloseEnchantWindow(); });
    }
  private:
    int m_target = 0, m_slot = -1;
  };

  std::string Cost(int list) {
    std::string text;
    const auto it = g_runeSystemMgr->m_itemLists.find(list);
    if (it == g_runeSystemMgr->m_itemLists.end()) return text;
    for (const auto& [id, amount] : it->second)
      text += Name(id) + " x" + to_string(amount) + " (owned: " + to_string(g_session.GetInventoryItemCount(id)) + ")\n";
    return text;
  }

  // UIRuneSystemWnd: tabs, lists and buttons sent to its own panels exactly as their buttons do (UIRuneSystemWnd.cpp:1606, 1751, 2223).
  class Runes final : public ControlsWindow {
  public:
    using ControlsWindow::ControlsWindow;
    std::uint64_t Stamp(UIWindow& window) const override {
      auto& w = static_cast<UIRuneSystemWnd&>(window);
      auto& mgr = *g_runeSystemMgr;
      Hash h; h.Add(mgr.m_selectTag); h.Add(mgr.m_requestPending); h.Add(reinterpret_cast<std::uintptr_t>(mgr.m_curRuneSet));
      h.Add(w.m_tab->geometry.state); h.Add(reinterpret_cast<std::uintptr_t>(w.m_runeSetInfo->m_runeSet));
      h.Add(reinterpret_cast<std::uintptr_t>(w.m_runeInfo->m_rune)); h.Add(w.m_runeDecom->m_itemId); h.Add(w.m_runeDecom->m_decomType);
      h.Add(timeGetTime() / 500);
      for (const auto& item : g_session.m_inventoryItems) { h.Add(item.itemIndex); h.Add(item.quantity); }
      for (const auto* tag : mgr.m_tags) {
        h.Add(tag->m_locked);
        for (const auto& list : tag->m_runes) for (const auto* rune : list) if (rune) h.Add(rune->m_active);
      }
      return h.value;
    }
    void Build(Controls& c, UIWindow& window) override {
      auto& w = static_cast<UIRuneSystemWnd&>(window);
      auto& mgr = *g_runeSystemMgr;
      const bool idle = !mgr.m_requestPending;
      c.BeginRow();
      for (const auto* tag : mgr.m_tags) {
        c.Tab(ToUtf8(tag->m_name.c_str()), tag->m_id == mgr.m_selectTag, [id = tag->m_id](UIWindow& target) {
          auto& wnd = static_cast<UIRuneSystemWnd&>(target);
          g_runeSystemMgr->SetSelectTag(id);
          wnd.SendMsg(wnd.m_tagList, UM_REFRESH, 0, 0, 0, 0);
          wnd.m_tagList->Invalidate();
        });
      }
      c.EndRow();
      const unsigned tab = w.m_tab->geometry.state;
      c.BeginRow();
      constexpr const char* names[] = {"Rune sets", "Runes", "Decompose"};
      for (unsigned t = 0; t < 3; ++t)
        c.Tab(names[t], tab == t, [t](UIWindow& target) { target.SendMsg(nullptr, UM_RUNE_SELECT_TAB, t, 0, 0, 0); });
      c.EndRow();
      if (mgr.m_curRuneSet) {
        c.Label("Equipped: " + ToUtf8(mgr.m_curRuneSet->m_name.c_str()));
        c.Button("Unequip", [](UIWindow& target) {
          auto& wnd = static_cast<UIRuneSystemWnd&>(target);
          wnd.SendMsg(wnd.m_equipRuneSet, UM_SELECT_ITEM, RUNE_BUTTON_UNEQUIP, 0, 0, 0);
        }, idle);
      }
      if (!idle) c.Label("Waiting for the server...");
      auto* tag = mgr.GetTag(-1);
      if (tab == RUNESYSTEM_TAB_DECOMPOSE) { Decompose(c, w, idle); }
      else if (tag) {
        c.BeginList();
        int row = 0;
        for (const auto* rune : tag->m_runes[tab]) {
          if (rune) {
            const bool selected = tab == RUNESYSTEM_TAB_RUNESET ? rune == w.m_runeSetInfo->m_runeSet : rune == w.m_runeInfo->m_rune;
            const int arg = tab == RUNESYSTEM_TAB_RUNESET ? row : static_cast<int>(rune->m_id);
            c.Row(ToUtf8(rune->m_name.c_str()) + (rune->m_active ? "" : " (inactive)"), selected,
                  [tab, arg](UIWindow& target) { target.SendMsg(nullptr, UM_RUNE_SELECT_TAB, tab, arg, 0, 0); });
          }
          ++row;
        }
        c.EndList();
        if (tab == RUNESYSTEM_TAB_RUNESET) Set(c, w, idle); else Rune(c, w, idle);
      }
      c.Button("Close", Command(ID_CLOSE));
    }
  private:
    static void Spend(Controls& c, const std::string& text, UIWindow* panel, UIBitmapButton* button, int id, bool idle) {
      c.Button(text, [id, panel, button](UIWindow&) { panel->SendMsg(button, UM_COMMAND, id, 0, 0, 0); },
               idle && button->geometry.visible && !button->Disabled());
    }
    static void Rune(Controls& c, UIRuneSystemWnd& w, bool idle) {
      auto& info = *w.m_runeInfo;
      if (!info.m_rune) return;
      if (!info.m_rune->m_active) {
        c.Label("Activation cost:\n" + Cost(info.m_rune->m_activeType));
        Spend(c, "Activate rune", &info, info.m_activateButton, RUNE_BUTTON_ACTIVATE, idle);
      } else c.Label("Active");
    }
    static void Set(Controls& c, UIRuneSystemWnd& w, bool idle) {
      auto& info = *w.m_runeSetInfo;
      auto* set = info.m_runeSet;
      if (!set) return;
      for (int i = 0; i < 6; ++i) for (const auto& line : set->m_descriptions[i]) c.Rich(RichText(line.c_str()));
      if (!set->m_active) {
        c.Label("Activation cost:\n" + Cost(set->m_activeType));
        Spend(c, "Activate set", &info, info.m_activateButton, RUNE_BUTTON_ACTIVATE, idle);
        return;
      }
      c.Button("Equip set", [&info](UIWindow&) { info.SendMsg(nullptr, UM_COMMAND, ID_EQUIP, 0, 0, 0); }, idle && !g_runeSystemMgr->m_curRuneSet);
      if (set->m_grade < 15) {
        c.Label("Grade " + to_string(set->m_grade) + ". Upgrade cost:\n" + Cost(set->GetGradeValue()));
        c.Rich(RichText(FormatGradeFail(set).c_str()));
        Spend(c, "Upgrade grade", &info, info.m_gradeButton, RUNE_BUTTON_GRADE, idle && set != g_runeSystemMgr->m_curRuneSet);
      } else c.Rich(RichText(LookupMessage(MSI_RUNESYSTEM_RUNE_UPGRADEMAXDESC)));
      for (int step = 0; step < 7; ++step) {
        const auto* reward = info.m_rewards[step];
        if (!reward->geometry.visible || !reward->m_itemId) continue;
        const bool claimable = reward->m_state == 2 && set->IsRewardStep(step);
        c.Button("Reward " + to_string(step + 1) + ": " + Name(reward->m_itemId) + (reward->m_state == 3 ? " (received)" : ""),
                 [&info, step](UIWindow&) { info.SendMsg(nullptr, UM_COMMAND, RUNE_BUTTON_REWARD_1 + step, 0, 0, 0); }, idle && claimable);
      }
    }
    static std::string FormatGradeFail(RuneSetData* set) {
      char text[256];
      std::snprintf(text, sizeof text, LookupMessage(MSI_RUNESYSTEM_RUNE_FAILDESC), g_runeSystemMgr->GetGradeFailValue(set) * 0.001f);
      return text;
    }
    static void Decompose(Controls& c, UIRuneSystemWnd& w, bool idle) {
      auto& mgr = *g_runeSystemMgr;
      auto& panel = *w.m_runeDecom;
      c.BeginList();
      int row = 0;
      for (int id : mgr.m_ownedDecomItems) {
        c.Row(Name(id) + " (" + to_string(g_session.GetInventoryItemCount(id)) + ")", id == panel.m_itemId, [row](UIWindow& target) {
          auto& wnd = static_cast<UIRuneSystemWnd&>(target);
          wnd.m_lists[RUNESYSTEM_TAB_DECOMPOSE]->Select(row);
          wnd.SendMsg(nullptr, UM_SELECT_ITEM, ID_ITEMS, row, 0, 0);
        });
        ++row;
      }
      c.EndList();
      if (!panel.m_itemId) return;
      for (unsigned type = 0; type < 2; ++type) {
        c.Check("Use " + to_string(mgr.GetDecomItem(type)) + " at once", panel.m_decomType == type,
                [&panel, type](UIWindow&) { panel.SendMsg(nullptr, UM_COMMAND, ID_RADIOBTN, type, 0, 0); });
      }
      if (panel.m_decomList) {
        for (const auto& p : *panel.m_decomList) {
          char rate[32];
          std::snprintf(rate, sizeof rate, "%.3g%%", p.m_percent * 0.001);
          c.Label(Name(p.m_itemId) + " x" + to_string(p.m_minCount) + "-" + to_string(p.m_maxCount) + " - " + rate);
        }
      }
      Spend(c, "Decompose", &panel, panel.m_decomButton, RUNE_BUTTON_DECOMPOSE, idle);
    }
  };

  class RuneResult final : public ControlsWindow {
  public:
    using ControlsWindow::ControlsWindow;
    std::uint64_t Stamp(UIWindow& window) const override {
      auto& w = static_cast<UIRuneSystem_DecomResultWnd&>(window);
      Hash h; for (int i = 0; i < 8; ++i) { h.Add(w.m_itemIds[i]); h.Add(w.m_counts[i]); }
      return h.value;
    }
    void Build(Controls& c, UIWindow& window) override {
      auto& w = static_cast<UIRuneSystem_DecomResultWnd&>(window);
      for (int i = 0; i < 8; ++i) {
        if (!w.m_counts[i]) continue;
        ITEM_INFO item; item.SetItemId(w.m_itemIds[i]); item.identified = 1; item.quantity = w.m_counts[i];
        c.Item(item);
      }
      c.Button("OK", Command(ID_OK));
    }
  };
}

namespace cui {
  std::unique_ptr<Window> MakeEnchant() { return std::make_unique<Enchant>(WID_ENCHANTUI, "enchant", "Enchant equipment", 440); }
  std::unique_ptr<Window> MakeRunes() { return std::make_unique<Runes>(WID_RUNESYSTEMWND, "runes", "Rune System", 460); }
  std::unique_ptr<Window> MakeRuneResult() { return std::make_unique<RuneResult>(WID_RUNESYSTEM_DECOMRESULTWND, "runeresult", "Decomposition result"); }
}
