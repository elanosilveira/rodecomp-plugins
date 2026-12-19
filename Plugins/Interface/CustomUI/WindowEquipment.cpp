// Equipment (WID_EQUIPWND): the ten worn slots of g_session.equippedItems (or costumeItems on the costume tab) around
// the character, in UIEquipWnd's row order (head, armour, hands, garment, shoes, accessories). Double click
// takes an item off (MM_TAKE_OFF_EQUIP, UIEquipWnd::OnLBtnDblClk); a press starts the game's equipment drag; an
// inventory item dropped on the window is equipped by the game window's own DragAndDrop (Plugin.cpp).
#include "CustomUI.h"

#include "Client/Mode/CGameMode.h"
#include "Client/Mode/ModeDragState.h"
#include "Client/Mode/ModeMessage.h"
#include "Client/Mode/ModeMgr.h"
#include "Client/Session/Session.h"
#include "Contents/CombatTypes.h"
#include "Contents/Items/ItemInfo.h"
#include "Render/Renderer.h"
#include "UI/Acceptance/AcceptanceEnums.h"
#include "UI/Items/UIEquipWnd.h"
#include "UI/Lists/UITabControl.h"
#include "UI/Login/FuncDrawWNDChar.h"
#include "UI/Window/UIWindowMgr.h"
#include "UI/Window/WindowId.h"

#include <algorithm>
#include <cmath>
#include <string>
#include <vector>

namespace {
  // equippedItems is indexed by the bit of the location (CSession::GetEquipSlots): 0 lower head, 1 right hand,
  // 2 garment, 3 right accessory, 4 armour, 5 left hand, 6 shoes, 7 left accessory, 8 upper head, 9 middle head.
  constexpr int kLeft[] = {8, 0, 1, 2, 3};
  constexpr int kRight[] = {9, 4, 5, 6, 7};
  constexpr const char* kSlotNames[10] = {"Lower", "Weapon", "Garment", "Accessory", "Armor", "Shield", "Shoes", "Accessory", "Upper", "Middle"};

  class EquipmentPreview final : public Rml::Element {
  public:
    using Element::Element;
    void OnRender() override {
      auto* window = g_windowMgr.equipWnd;
      const auto size = GetBox().GetSize();
      if (!window || !g_modeMgr.GetGameMode() || !g_session.m_hotkeyScript || size.x <= 0 || size.y <= 0) return;

      // Use the active page's look and the same animation clock and layer order as UIEquipWnd::Paint. The overlay
      // path builds frame-pool quads instead of baking the character into the hidden window's bitmap.
      window->RefreshLook();
      auto& overlays = window->m_overlayPrimitives;
      const auto start = overlays.size();
      FuncDrawWNDChar(window, 0, 0, static_cast<unsigned char>(window->GetSex()), static_cast<short>(window->GetJob()),
                      window->GetJob(), static_cast<short>(window->GetCostumeJob()), static_cast<short>(window->GetHead()),
                      static_cast<short>(window->GetUpperHeadgear()), static_cast<short>(window->GetMiddleHeadgear()),
                      static_cast<short>(window->GetLowerHeadgear()), window->robeId, 0, g_session.madogearType,
                      window->bodyStyle, window->headPalette, GetAttribute<int>("facing", 0) & 7, 0, window->m_updateTick).Draw(true);
      if (overlays.size() == start) return;

      // Keep the feet still for ordinary poses. Expand the frame for large headwear and robes without stretching
      // the sprite. Only submit our new overlays; FlushPrimitives would consume unrelated native overlays too.
      const auto first = g_renderer->noDepthAlphaQueue.size();
      const float x = static_cast<float>(window->geometry.x), y = static_cast<float>(window->geometry.y);
      float left = x - 40, right = x + 40, top = y - 100, bottom = y + 12;
      for (auto i = start; i < overlays.size(); ++i) {
        for (const auto& p : overlays[i]->quad) {
          left = std::min(left, p.x);
          right = std::max(right, p.x);
          top = std::min(top, p.y);
          bottom = std::max(bottom, p.y);
        }
        g_renderer->Submit(overlays[i], RSF_ALPHA | RSF_NO_DEPTH);
      }
      overlays.resize(start);
      const float scale = 0.94f * std::min(size.x / (right - left), size.y / (bottom - top));
      const float width = size.x / scale, height = size.y / scale;
      cui::FitMapLayer(*this, first, (left + right - width) * 0.5f, (top + bottom - height) * 0.5f, width, height);
    }
  };

