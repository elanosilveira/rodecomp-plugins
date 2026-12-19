#include "Controls.h"
#include "Client/Session/Session.h"
#include "Contents/Items/ItemInfo.h"
#include "Contents/Tables/MessageTable.h"
#include "Network/Packets/ModeResultEnums.h"
#include "UI/Buttons/UIBasicButton.h"
#include "UI/Buttons/UICheckBox.h"
#include "UI/Edit/UIEditCtrl.h"
#include "UI/Items/MergeItemWnd.h"
#include "UI/Items/UIChangeMaterialWnd.h"
#include "UI/Items/UIGradeEnchantWnd.h"
#include "UI/Items/UIItemReformWnd.h"
#include "UI/Items/UILapineScrollBar.h"
#include "UI/Items/UILapineUpgradeBoxWnd.h"
#include "UI/Items/UIRefiningWnd.h"
#include "UI/Window/UIEnums.h"
#include "UI/Window/WindowId.h"

namespace {
  using namespace cui;
  using std::to_string;

  void AddItem(Hash& h, const ITEM_INFO& item) {
    h.Add(item.itemIndex); h.Add(item.itemId); h.Add(item.quantity); h.Add(item.refiningLevel); h.Add(item.grade);
  }
  Hash Inventory() {
    Hash h;
    h.Add(g_session.m_zeny); h.Add(g_session.m_weight);
    for (const auto& item : g_session.m_inventoryItems) AddItem(h, item);
    return h;
  }
  std::string Name(int id) {
    ITEM_INFO item;
    item.SetItemId(id); item.identified = 1; item.quantity = 1;
    return ItemTitle(item);
  }
  std::string Need(int id, int amount) {
    return Name(id) + " x" + to_string(amount) + " (owned: " + to_string(g_session.GetInventoryItemCount(id)) + ")";
  }
  // The equipment being worked on: icon and name in one row, or where to put it while the slot is empty.
  void Target(Controls& c, const ITEM_INFO& item) {
    c.Raw("<div class='craft-target'>");
    if (item.itemIndex) {
      c.Item(item);
      c.Raw("<div class='craft-target-name'>" + Rml::StringUtilities::EncodeRml(ItemTitle(item)) + "</div>");
    } else {
      c.Raw("<div class='craft-target-empty'>Drag equipment here, or double-click it in your inventory</div>");
    }
    c.Raw("</div><div class='craft-zeny'>You have <b>" + Grouped(g_session.m_zeny) + " z</b></div>");
  }

  // The game's own refining stage: its animated background (the anvil, the hammer strike, the success burst or the
  // failure smoke) for the window's state and frame, as UIRefiningWnd::Paint picks it. The game window keeps running
  // (OnProcess advances the frame and plays the strike and result sounds), so the stage animates exactly as the
  // original, and the document's own overlay adds the materials, the item and the rate on top.
  std::string StageBackground(const UIRefiningWnd& w) {
    char name[128];
    const char* base = "\xC0\xAF\xC0\xFA\xC0\xCE\xC5\xCD\xC6\xE4\xC0\xCC\xBD\xBA\\refining_renewal\\";  // 유저인터페이스 (CP949)
    switch (w.state) {
    case REFINING_STATE_WAIT: std::snprintf(name, sizeof name, "%sbg_refining_wait_%02d.bmp", base, w.frame); break;
    case REFINING_STATE_READY:
      std::snprintf(name, sizeof name, "%sbg_refining%s_ready_%02d.bmp", base, w.catalystCount > 0 ? "A" : "B", w.frame); break;
    case REFINING_STATE_PROCESS:
      if (w.frame <= 8) std::snprintf(name, sizeof name, "%sbg_refining%s_process_%02d.bmp", base, w.catalystEnabled == 1 ? "A" : "B", w.frame);
      else std::snprintf(name, sizeof name, "%sbg_refining_process_%02d.bmp", base, w.frame);
      break;
    case REFINING_STATE_SUCCESS: std::snprintf(name, sizeof name, "%sbg_refining_success_%02d.bmp", base, w.frame); break;
    default: std::snprintf(name, sizeof name, "%sbg_refining_fail_%02d.bmp", base, w.frame); break;
    }
    return ResourceSource(name);
  }

