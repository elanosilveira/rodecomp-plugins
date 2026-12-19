#include "Controls.h"
#include "Client/Session/Session.h"
#include "Client/Mode/ModeDragState.h"
#include "Contents/Items/ItemInfo.h"
#include "UI/Acceptance/UIJoinPartyAcceptWnd.h"
#include "UI/Buttons/UIRadioButton.h"
#include "UI/Edit/UIEditCtrl.h"
#include "UI/Exchange/UIExchangeUI.h"
#include "UI/Items/UIItemStoreComboBox.h"
#include "UI/Items/UIItemStoreFindWnd.h"
#include "UI/Items/UIItemStoreSubWnd.h"
#include "UI/Items/UIItemStoreWnd.h"
#include "UI/Shop/UIMerchantItemWnd.h"
#include "UI/Text/UIStaticTextControl.h"
#include "UI/Text/UITextViewer.h"
#include "UI/Window/UIEnums.h"
#include "UI/Window/UIWindowMgr.h"
#include "UI/Window/WindowId.h"

namespace {
  using namespace cui;
  using std::to_string;

  template<class Items>
  void HashItems(Hash& hash, const Items& items) {
    for (const auto& item : items) {
      hash.Add(item.itemIndex); hash.Add(item.itemId); hash.Add(item.quantity);
      hash.Add(item.identified); hash.Add(item.refiningLevel); hash.Add(item.grade);
      for (auto card : item.cards) hash.Add(card);
      for (int i = 0; i < item.optionCount; ++i) {
        hash.Add(item.options[i].id); hash.Add(item.options[i].value); hash.Add(item.options[i].parameter);
      }
    }
  }

  class TradeRequest final : public ControlsWindow {
  public:
    TradeRequest() : ControlsWindow(WID_EXCHANGEACCEPTWND, "tradeRequest", "Trade invitation") {}
    std::uint64_t Stamp(UIWindow& window) const override {
      Hash hash;
      for (const auto& line : static_cast<UIExchangeAcceptWnd&>(window).viewer->lines) hash.Add(line);
      return hash.value;
    }
    void Build(Controls& c, UIWindow& window) override {
      for (const auto& line : static_cast<UIExchangeAcceptWnd&>(window).viewer->lines) c.Rich(RichText(line.c_str()));
      c.BeginActions();
      c.Button("Decline", Command(ID_CANCEL));
      c.Primary("Accept", Command(ID_OK));
      c.EndActions();
    }
  };

  // One item of an offer as a row: icon, name, amount. Dragging the row back is not possible in the game (an offered
  // item stays until the trade is cancelled), so the row only describes the item.
  void OfferRow(Controls& c, const ITEM_INFO& item) {
    c.Raw("<div class='trade-row'>");
    c.Item(item);
    c.Raw("<div class='trade-name'>" + Rml::StringUtilities::EncodeRml(ItemTitle(item)) + "</div>");
    if (item.quantity > 1) c.Raw("<div class='trade-qty'>\xC3\x97" + to_string(item.quantity) + "</div>");
    c.Raw("</div>");
  }