  struct Slot {
    int slot = -1;  // index in equippedItems / costumeItems, -1 the ammunition
    int index = 0;  // the worn item's inventory index, 0 empty
    std::string label, name, icon;
    bool operator==(const Slot& o) const { return slot == o.slot && index == o.index && label == o.label && name == o.name && icon == o.icon; }
  };

  class Equipment final : public cui::Window {
  public:
    const char* Key() const override { return "equipment"; }
    int Id() const override { return WID_EQUIPWND; }

    const char* Markup() const override {
      return R"RML(
<handle class="cui-title" move_target="#document"><span class="cui-title-text">Equipment</span>
  <div class="cui-title-buttons"><span class="cui-icon-button" data-event-click="close">&#215;</span></div></handle>
<div class="cui-tabs">
  <span class="cui-tab" data-class-selected="!costume" data-event-click="tab(0)">Equipment</span>
  <span class="cui-tab" data-class-selected="costume" data-event-click="tab(1)">Costume</span>
  <div class="cui-equip equip-ammo" data-if="!costume" data-class-filled="ammo.index" data-event-dblclick="off(-1)"
    data-event-mousedown="press(-1)" data-event-mouseover="hover(-1)" data-event-mouseout="hover(-2)">
    <div class="cui-slot"><img data-if="ammo.index" data-attr-src="ammo.icon"/></div>
    <div class="cui-equip-text"><div class="cui-muted">Ammo</div><div>{{ammo.name}}</div></div>
  </div>
</div>
<div class="cui-content equip-layout">
  <div class="equip-column equip-left">
    <div class="cui-equip" data-for="s : left" data-class-filled="s.index" data-event-dblclick="off(s.slot)" data-event-mousedown="press(s.slot)"
      data-event-mouseover="hover(s.slot)" data-event-mouseout="hover(-2)"><div class="cui-slot"><img data-if="s.index" data-attr-src="s.icon"/></div><div
      class="cui-equip-text"><div class="cui-muted">{{s.label}}</div><div>{{s.name}}</div></div></div>
  </div>
  <div class="equip-preview">
    <equipment-preview data-attr-facing="facing" data-event-dragstart="rotate" data-event-drag="rotate"/>
    <div class="equip-turn"><span class="cui-icon-button" data-event-click="turn(1)">&#8249;</span>
      <span class="cui-muted">Drag to turn</span><span class="cui-icon-button" data-event-click="turn(-1)">&#8250;</span></div>
  </div>
  <div class="equip-column">
    <div class="cui-equip" data-for="s : right" data-class-filled="s.index" data-event-dblclick="off(s.slot)" data-event-mousedown="press(s.slot)"
      data-event-mouseover="hover(s.slot)" data-event-mouseout="hover(-2)"><div class="cui-slot"><img data-if="s.index" data-attr-src="s.icon"/></div><div
      class="cui-equip-text"><div class="cui-muted">{{s.label}}</div><div>{{s.name}}</div></div></div>
  </div>
</div>
)RML";
    }