  class Refining final : public ControlsWindow {
  public:
    using ControlsWindow::ControlsWindow;
    std::uint64_t Stamp(UIWindow& window) const override {
      auto& w = static_cast<UIRefiningWnd&>(window);
      auto h = Inventory(); AddItem(h, w.item); h.Add(w.state); h.Add(w.frame); h.Add(w.requestPending); h.Add(w.selectedMaterial);
      h.Add(w.catalystEnabled); h.Add(w.catalystCount); h.Add(w.catalystItemId); h.Add(w.notice->text);
      h.Add(w.refiningButton->Disabled()); h.Add(w.againButton->Disabled()); h.Add(w.returnButton->Disabled());
      for (const auto& m : w.materials) { h.Add(m.itemId); h.Add(m.cost); h.Add(m.successRate); }
      return h.value;
    }
    void Build(Controls& c, UIWindow& window) override {
      auto& w = static_cast<UIRefiningWnd&>(window);
      const bool ready = w.state == REFINING_STATE_READY && !w.requestPending;
      const bool working = w.requestPending || w.state == REFINING_STATE_PROCESS;
      const bool result = w.state >= REFINING_STATE_SUCCESS;
      const bool success = w.state == REFINING_STATE_SUCCESS;
      const bool chosen = static_cast<size_t>(w.selectedMaterial) < w.materials.size();
      const int rate = chosen ? w.materials[w.selectedMaterial].successRate : 0;
      const bool risky = chosen && !w.catalystEnabled && rate < 100;
      const std::string stateClass = working ? " working" : result ? (success ? " success" : " fail") : w.item.itemIndex ? " ready" : " empty";

      // The stage: the game's animated refining art, the item on the anvil, its name, and the result in big letters.
      c.Raw("<div class='rf-stage" + stateClass + "'><img class='rf-bg' src=\"" + Rml::StringUtilities::EncodeRml(StageBackground(w)) + "\"/>");
      if (w.item.itemIndex) {
        c.Raw("<div class='rf-anvil'><div class='rf-glow'/>");
        c.Item(w.item);
        c.Raw("</div><div class='rf-name'>" + Rml::StringUtilities::EncodeRml(ItemTitle(w.item)) + "</div>");
      } else {
        c.Raw("<div class='rf-hint'>Drag equipment here<br/>or double-click it in your inventory</div>");
      }
      if (working) c.Raw("<div class='rf-banner rf-working'>Refining\xE2\x80\xA6</div>");
      else if (result) {
        c.Raw(std::string("<div class='rf-banner ") + (success ? "rf-win'>Success!" : "rf-lose'>") +
              (success ? "" : w.state == REFINING_STATE_DOWNGRADE ? "Downgraded" : w.state == REFINING_STATE_FAIL ? "Destroyed" : "Failed") + "</div>");
      } else if (chosen && w.item.itemIndex) {
        c.Raw("<div class='rf-rate" + std::string(rate >= 100 ? " sure" : rate >= 50 ? " fair" : " low") + "'><span class='rf-rate-num'>" +
              to_string(rate) + "%</span><span class='rf-rate-text'>success</span></div>");
      }
      c.Raw("</div>");

      // The materials as big slots: icon, what you own, the cost; the chosen one lit. A catalyst slot when one applies.
      if (!w.materials.empty() && !result) {
        c.Raw("<div class='rf-mats'>");
        int row = 0;
        for (const auto& m : w.materials) {
          const int owned = g_session.GetInventoryItemCount(m.itemId);
          ITEM_INFO icon;
          icon.SetItemId(m.itemId); icon.identified = 1; icon.quantity = 1;
          c.Raw("<div class='rf-mat" + std::string(w.selectedMaterial == row ? " chosen" : "") + (owned < 1 ? " missing" : "") +
                (ready ? "'" + c.On("click", [row](UIWindow& target) { target.OnLBtnUp(11 + row * 49, 55); }) : "'") + ">");
          c.Raw("<img class='rf-mat-icon' src=\"" + Rml::StringUtilities::EncodeRml(ItemIcon(icon)) + "\"/>");
          c.Raw("<div class='rf-mat-name'>" + Rml::StringUtilities::EncodeRml(Name(m.itemId)) + "</div>");
          c.Raw("<div class='rf-mat-own'>" + to_string(owned) + " owned</div>");
          c.Raw("<div class='rf-mat-cost'>" + Grouped(m.cost) + " z</div></div>");
          ++row;
        }
        if (w.catalystCount > 0 && w.catalystItemId && row <= 4) {
          const int owned = g_session.GetInventoryItemCount(w.catalystItemId);
          ITEM_INFO icon;
          icon.SetItemId(w.catalystItemId); icon.identified = 1; icon.quantity = 1;
          c.Raw("<div class='rf-mat rf-catalyst" + std::string(w.catalystEnabled ? " chosen" : "") + (owned < w.catalystCount ? " missing" : "") +
                (ready ? "'" + c.On("click", [](UIWindow& target) { target.OnLBtnUp(207, 55); }) : "'") + ">");
          c.Raw("<img class='rf-mat-icon' src=\"" + Rml::StringUtilities::EncodeRml(ItemIcon(icon)) + "\"/>");
          c.Raw("<div class='rf-mat-name'>Protect</div><div class='rf-mat-own'>" + to_string(owned) + " / " + to_string(w.catalystCount) +
                "</div><div class='rf-mat-cost'>No loss</div></div>");
        }
        c.Raw("</div>");
      }
      if (risky && ready) c.Raw("<div class='craft-warn'>Unprotected: a failure may destroy or downgrade this equipment.</div>");
      if (!w.notice->text.empty()) c.Rich(RichText(w.notice->text.c_str()));
      c.Raw("<div class='craft-zeny'>You have <b>" + Grouped(g_session.m_zeny) + " z</b></div>");

      c.BeginActions();
      c.Button("Odds", Command(REFINING_BUTTON_PROBABILITY));
      c.Gap();
      c.Button("Close", Command(ID_CANCEL), !working);
      if (result) {
        c.Button("Back", Command(REFINING_BUTTON_RETURN), !w.requestPending && !w.returnButton->Disabled());
        c.Primary("Refine again", Command(REFINING_BUTTON_AGAIN), !w.requestPending && !w.againButton->Disabled());
      } else {
        // Refine only lights up once an item and a material are in (it did look clickable with an empty slot).
        const bool can = ready && w.item.itemIndex && chosen && !w.refiningButton->Disabled();
        if (risky) c.Danger("Refine", Command(ID_OK), can);
        else c.Primary("Refine", Command(ID_OK), can);
      }
      c.EndActions();
    }
  };