  class Trade final : public ControlsWindow {
  public:
    // The original's two columns side by side (yours left, the partner's right), so both offers compare at a glance.
    Trade() : ControlsWindow(WID_EXCHANGEUI, "trade", "Trade", 560) {}
    std::uint64_t Stamp(UIWindow& window) const override {
      auto& w = static_cast<CUIExchangeUI&>(window);
      Hash h;
      h.Add(w.partnerText->text); h.Add(w.logCheckBox->checked);
      h.Add(w.firstList->layoutFlag); h.Add(w.secondList->layoutFlag);
      h.Add(w.lockButton->disabled); h.Add(w.tradeButton->disabled); h.Add(w.cancelButton->disabled);
      h.Add(g_session.exchangeMoney); h.Add(g_session.otherExchangeMoney); h.Add(g_session.m_zeny);
      HashItems(h, g_session.m_exchangeItems); HashItems(h, g_session.m_itemSlots);
      return h.value;
    }
    bool DropPosition(int& x, int& y) const override {
      x = 20; y = 60;
      auto* w = static_cast<CUIExchangeUI*>(Lookup(Id()));
      return w && !w->firstList->layoutFlag && !w->lockButton->disabled;
    }
    void Build(Controls& c, UIWindow& window) override {
      auto& w = static_cast<CUIExchangeUI&>(window);
      const bool mineLocked = w.firstList->layoutFlag, theirsLocked = w.secondList->layoutFlag;
      const bool editing = !mineLocked && !w.lockButton->disabled;
      const std::string partner = ToUtf8(w.partnerText->text.c_str());
      // A column per side, the same shape for both (common region, similarity): heading with the side's state as a
      // badge, its items as named rows, its zeny at the bottom.
      const auto column = [&](const std::string& who, const auto& items, int zeny, bool locked, bool mine) {
        c.Raw(std::string("<div class='trade-col") + (locked ? " locked" : "") + "'>");
        c.Raw("<div class='trade-head'><div class='trade-who'>" + Rml::StringUtilities::EncodeRml(who) + "</div>");
        c.Raw(std::string("<div class='trade-badge") + (locked ? " locked'>Locked" : "'>Choosing") + "</div></div>");
        c.Raw("<div class='trade-items'>");
        bool any = false;
        for (const auto& item : items) if (item.quantity > 0) { OfferRow(c, item); any = true; }
        if (!any) c.Raw(std::string("<div class='trade-empty'>") +
                        (mine && editing ? "Drag items here from your inventory" : "No items") + "</div>");
        c.Raw("</div><div class='trade-zeny'><span class='trade-z'>Zeny</span>");
        if (mine && editing) {
          c.Raw("<div class='trade-zeny-field'>");
          c.Field("money", "", "0", 10, FieldType::Number);
          c.Raw("</div>");
        } else {
          c.Raw("<span class='trade-zeny-value'>" + Grouped(zeny) + "</span>");
        }
        c.Raw("</div>");
        if (mine && editing) c.Raw("<div class='trade-have'>You have " + Grouped(g_session.m_zeny) + " z</div>");
        c.Raw("</div>");
      };
      c.Raw("<div class='trade-cols'>");
      column("You", g_session.m_exchangeItems, g_session.exchangeMoney, mineLocked, true);
      column(partner.empty() ? "Partner" : partner, g_session.m_itemSlots, g_session.otherExchangeMoney, theirsLocked, false);
      c.Raw("</div>");

      // What happens next, in one line, and one primary action for the current step (goal gradient, Hick's law).
      const bool canTrade = mineLocked && theirsLocked && !w.tradeButton->disabled;
      c.Raw("<div class='trade-hint'>" + std::string(
              editing ? "Add items and zeny, then lock your offer."
              : !theirsLocked ? "Your offer is locked. Waiting for " + Rml::StringUtilities::EncodeRml(partner) + " to lock theirs."
              : canTrade ? "Both offers are locked. Check them, then trade."
              : "Waiting for " + Rml::StringUtilities::EncodeRml(partner) + " to confirm.") + "</div>");
      c.BeginActions();
      c.Check("Screenshot on trade", w.logCheckBox->checked, [](UIWindow& window) {
        auto* box = static_cast<CUIExchangeUI&>(window).logCheckBox;
        box->checked = !box->checked;
        box->onCheck(box->checked);
      });
      c.Gap();
      c.Button("Cancel", [](UIWindow& window) {
        auto* button = static_cast<CUIExchangeUI&>(window).cancelButton;
        if (!button->disabled) button->onClick();
      }, !w.cancelButton->disabled);
      if (editing) {
        c.Primary("Lock offer", [this](UIWindow& window) {
          auto& trade = static_cast<CUIExchangeUI&>(window);
          if (trade.lockButton->disabled || trade.firstList->layoutFlag) return;
          const auto amount = Value("money");
          trade.zenyEdit->SetText(amount.empty() ? "0" : amount);
          trade.lockButton->onClick();
        });
      } else {
        c.Primary("Trade", [](UIWindow& window) {
          auto& trade = static_cast<CUIExchangeUI&>(window);
          if (trade.firstList->layoutFlag && trade.secondList->layoutFlag && !trade.tradeButton->disabled) trade.tradeButton->onClick();
        }, canTrade);
      }
      c.EndActions();
    }
  };