    void Bind(Rml::DataModelConstructor& c) override {
      static Rml::ElementInstancerGeneric<EquipmentPreview> instancer;
      Rml::Factory::RegisterElementInstancer("equipment-preview", &instancer);
      if (auto s = c.RegisterStruct<Slot>()) {
        s.RegisterMember("slot", &Slot::slot);
        s.RegisterMember("index", &Slot::index);
        s.RegisterMember("label", &Slot::label);
        s.RegisterMember("name", &Slot::name);
        s.RegisterMember("icon", &Slot::icon);
      }
      c.RegisterArray<std::vector<Slot>>();
      c.Bind("left", &m_left);
      c.Bind("right", &m_right);
      c.Bind("ammo", &m_ammo);
      c.Bind("costume", &m_costume);
      c.Bind("facing", &m_facing);
      c.BindEventCallback("tab", [](Rml::DataModelHandle, Rml::Event&, const Rml::VariantList& args) {
        cui::Defer([page = args.front().Get<int>()] {
          if (auto* w = g_windowMgr.equipWnd; w && w->m_page != page) w->m_tabs->SelectTab(page);
        });
      });
      c.BindEventCallback("turn", [this](Rml::DataModelHandle h, Rml::Event&, const Rml::VariantList& args) {
        cui::Set(h, "facing", m_facing, (m_facing + args.front().Get<int>()) & 7);
      });
      c.BindEventCallback("rotate", [this](Rml::DataModelHandle h, Rml::Event& e, const Rml::VariantList&) {
        const float x = e.GetUnprojectedMouseScreenPos().x;
        if (e == Rml::EventId::Dragstart) {
          m_dragX = x;
          m_dragFacing = m_facing;
        } else {
          // UIPreviewEquipWnd advances the eight idle directions to the left, not the right.
          const int steps = static_cast<int>(std::round((m_dragX - x) / (22 * cui::g_settings.scale)));
          cui::Set(h, "facing", m_facing, (m_dragFacing + steps) & 7);
        }
      });
      c.BindEventCallback("close", [](Rml::DataModelHandle, Rml::Event&, const Rml::VariantList&) {
        cui::Defer([] { g_windowMgr.CloseWindow(WID_EQUIPWND); });
      });
      c.BindEventCallback("off", [this](Rml::DataModelHandle, Rml::Event&, const Rml::VariantList& arguments) {
        const int slot = arguments.empty() ? -2 : arguments[0].Get<int>();
        const bool costume = m_costume;
        cui::Defer([slot, costume] {
          const ITEM_INFO item = Worn(slot, costume);
          if (item.itemIndex == 0) {
            return;
          }
          if (CGameMode* mode = g_modeMgr.GetGameMode()) {
            const int at = slot < 0 ? EQUIP_SLOT_AMMO : std::get<0>(g_session.GetEquipSlots(static_cast<int>(item.wearLocation)));
            mode->SendMsg(MM_TAKE_OFF_EQUIP, at, costume ? 1 : 0, 0, 0);
          }
        });
      });
      c.BindEventCallback("press", [this](Rml::DataModelHandle, Rml::Event& event, const Rml::VariantList& arguments) {
        const int slot = arguments.empty() ? -2 : arguments[0].Get<int>();
        const int button = event.GetParameter<int>("button", 0);
        const bool costume = m_costume;
        cui::Defer([slot, button, costume] {
          const ITEM_INFO item = Worn(slot, costume);
          if (item.itemIndex == 0) {
            return;
          }
          if (button == 1) {
            cui::DescribeItem(item);
          } else if (button == 0 && item.quantity > 0) {
            const int at = slot < 0 ? EQUIP_SLOT_AMMO : std::get<0>(g_session.GetEquipSlots(static_cast<int>(item.wearLocation)));
            cui::DragItem(costume ? DRAG_ITEM_EQUIP_COSTUME : DRAG_ITEM_EQUIP, item, at);
          }
        });
      });
      c.BindEventCallback("hover", [this](Rml::DataModelHandle, Rml::Event&, const Rml::VariantList& arguments) {
        m_hovered = arguments.empty() ? -2 : arguments[0].Get<int>();
      });
    }

    void OnHide() override { m_hovered = -2; }

    void Update(Rml::DataModelHandle h) override {
      auto* window = g_windowMgr.equipWnd;
      if (!window) return;
      cui::Set(h, "costume", m_costume, window->m_page == EQUIPMENT_PAGE_COSTUME);
      cui::Hash hash;
      hash.Add(m_costume);
      const auto& items = m_costume ? g_session.costumeItems : g_session.equippedItems;
      for (const auto& item : items) {
        hash.Add(item.itemIndex);
        if (!item.itemIndex) continue;
        hash.Add(item.itemId);
        hash.Add(item.refiningLevel);
        hash.Add(item.quantity);
        hash.Add(item.sprite);
      }
      if (hash.value != m_hash) {
        m_hash = hash.value;
        Fill(m_left, kLeft);
        Fill(m_right, kRight);
        h.DirtyVariable("left");
        h.DirtyVariable("right");
      }
      if (!m_costume) {
        const ITEM_INFO item = Worn(-1, false);
        cui::Hash ammo;
        ammo.Add(item.itemIndex);
        ammo.Add(item.itemId);
        ammo.Add(item.refiningLevel);
        ammo.Add(item.quantity);
        if (ammo.value != m_ammoHash) {
          m_ammoHash = ammo.value;
          m_ammo.index = static_cast<int>(item.itemIndex);
          m_ammo.name = item.itemIndex ? cui::ToUtf8(item.DisplayName(0).c_str()) + " x" + std::to_string(item.quantity) : "";
          m_ammo.icon = item.itemIndex ? cui::ItemIcon(item) : "";
          h.DirtyVariable("ammo");
        }
      }
      if (m_hovered != -2) {
        const ITEM_INFO item = Worn(m_hovered, m_costume);
        if (item.itemIndex != 0) {
          cui::Hover(cui::ItemTitle(item), cui::ItemDescription(item));
        }
      }
    }