  class GradeEnchant final : public ControlsWindow {
  public:
    using ControlsWindow::ControlsWindow;
    std::uint64_t Stamp(UIWindow& window) const override {
      auto& w = static_cast<UIGradeEnchantWnd&>(window);
      auto h = Inventory(); AddItem(h, w.item); h.Add(w.state); h.Add(w.result); h.Add(w.requestPending);
      h.Add(w.selectedMaterial); h.Add(w.blessingAmount); h.Add(w.baseSuccessRate); h.Add(w.startButton->Disabled());
      for (const auto& m : w.materials) { h.Add(m.itemId); h.Add(m.amount); h.Add(m.zeny); h.Add(m.downgradeAmount); h.Add(m.breakOnFailure); }
      for (auto id : w.messageIds) h.Add(id);
      return h.value;
    }
    void Build(Controls& c, UIWindow& window) override {
      auto& w = static_cast<UIGradeEnchantWnd&>(window);
      Target(c, w.item);
      const bool ready = !w.requestPending && w.state == GRADEENCHANT_STATE_READY;
      if (w.requestPending) c.Label("Waiting for grade result...");
      if (w.state == GRADEENCHANT_STATE_RESULT) {
        switch (w.result) {
        case ENCHANTGRADE_UPGRADE_SUCCESS: c.Label("Grade increased"); break;
        case ENCHANTGRADE_UPGRADE_DOWNGRADE: c.Label("Failed: downgraded"); break;
        case ENCHANTGRADE_UPGRADE_BREAK: c.Label("Failed: equipment destroyed"); break;
        default: c.Label("Grade enchantment failed"); break;
        }
      }
      int row = 0;
      for (const auto& m : w.materials) {
        auto caption = Need(m.itemId, m.amount) + " - " + to_string(m.zeny) + " z";
        caption += m.breakOnFailure ? ". Failure can destroy equipment" : ". No break";
        if (m.downgradeAmount) caption += "; downgrade by " + to_string(m.downgradeAmount);
        c.Check(caption, row == w.selectedMaterial, [row](UIWindow& target) { target.OnLBtnUp(160, 105 + row * 40); }, ready);
        ++row;
      }
      if (ready && w.info.blessingStepAmount > 0) {
        if (w.info.blessingItemId > 0) {
          c.Label("Blessing: " + Need(w.info.blessingItemId, w.blessingAmount) + ", " + to_string(w.info.blessingStepAmount) + " per step");
          c.BeginRow();
          c.Button("-", Command(ID_DOWN), w.blessingAmount > 0);
          c.Button("+", Command(ID_UP), w.blessingAmount < w.info.maxBlessingSteps * w.info.blessingStepAmount);
          c.EndRow();
        }
        c.Label("Success: " + to_string(w.SuccessRate()) + "% (base " + to_string(w.baseSuccessRate) + "%)");
      }
      for (auto id : w.messageIds) c.Rich(RichText(LookupMessage(id)));
      c.BeginActions();
      c.Button("Odds", Command(GRADEENCHANT_BUTTON_PROBABILITY));
      c.Gap();
      c.Button("Close", Command(ID_CANCEL), !w.requestPending);
      // Dimmed until equipment and a material are in, like Refine.
      c.Primary("Improve grade", Command(ID_OK), ready && w.item.itemIndex && static_cast<size_t>(w.selectedMaterial) < w.materials.size() &&
                w.info.blessingStepAmount > 0 && !w.startButton->Disabled());
      c.EndActions();
    }
  };