  constexpr const char* categories[] = {"Usable", "Cash", "Armor", "Weapons", "Costume", "Ammo", "Cards", "Other"};
  class Store final : public ControlsWindow {
  public:
    using ControlsWindow::ControlsWindow;
    std::uint64_t Stamp(UIWindow& window) const override {
      Hash h;
      if (Id() == WID_ITEMSTOREWND) {
        auto& store = static_cast<UIItemStoreWnd&>(window);
        h.Add(store.m_itemCount); h.Add(store.m_capacity); h.Add(store.m_hideCapacity); h.Add(store.m_sortMode);
        h.Add(g_session.m_itemAscendingOrder); h.Add(g_session.m_itemDescendingOrder);
        for (auto* tab : store.m_tabWindows) h.Add(tab && tab->geometry.visible);
      } else if (Id() == WID_MERCHANTITEMWND) {
        h.Add(g_session.cartWeight); h.Add(g_session.cartMaxWeight); h.Add(g_session.cartCount); h.Add(g_session.cartMaxCount);
      } else if (Id() == WID_ITEMSTOREFINDWND) h.Add(static_cast<UIItemStoreFindWnd&>(window).statusText);
      HashItems(h, static_cast<UIItemBaseWnd&>(window).items);
      return h.value;
    }
    void Build(Controls& c, UIWindow& window) override {
      const bool cart = Id() == WID_MERCHANTITEMWND;
      if (Id() == WID_ITEMSTOREWND) {
        auto& store = static_cast<UIItemStoreWnd&>(window);
        if (!store.m_hideCapacity) c.Progress("Slots", store.m_itemCount, store.m_capacity);
        const auto find = [this](UIWindow& w) {
          auto& store = static_cast<UIItemStoreWnd&>(w);
          const auto query = FromUtf8(Value("query"));
          if (query.size() > static_cast<unsigned>(store.searchEdit->maximum)) return;
          store.searchEdit->SetText(query.c_str());
          Command(query.empty() ? ID_OPEN_ITEM_STORE_FIND : ID_FIND)(w);
        };
        // Search on one line: the field takes the width, Find sits at its end.
        c.Raw("<div class='st-search'>");
        c.Field("query", "", ToUtf8(store.searchEdit->Text()), store.searchEdit->maximum, FieldType::Text, find);
        c.Button("Find", find);
        c.Raw("</div>");
        // The category tabs wrap onto a second line instead of running off the window.
        c.Raw("<div class='st-tabs'>");
        for (int i = 0; i < 8; ++i) c.Tab(categories[i], store.m_sortMode == i, Message(UM_TAB, i));
        c.Raw("</div><div class='st-sort'><span class='st-sort-label'>Sort</span>");
        const int order = g_session.m_itemAscendingOrder ? 1 : g_session.m_itemDescendingOrder ? 2 : 0;
        for (int i = 0; i < 3; ++i) c.Tab(i == 0 ? "Default" : i == 1 ? "A-Z" : "Z-A", order == i, [i](UIWindow& window) {
          auto& w = static_cast<UIItemStoreWnd&>(window);
          w.sortCombo->Select(i);
          w.SendMsg(w.sortCombo, UM_COMBOBOX_SELECTED, i, 0, 0, 0);
        });
        c.Raw("</div>");
        // Rarely used: opening a category in its own window. Kept, but out of the main path (progressive disclosure).
        bool any = false;
        for (int i = 0; i < 8; ++i) any = any || store.tabs[i];
        if (any) {
          c.Raw("<div class='st-split'><span class='st-sort-label'>Own window</span>");
          for (int i = 0; i < 8; ++i) if (store.tabs[i]) {
            c.Check(categories[i], store.m_tabWindows[i] && store.m_tabWindows[i]->geometry.visible, [i](UIWindow& window) {
              auto& w = static_cast<UIItemStoreWnd&>(window);
              w.SetTabChecked(i, !(w.m_tabWindows[i] && w.m_tabWindows[i]->geometry.visible));
            });
          }
          c.Raw("</div>");
        }
      } else if (cart) {
        c.Progress("Slots", g_session.cartCount, g_session.cartMaxCount);
        c.Progress("Weight", g_session.cartWeight, g_session.cartMaxWeight);
      } else if (Id() == WID_ITEMSTOREFINDWND) {
        auto& w = static_cast<UIItemStoreFindWnd&>(window);
        c.Label(ToUtf8(w.searchText.c_str())); c.Rich(RichText(w.statusText.c_str()));
      } else c.Rich(RichText(static_cast<UIItemStoreSubWnd&>(window).footerText.c_str()));
      // The items first, the window's Close last (the title bar has one too).
      const auto& items = static_cast<UIItemBaseWnd&>(window).items;
      c.Raw("<div class='st-items'>");
      if (items.empty()) c.Raw("<div class='st-empty'>No items here. Drag items from your inventory.</div>");
      for (const auto& item : items) c.Item(item, {}, cart ? DRAG_ITEM_MERCHANT_INVENTORY : DRAG_ITEM_STORAGE);
      c.Raw("</div>");
      c.BeginActions();
      if (cart || Id() == WID_ITEMSTOREWND || Id() == WID_ITEMSTOREFINDWND) c.Button("Close", Command(ID_CLOSE));
      else c.Button("Close", [](UIWindow& window) {
        if (auto* store = g_windowMgr.itemStoreWnd) store->SetTabChecked(static_cast<UIItemStoreSubWnd&>(window).tabIndex, false);
      });
      c.EndActions();
    }
  };
}