  private:
    // The item worn in `slot` (-1 the ammunition), an empty ITEM_INFO when none.
    static ITEM_INFO Worn(int slot, bool costume) {
      if (slot == -1) {
        return costume || g_session.equippedArrowIndex == 0 ? ITEM_INFO(0) : g_session.LookupClientItemByIdentity(g_session.equippedArrowIndex);
      }
      if (slot < 0 || slot >= 10) {
        return ITEM_INFO(0);
      }
      const ITEM_INFO& item = (costume ? g_session.costumeItems : g_session.equippedItems)[slot];
      return item.itemIndex != 0 && item.quantity > 0 ? item : ITEM_INFO(0);
    }

    template <size_t N>
    void Fill(std::vector<Slot>& column, const int (&slots)[N]) {
      column.clear();
      // A two-handed weapon or a multi-slot headgear fills several slots and shows in each, as in the game's window.
      for (const int slot : slots) {
        Slot s;
        s.slot = slot;
        s.label = kSlotNames[slot];
        const ITEM_INFO item = Worn(slot, m_costume);
        if (item.itemIndex != 0) {
          s.index = static_cast<int>(item.itemIndex);
          s.name = cui::ToUtf8(item.DisplayName(0).c_str());
          s.icon = cui::ItemIcon(item);
        }
        column.push_back(std::move(s));
      }
    }

    std::vector<Slot> m_left, m_right;
    Slot m_ammo;
    std::uint64_t m_ammoHash = 0;
    int m_facing = 0, m_dragFacing = 0;
    float m_dragX = 0;
    std::uint64_t m_hash = 0;
    bool m_costume = false;
    int m_hovered = -2;
  };
}

std::unique_ptr<cui::Window> cui::MakeEquipment() {
  return std::make_unique<Equipment>();
}

std::string cui::EquipmentSheet() {
  return R"(
.cui-equipment { width: 558dp; }
.cui-equipment .cui-tabs { position: relative; height: 34dp; padding: 8dp 10dp 0; }
.cui-equipment .cui-tab { line-height: 34dp; }
.equip-layout { display: flex; gap: 8dp; }
.equip-column { flex: 1 1 0dp; min-width: 0; }
.cui-equipment .cui-equip { display: flex; align-items: center; gap: 6dp; height: 44dp; border-radius: 5dp; cursor: auto; }
.cui-equipment .cui-equip.filled { cursor: pointer; }
.cui-equipment .cui-equip.filled:active { background-color: #ACCENT44; }
.cui-equipment .cui-slot { flex-shrink: 0; pointer-events: none; }
.cui-equipment .cui-equip-text { display: block; flex: 1 1 0dp; min-width: 0; margin-left: 0; pointer-events: none; }
.equip-left .cui-equip { flex-direction: row-reverse; text-align: right; }
.cui-equipment .equip-ammo { position: absolute; right: 10dp; top: 2dp; width: 32%; height: 38dp; }
.equip-preview { width: 164dp; flex-shrink: 0; height: 226dp; background-color: #TRACK; border: 1dp #BORDER; border-radius: 7dp; }
.equip-preview:hover { border-color: #ACCENT; }
equipment-preview { display: block; height: 190dp; drag: drag; cursor: move; border-radius: 6dp; }
equipment-preview:hover { background-color: #HOVER; }
equipment-preview:active { background-color: #ACCENT22; }
.equip-turn { display: flex; align-items: center; justify-content: space-between; padding: 2dp 4dp; }
.equip-turn .cui-icon-button { margin: 0; width: 32dp; height: 32dp; line-height: 32dp; font-size: 20dp; background-color: #TITLE; }
.equip-turn .cui-icon-button:hover { background-color: #ACCENT66; }
.equip-turn .cui-icon-button:active { background-color: #ACCENT; }
)";
}