  class MergeItems final : public ControlsWindow {
  public:
    using ControlsWindow::ControlsWindow;
    std::uint64_t Stamp(UIWindow& window) const override {
      auto h = Inventory();
      for (auto* box : static_cast<CMergeItemWnd&>(window).m_items) {
        if (box) { h.Add(box->m_message); h.Add(box->geometry.state); h.Add(box->m_disabled); }
      }
      return h.value;
    }
    void Build(Controls& c, UIWindow& window) override {
      auto& w = static_cast<CMergeItemWnd&>(window);
      c.Label("Select matching stacks. Ctrl-click to select all of one type.");
      int count = 0;
      for (auto* box : w.m_items) {
        if (!box) continue;
        const auto item = g_session.LookupClientItemByIdentity(box->m_message);
        if (!item.itemIndex) continue;
        if (box->geometry.state) ++count;
        c.Check(ItemTitle(item), box->geometry.state != 0, [index = box->m_message](UIWindow& target) {
          for (auto* entry : static_cast<CMergeItemWnd&>(target).m_items) {
            if (entry && entry->m_message == index && !entry->m_disabled) {
              entry->SetChecked(!entry->geometry.state);
              target.SendMsg(entry, UM_TOGGLEPUSH, index, 0, 0, 0);
              return;
            }
          }
        }, !box->m_disabled);
      }
      c.BeginActions();
      c.Button("Cancel", Command(ID_CANCEL));
      c.Primary("Merge " + to_string(count) + " stacks", Command(ID_OK), static_cast<long long>(count) >= static_cast<long long>(w.m_minSelection));
      c.EndActions();
    }
  };

  class ChangeMaterial final : public ControlsWindow {
  public:
    using ControlsWindow::ControlsWindow;
    std::uint64_t Stamp(UIWindow& window) const override {
      auto& w = static_cast<UIChangeMaterialWnd&>(window);
      auto h = Inventory(); h.Add(w.itemList->m_selectedIndex); h.Add(w.m_button->Disabled());
      for (int i : w.itemList->m_items) { h.Add(i); h.Add(w.itemList->m_entries[i].state); }
      return h.value;
    }
    void Build(Controls& c, UIWindow& window) override {
      auto& w = static_cast<UIChangeMaterialWnd&>(window);
      auto search = [this](UIWindow& target) {
        auto& wnd = static_cast<UIChangeMaterialWnd&>(target);
        wnd.searchEdit->SetText(FromUtf8(Value("filter")).c_str());
        Command(ID_SEARCH)(target);
      };
      c.Field("filter", "Product name", ToUtf8(w.searchEdit->Text()), w.searchEdit->maximum, FieldType::Text, search);
      c.Button("Search", search); c.Button("Refresh", Command(ID_REFRESH));
      c.Button("A-Z", Command(ID_SORT_ITEMS, 1)); c.Button("Z-A", Command(ID_SORT_ITEMS, 0));
      auto& list = *w.itemList;
      c.BeginList();
      int row = 0;
      for (int i : list.m_items) {
        const auto& recipe = list.m_entries[i];
        if (!recipe.results.empty()) {
          c.Row(Name(recipe.results.front().itemId) + (recipe.state ? "" : " - missing materials"), row == list.m_selectedIndex,
            [row](UIWindow& target) { static_cast<UIChangeMaterialWnd&>(target).itemList->SetSelectedIndex(row); });
        }
        ++row;
      }
      c.EndList();
      const bool selected = static_cast<size_t>(list.m_selectedIndex) < list.m_items.size();
      if (selected) {
        const auto& recipe = list.m_entries[list.m_items[static_cast<size_t>(list.m_selectedIndex)]];
        for (const auto& m : recipe.materials) c.Label(Need(m.itemId, m.count));
        for (const auto& p : recipe.results) c.Label(Name(p.itemId) + " x" + to_string(p.count) + " - " + to_string(p.rate / 10) + "." + to_string(p.rate % 10) + "%");
        c.Rich(RichText(w.m_resultText.c_str()));
      }
      c.BeginActions();
      c.Button("Close", Command(ID_CLOSE));
      c.Primary("Change materials", Command(ID_OK), selected && !w.m_button->Disabled());
      c.EndActions();
    }
  };