namespace cui {
  std::string TradeSheet() {
    return R"RCSS(
/* Storage and cart: a search line, wrapping tabs, then the items. */
.st-search { display: flex; flex-direction: row; align-items: center; margin-bottom: 6dp; }
.st-search .cc-field { flex: 1 1 0dp; min-width: 0; margin: 0 6dp 0 0; }
.st-search .cc-button { flex: 0 0 auto; margin: 0; }
.st-tabs, .st-sort, .st-split { display: flex; flex-direction: row; flex-wrap: wrap; align-items: center; margin-bottom: 4dp; }
.st-tabs .cui-tab, .st-sort .cui-tab { flex: 0 0 auto; }
.st-sort-label { flex: 0 0 auto; margin-right: 6dp; color: #MUTED; font-size: 12dp; }
.st-split .cc-check { flex: 0 0 auto; }
.st-items { display: block; min-height: 120dp; max-height: 40vh; overflow-y: auto; margin-top: 4dp; padding: 4dp;
  border-radius: 6dp; background-color: #TRACK; }
.st-empty { display: block; padding: 40dp 8dp; text-align: center; color: #MUTED; }
.cui-trade .trade-cols { display: flex; flex-direction: row; }
.cui-trade .trade-col { display: flex; flex-direction: column; flex: 1 1 0dp; min-width: 0dp; margin: 0 4dp;
  padding: 8dp; border-radius: 6dp; background-color: #TRACK; border: 1dp #BORDER; }
.cui-trade .trade-col.locked { border-color: #ACCENT; }
.cui-trade .trade-head { display: flex; flex-direction: row; align-items: center; margin-bottom: 6dp; }
.cui-trade .trade-who { flex: 1 1 0dp; min-width: 0dp; font-weight: bold; white-space: nowrap; overflow: hidden;
  text-overflow: ellipsis; }
.cui-trade .trade-badge { flex: 0 0 auto; padding: 1dp 8dp; border-radius: 9dp; font-size: 12dp; color: #MUTED;
  background-color: #PANEL; }
.cui-trade .trade-badge.locked { color: #TEXT; background-color: #ACCENT; }
.cui-trade .trade-items { display: block; height: 176dp; overflow-y: auto; }
.cui-trade .trade-row { display: flex; flex-direction: row; align-items: center; height: 36dp; }
.cui-trade .trade-row .cui-slot { flex: 0 0 auto; margin: 0 8dp 0 0; }
.cui-trade .trade-name { flex: 1 1 0dp; min-width: 0dp; white-space: nowrap; overflow: hidden; text-overflow: ellipsis; }
.cui-trade .trade-qty { flex: 0 0 auto; margin-left: 6dp; color: #MUTED; }
.cui-trade .trade-empty { display: block; padding: 56dp 8dp 0 8dp; text-align: center; color: #MUTED; }
.cui-trade .trade-zeny { display: flex; flex-direction: row; align-items: center; height: 28dp; margin-top: 6dp;
  padding-top: 6dp; border-top: 1dp #BORDER; }
.cui-trade .trade-z { flex: 0 0 auto; margin-right: 8dp; color: #MUTED; }
.cui-trade .trade-zeny-value { flex: 1 1 0dp; text-align: right; font-weight: bold; color: #f2c94c; }
.cui-trade .trade-zeny-field { flex: 1 1 0dp; min-width: 0dp; }
.cui-trade .trade-zeny-field input { width: 100%; text-align: right; }
.cui-trade .trade-have { display: block; margin-top: 3dp; text-align: right; font-size: 12dp; color: #MUTED; }
.cui-trade .trade-hint { display: block; margin: 10dp 4dp 6dp 4dp; color: #MUTED; }
)RCSS";
  }
  std::unique_ptr<Window> MakeTrade() { return std::make_unique<Trade>(); }
  std::unique_ptr<Window> MakeTradeRequest() { return std::make_unique<TradeRequest>(); }
  std::unique_ptr<Window> MakeCart() { return std::make_unique<Store>(WID_MERCHANTITEMWND, "cart", "Pushcart"); }
  std::unique_ptr<Window> MakeStorage() { return std::make_unique<Store>(WID_ITEMSTOREWND, "storage", "Storage"); }
  std::unique_ptr<Window> MakeStorageFind() { return std::make_unique<Store>(WID_ITEMSTOREFINDWND, "storageFind", "Storage search"); }
#define STORAGE_TAB(n) std::unique_ptr<Window> MakeStorage##n() { return std::make_unique<Store>(WID_ITEMSTORESUBWND_TAB_##n, "storage" #n, categories[n], 270); }
  STORAGE_TAB(0) STORAGE_TAB(1) STORAGE_TAB(2) STORAGE_TAB(3)
  STORAGE_TAB(4) STORAGE_TAB(5) STORAGE_TAB(6) STORAGE_TAB(7)
#undef STORAGE_TAB
}
