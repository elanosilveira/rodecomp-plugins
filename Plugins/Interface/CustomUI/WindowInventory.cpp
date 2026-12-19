// Inventory (WID_ITEMWND): the items of g_session.m_inventoryItems not worn, in the game's four tabs (usable,
// equipment, etc. and favourites, as UIItemWnd::FilterItem sorts them with every filter on "all"), with icons and
// counts. Double click does what the game's double click does, right click opens the game's item description, a press
// starts the game's item drag (onto the shortcut bar, the equipment window, the ground...), and the tooltip shows the
// item's name and description. Weight and zeny are at the bottom.
#include "CustomUI.h"

#include "Client/Mode/ModeDragState.h"
#include "Client/Session/Session.h"
#include "Contents/Items/ItemInfo.h"
#include "Contents/Items/ItemType.h"
#include "UI/Window/UIWindowMgr.h"
#include "UI/Window/WindowId.h"

#include <string>
#include <vector>

namespace {
  enum Tab { kUsable, kEquipment, kMisc, kFavourite };

  Tab TabOf(const ITEM_INFO& item) {
    if (item.placeEtcTab != 0) {
      return kFavourite;
    }
    switch (item.itemType) {
    case TYPE_HEAL:
    case TYPE_SCHANGE:
    case TYPE_SPECIAL:
    case TYPE_CASH_POINT_ITEM:
      return kUsable;
    case TYPE_ARMOR:
    case TYPE_ARMORTM:
    case TYPE_ARMORTB:
    case TYPE_ARMORMB:
    case TYPE_ARMORTMB:
    case TYPE_WEAPON:
    case TYPE_BOW:
    case TYPE_BOTHHAND:
    case TYPE_GUN:
      return kEquipment;
    default:
      return kMisc;
    }
  }

  struct Slot {
    int index = 0;  // the item's inventory index (ITEM_INFO::itemIndex)
    std::string icon;
    int amount = 0;
    bool operator==(const Slot& o) const { return index == o.index && icon == o.icon && amount == o.amount; }
  };

  class Inventory final : public cui::Window {
  public:
    const char* Key() const override { return "inventory"; }
    int Id() const override { return WID_ITEMWND; }

    const char* Markup() const override {
      return R"RML(
<handle class="cui-title" move_target="#document"><span class="cui-title-text">Inventory</span>
  <div class="cui-title-buttons"><span class="cui-icon-button" data-event-click="close">&#215;</span></div></handle>
<div class="cui-tabs">
  <span class="cui-tab" data-class-selected="tab == 0" data-event-click="tab = 0">Usable</span>
  <span class="cui-tab" data-class-selected="tab == 1" data-event-click="tab = 1">Equip</span>
  <span class="cui-tab" data-class-selected="tab == 2" data-event-click="tab = 2">Etc</span>
  <span class="cui-tab" data-class-selected="tab == 3" data-event-click="tab = 3">Favorite</span>
</div>
<div class="cui-content">
  <div class="cui-grid">
    <div class="cui-empty" data-if="empty">No items in this tab</div>
    <div class="cui-slot" data-for="item : items" data-event-dblclick="use(item.index)" data-event-mousedown="press(item.index)"
      data-event-mouseover="hover(item.index)" data-event-mouseout="hover(0)"><img data-attr-src="item.icon"/><span
      class="cui-slot-count" data-if="item.amount > 1">{{item.amount}}</span></div>
  </div>
  <div class="cui-row cui-muted"><span>Weight {{weight}}</span><span class="cui-right">{{zeny}} z</span></div>
</div>
)RML";
    }

    void Bind(Rml::DataModelConstructor& c) override {
      if (auto s = c.RegisterStruct<Slot>()) {
        s.RegisterMember("index", &Slot::index);
        s.RegisterMember("icon", &Slot::icon);
        s.RegisterMember("amount", &Slot::amount);
      }
      c.RegisterArray<std::vector<Slot>>();
      c.Bind("items", &m_items);
      c.Bind("empty", &m_empty);
      c.Bind("tab", &m_tab);
      c.Bind("weight", &m_weight);
      c.Bind("zeny", &m_zeny);
      c.BindEventCallback("close", [](Rml::DataModelHandle, Rml::Event&, const Rml::VariantList&) {
        cui::Defer([] { g_windowMgr.CloseWindow(WID_ITEMWND); });
      });
      c.BindEventCallback("use", [](Rml::DataModelHandle, Rml::Event&, const Rml::VariantList& arguments) {
        const int index = arguments.empty() ? 0 : arguments[0].Get<int>();
        cui::Defer([index] { cui::ActivateItem(g_session.LookupClientItemByIdentity(static_cast<std::uint32_t>(index))); });
      });
      c.BindEventCallback("press", [](Rml::DataModelHandle, Rml::Event& event, const Rml::VariantList& arguments) {
        const int index = arguments.empty() ? 0 : arguments[0].Get<int>();
        const int button = event.GetParameter<int>("button", 0);
        cui::Defer([index, button] {
          const ITEM_INFO item = g_session.LookupClientItemByIdentity(static_cast<std::uint32_t>(index));
          if (button == 1) {
            cui::DescribeItem(item);
          } else if (button == 0) {
            cui::DragItem(DRAG_ITEM_INVENTORY, item, -1);
          }
        });
      });
      c.BindEventCallback("hover", [this](Rml::DataModelHandle, Rml::Event&, const Rml::VariantList& arguments) {
        m_hovered = arguments.empty() ? 0 : arguments[0].Get<int>();
      });
    }

    void Update(Rml::DataModelHandle h) override {
      // The list changes rarely: compare a hash of what is shown before building it.
      cui::Hash hash;
      hash.Add(static_cast<std::uint64_t>(m_tab));
      // Worn items are not in m_inventoryItems (the game moves them to the equipment slots), so every entry is shown,
      // as UIItemWnd::FilterItem does. A card's wearLocation holds where it can be inserted, not where it is worn.
      for (const ITEM_INFO& item : g_session.m_inventoryItems) {
        if (TabOf(item) == m_tab) {
          hash.Add(item.itemIndex);
          hash.Add(static_cast<std::uint64_t>(item.quantity));
          hash.Add(item.itemId);
          hash.Add(item.identified);
        }
      }
      if (hash.value != m_hash) {
        m_hash = hash.value;
        m_items.clear();
        for (const ITEM_INFO& item : g_session.m_inventoryItems) {
          if (TabOf(item) == m_tab) {
            m_items.push_back({static_cast<int>(item.itemIndex), cui::ItemIcon(item), item.quantity});
          }
        }
        h.DirtyVariable("items");
        cui::Set(h, "empty", m_empty, m_items.empty());
      }
      cui::Set(h, "weight", m_weight, std::to_string(g_session.m_weight) + " / " + std::to_string(g_session.m_maxWeight));
    cui::Set(h, "zeny", m_zeny, cui::Grouped(g_session.m_zeny));
      if (m_hovered != 0) {
        const ITEM_INFO item = g_session.LookupClientItemByIdentity(static_cast<std::uint32_t>(m_hovered));
        if (item.itemIndex != 0) {
          cui::Hover(cui::ItemTitle(item), cui::ItemDescription(item));
        }
      }
    }

  private:
    std::vector<Slot> m_items;
    bool m_empty = true;
    std::uint64_t m_hash = 0;
    int m_tab = kUsable;
    int m_hovered = 0;
    std::string m_weight, m_zeny;
  };
}

std::unique_ptr<cui::Window> cui::MakeInventory() {
  return std::make_unique<Inventory>();
}