  class Reform final : public ControlsWindow {
  public:
    using ControlsWindow::ControlsWindow;
    std::uint64_t Stamp(UIWindow& window) const override {
      auto& w = static_cast<UIItemReformWnd&>(window);
      auto h = Inventory(); h.Add(w.list->selectedIndex); h.Add(w.information); h.Add(w.warning); h.Add(w.reformButton->Disabled());
      for (const auto& item : w.list->items) AddItem(h, item);
      if (w.selectedItem) { AddItem(h, *w.selectedItem); AddItem(h, w.resultItem); }
      return h.value;
    }
    void Build(Controls& c, UIWindow& window) override {
      auto& w = static_cast<UIItemReformWnd&>(window);
      c.BeginList();
      unsigned row = 0;
      for (const auto& item : w.list->items) {
        c.Row(ItemTitle(item), w.list->selectedIndex == row, [row](UIWindow& target) {
          auto& list = *static_cast<UIItemReformWnd&>(target).list;
          if (row >= list.items.size()) return;
          list.selectedIndex = row;
          target.SendMsg(nullptr, UM_COMMAND, ID_SELECT_ITEM, reinterpret_cast<std::intptr_t>(&list.items[row]), 0, 0);
          list.Invalidate();
        }, {}, ItemIcon(item));
        ++row;
      }
      c.EndList();
      if (w.selectedItem) {
        c.Label("Result"); c.Item(w.resultItem);
        for (const auto& material : w.materials) c.Label(Need(material.GetItemId(), material.quantity));
        c.Rich(RichText(w.information.c_str())); c.Rich(RichText(w.warning.c_str()));
        c.Button("Reform equipment", Command(ID_OK), w.resultIcon->item && !w.reformButton->Disabled());
      }
      c.Button("Close", Command(ID_CLOSE));
    }
  };

  template<class T> class Lapine final : public ControlsWindow {
  public:
    using ControlsWindow::ControlsWindow;
    std::uint64_t Stamp(UIWindow& window) const override {
      auto& w = static_cast<T&>(window);
      auto h = Inventory(); h.Add(w.title); h.Add(w.description); h.Add(w.notice); h.Add(w.waiting);
      for (auto* entry : w.ingredientList->items) {
        AddItem(h, entry->item); h.Add(entry->geometry.visible); h.Add(entry->quantity);
      }
      if constexpr (std::is_same_v<T, UILapineBoxWnd>) {
        h.Add(w.makeButton->Disabled()); h.Add(w.maxItems);
        for (const auto& item : w.items) AddItem(h, item);
      } else { AddItem(h, w.item); h.Add(w.upgradeButton->Disabled()); }
      return h.value;
    }
    void Build(Controls& c, UIWindow& window) override {
      auto& w = static_cast<T&>(window);
      c.Rich(RichText(w.title.c_str())); c.Rich(RichText(w.description.c_str()));
      if constexpr (std::is_same_v<T, UILapineBoxWnd>) {
        for (const auto& material : w.ingredientList->materials) c.Label(Need(material.GetItemId(), material.quantity));
      }
      if (!w.waiting) {
        for (auto* entry : w.ingredientList->items) {
          if (!entry->geometry.visible || !entry->item.itemIndex || entry->item.quantity <= 0) continue;
          const int index = entry->item.itemIndex;
          if constexpr (std::is_same_v<T, UILapineBoxWnd>) {
            c.Button("Add " + ItemTitle(entry->item), [index](UIWindow& target) {
              for (auto* ingredient : static_cast<T&>(target).ingredientList->items) {
                if (ingredient->item.itemIndex == index && !ingredient->insufficient && ingredient->geometry.visible) {
                  ingredient->OnLBtnDblClk(0, 0); return;
                }
              }
            }, !entry->insufficient && static_cast<int>(w.items.size()) < w.maxItems, ItemIcon(entry->item));
          } else c.Button(ItemTitle(entry->item), Message(UM_ADDITEM, index), !w.item.itemIndex, ItemIcon(entry->item));
        }
      }
      auto remove = [&](const ITEM_INFO& item) {
        c.Button("Remove " + ItemTitle(item), Message(UM_DECITEM, item.itemIndex), !w.waiting, ItemIcon(item));
      };
      c.Rich(RichText(w.notice.c_str()));
      if constexpr (std::is_same_v<T, UILapineBoxWnd>) {
        c.Progress("Ingredients", static_cast<int>(w.items.size()), w.maxItems);
        for (const auto& item : w.items) remove(item);
        c.Button("Combine", Command(ID_LAPINE_COMBINE_ITEMS), !w.waiting && !w.makeButton->Disabled() && !w.items.empty() && static_cast<int>(w.items.size()) == w.maxItems);
      } else {
        if (w.item.itemIndex) remove(w.item);
        c.Button("Upgrade", Command(ID_LAPINE_START_UPGRADE), !w.waiting && w.item.itemIndex && !w.upgradeButton->Disabled());
      }
      c.Button("Close", Command(ID_CLOSE), !w.waiting);
    }
  };
}

namespace cui {
  std::string RefiningSheet() {
    return R"RCSS(
/* The stage: the game's refining art fills it; the item, its name and the rate or result sit on top. */
.cui-refining .rf-stage { display: block; position: relative; height: 262dp; margin: 0 0 8dp; overflow: hidden;
  border-radius: 8dp; border: 1dp #BORDER; background-color: #1a120c; }
.cui-refining .rf-bg { position: absolute; left: 0; top: 0; width: 100%; height: 100%; decorator: none; }
.cui-refining .rf-anvil { position: absolute; left: 50%; top: 108dp; width: 64dp; height: 64dp; margin-left: -32dp; }
.cui-refining .rf-anvil .cui-slot { position: absolute; left: 14dp; top: 14dp; transform: scale(1.5); }
.cui-refining .rf-glow { position: absolute; left: 0; top: 0; width: 64dp; height: 64dp; border-radius: 32dp;
  background-color: #ffd27a00; }
.cui-refining .ready .rf-glow { animation: 1.6s sine-in-out infinite alternate rf-breathe; }
.cui-refining .working .rf-glow { animation: 0.18s linear infinite alternate rf-strike; }
.cui-refining .success .rf-glow { animation: 0.9s cubic-out 1 rf-burst; background-color: #ffe9a066; }
.cui-refining .fail .rf-glow { background-color: #00000066; }
.cui-refining .working .rf-anvil .cui-slot { animation: 0.12s linear infinite alternate rf-shake; }
.cui-refining .rf-name { position: absolute; left: 8dp; right: 8dp; top: 186dp; text-align: center; font-weight: bold;
  font-size: 15dp; color: #fff4dc; font-effect: outline(2dp #2a1608); }
.cui-refining .success .rf-name { color: #ffe37a; }
.cui-refining .rf-hint { position: absolute; left: 20dp; right: 20dp; top: 112dp; text-align: center; color: #fff4dccc;
  font-effect: outline(2dp #2a1608); animation: 1.4s sine-in-out infinite alternate rf-fade; }

/* The rate: a big number, coloured by how safe it is. */
.cui-refining .rf-rate { position: absolute; left: 0; right: 0; top: 14dp; text-align: center; }
.cui-refining .rf-rate-num { display: block; font-size: 34dp; font-weight: bold; line-height: 38dp;
  font-effect: outline(3dp #2a1608); }
.cui-refining .rf-rate-text { display: block; font-size: 12dp; letter-spacing: 2dp; color: #fff4dccc;
  font-effect: outline(2dp #2a1608); }
.cui-refining .rf-rate.sure .rf-rate-num { color: #7ee07e; }
.cui-refining .rf-rate.fair .rf-rate-num { color: #ffd166; }
.cui-refining .rf-rate.low .rf-rate-num { color: #ff6b5b; animation: 0.8s sine-in-out infinite alternate rf-warn; }

/* The result: drops in and settles. */
.cui-refining .rf-banner { position: absolute; left: 0; right: 0; top: 18dp; text-align: center; font-size: 32dp;
  font-weight: bold; letter-spacing: 1dp; font-effect: outline(3dp #2a1608); }
.cui-refining .rf-win { color: #ffe37a; animation: 0.5s back-out 1 rf-drop; }
.cui-refining .rf-lose { color: #ff6b5b; animation: 0.45s cubic-out 1 rf-drop; }
.cui-refining .rf-working { font-size: 22dp; color: #fff4dc; animation: 0.6s sine-in-out infinite alternate rf-fade; }

/* The materials: big slots, the chosen one lit, the missing ones dimmed. */
.cui-refining .rf-mats { display: flex; flex-direction: row; margin: 0 -3dp 4dp; }
.cui-refining .rf-mat { display: block; flex: 1 1 0dp; min-width: 0; margin: 0 3dp; padding: 8dp 4dp 6dp; text-align: center;
  border-radius: 8dp; background-color: #TRACK; border: 2dp #BORDER; cursor: pointer;
  transition: border-color background-color transform 0.15s cubic-out; }
.cui-refining .rf-mat:hover { border-color: #ACCENT; transform: translateY(-2dp); }
.cui-refining .rf-mat.chosen { border-color: #ffd166; background-color: #ffd16622; }
.cui-refining .rf-mat.missing { opacity: 0.5; }
.cui-refining .rf-catalyst.chosen { border-color: #7ee07e; background-color: #7ee07e22; }
.cui-refining .rf-mat-icon { display: block; width: 32dp; height: 32dp; margin: 0 auto 4dp; }
.cui-refining .rf-mat-name { display: block; font-size: 12dp; font-weight: bold; white-space: nowrap; overflow: hidden;
  text-overflow: ellipsis; }
.cui-refining .rf-mat-own { display: block; font-size: 11dp; color: #MUTED; }
.cui-refining .rf-mat-cost { display: block; font-size: 12dp; color: #f2c94c; }

@keyframes rf-breathe { from { background-color: #ffd27a10; transform: scale(0.9); } to { background-color: #ffd27a40; transform: scale(1.15); } }
@keyframes rf-strike { from { background-color: #fff2c000; } to { background-color: #fff2c070; } }
@keyframes rf-burst { 0% { transform: scale(0.4); background-color: #ffffffcc; } 100% { transform: scale(2.2); background-color: #ffe9a000; } }
@keyframes rf-shake { from { transform: scale(1.5) translateX(-1.5dp) rotate(-3deg); } to { transform: scale(1.5) translateX(1.5dp) rotate(3deg); } }
@keyframes rf-fade { from { opacity: 0.55; } to { opacity: 1; } }
@keyframes rf-warn { from { transform: scale(1); } to { transform: scale(1.08); } }
@keyframes rf-drop { 0% { transform: translateY(-24dp) scale(1.6); opacity: 0; } 100% { transform: translateY(0) scale(1); opacity: 1; } }
)RCSS";
  }
  std::unique_ptr<Window> MakeRefining() { return std::make_unique<Refining>(WID_REFININGWND, "refining", "Refine equipment", 420); }
  std::unique_ptr<Window> MakeGradeEnchant() { return std::make_unique<GradeEnchant>(WID_GRADEENCHANTWND, "gradeenchant", "Improve grade", 440); }
  std::unique_ptr<Window> MakeMergeItems() { return std::make_unique<MergeItems>(WID_MERGEITEMWND, "mergeitems", "Merge stacks"); }
  std::unique_ptr<Window> MakeChangeMaterial() { return std::make_unique<ChangeMaterial>(WID_CHANGEMATERIALWND, "changematerial", "Change materials"); }
  std::unique_ptr<Window> MakeReform() { return std::make_unique<Reform>(WID_ITEMREFORMWND, "reform", "Reform equipment"); }
  std::unique_ptr<Window> MakeLapine() { return std::make_unique<Lapine<UILapineBoxWnd>>(WID_LAPINEBOXWND, "lapine", "Combine items"); }
  std::unique_ptr<Window> MakeLapineUpgrade() { return std::make_unique<Lapine<UILapineUpgradeBoxWnd>>(WID_LAPINEUPGRADEBOXWND, "lapineupgrade", "Upgrade item"); }
}
