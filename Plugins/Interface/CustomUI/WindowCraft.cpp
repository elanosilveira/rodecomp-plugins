#include "Controls.h"
#include "Client/Mode/CGameMode.h"
#include "Client/Mode/ModeMessage.h"
#include "Client/Mode/ModeMgr.h"
#include "Client/Session/Session.h"
#include "Contents/Items/ItemInfo.h"
#include "Contents/Tables/MessageTable.h"
#include "Resource/MSGSTRINGID.h"
#include "UI/Edit/UICandidateWnd.h"
#include "UI/Edit/UIEditCtrl.h"
#include "UI/Items/UIItemIdentifyWnd.h"
#include "UI/Items/UIItemRepairWnd.h"
#include "UI/Items/UIMakeTargetListWnd.h"
#include "UI/Items/UIMakeTargetProcessWnd.h"
#include "UI/Items/UIMakeTargetResultWnd.h"
#include "UI/Items/UISelectCartWnd.h"
#include "UI/Items/UISwapEquipmentWnd.h"
#include "UI/Items/UIWeaponRefineWnd.h"
#include "UI/Lists/UIListBox.h"
#include "UI/SelectPackageItemBox/SelectPackageItemBox.h"
#include "UI/Shop/UIBank_NewWnd.h"
#include "UI/Skill/UIGraffiStrboxWnd.h"
#include "UI/Window/UIControl.h"
#include "UI/Window/UIEnums.h"
#include "UI/Window/UIWindowMgr.h"
#include "UI/Window/WindowId.h"

namespace {
  using namespace cui;
  using std::to_string;

  class Composition final : public ControlsWindow {
  public:
    Composition() : ControlsWindow(WID_COMPOSITIONWND, "composition", "Input", 180) {}
    bool FollowsGame() const override { return true; }
    std::uint64_t Stamp(UIWindow& w) const override {
      Hash h; h.Add(static_cast<UICompositionWnd&>(w).m_text); return h.value;
    }
    void Build(Controls& c, UIWindow& w) override { c.Label(ToUtf8(static_cast<UICompositionWnd&>(w).m_text.c_str())); }
  };

  class Identify final : public ControlsWindow {
  public:
    using ControlsWindow::ControlsWindow;
    std::uint64_t Stamp(UIWindow& window) const override {
      auto& w = static_cast<UIItemIdentifyWnd&>(window);
      Hash h; h.Add(w.m_selected); h.Add(w.m_title);
      for (const auto& item : w.m_items) { h.Add(item.itemIndex); h.Add(item.itemId); h.Add(item.quantity); }
      if (Id() == WID_ITEMCOMPOSITIONWND) h.Add(static_cast<UIItemCompositionWnd&>(w).m_compositionState);
      return h.value;
    }
    void Build(Controls& c, UIWindow& window) override {
      auto& w = static_cast<UIItemIdentifyWnd&>(window);
      if (!w.m_title.empty()) c.Rich(RichText(w.m_title.c_str()));
      if (Id() == WID_ITEMCOMPOSITIONWND) {
        c.Item(g_session.LookupClientItemByIdentity(static_cast<UIItemCompositionWnd&>(w).m_compositionState));
        c.Label("Inserting the card permanently changes the selected equipment.");
      }
      int row = 0;
      c.BeginList();
      for (const auto& item : w.m_items) {
        auto select = [row](UIWindow& target) { static_cast<UIItemIdentifyWnd&>(target).m_selected = row; };
        c.Row(ItemTitle(item), w.m_selected == row, select, [select](UIWindow& target) {
          select(target); Command(ID_OK)(target);
        }, ItemIcon(item));
        ++row;
      }
      c.EndList();
      c.BeginActions();
      c.Button("Cancel", Command(ID_CANCEL));
      c.Primary(Id() == WID_ITEMCOMPOSITIONWND ? "Insert card" : Id() == WID_ITEMIDENTIFYWND ? "Identify" : "Make",
                Command(ID_OK), w.m_selected >= 0 && w.m_selected < row);
      c.EndActions();
    }
  };

  template<class T> class ProductionList final : public ControlsWindow {
  public:
    using ControlsWindow::ControlsWindow;
    std::uint64_t Stamp(UIWindow& window) const override {
      auto& list = *static_cast<T&>(window).m_list;
      Hash h; h.Add(list.selected);
      for (const auto& line : list.lines) h.Add(line);
      return h.value;
    }
    void Build(Controls& c, UIWindow& window) override {
      auto& list = *static_cast<T&>(window).m_list;
      if (Id() == WID_WEAPONREFINEWND) c.Label("Failure can destroy your weapon.");
      c.BeginList();
      int row = 0;
      for (const auto& line : list.lines) {
        auto select = [row](UIWindow& target) { static_cast<T&>(target).m_list->selected = row; };
        c.Row(ToUtf8(line.c_str()), row == list.selected, select, [select](UIWindow& target) {
          select(target); Command(ID_OK)(target);
        });
        ++row;
      }
      c.EndList();
      c.BeginActions();
      c.Button("Cancel", Command(ID_CANCEL));
      if (Id() == WID_WEAPONREFINEWND) c.Danger("Refine", Command(ID_OK), list.selected >= 0 && list.selected < row);
      else c.Primary("Make", Command(ID_OK), list.selected >= 0 && list.selected < row);
      c.EndActions();
    }
  };

  class Forge final : public ControlsWindow {
  public:
    using ControlsWindow::ControlsWindow;
    std::uint64_t Stamp(UIWindow& window) const override {
      Hash h;
      if (Id() == WID_MAKETARGETPROCESSWND) {
        auto& w = static_cast<UIMakeTargetProcessWnd&>(window);
        h.Add(w.makeType);
        for (const auto& item : w.materials) h.Add(item.itemIndex);
      } else {
        auto& w = static_cast<UIMakeTargetResultWnd&>(window);
        h.Add(w.makeType); h.Add(w.succeeded);
      }
      return h.value;
    }
    void Build(Controls& c, UIWindow& window) override {
      ITEM_INFO product;
      product.identified = 1;
      if (Id() == WID_MAKETARGETRESULTWND) {
        auto& w = static_cast<UIMakeTargetResultWnd&>(window);
        product.SetItemId(w.makeType);
        c.Label(w.succeeded ? "Crafting succeeded" : "Crafting failed");
        c.Item(product);
        c.BeginActions();
        c.Primary("OK", Command(ID_OK));
        c.EndActions();
        return;
      }
      auto& w = static_cast<UIMakeTargetProcessWnd&>(window);
      product.SetItemId(w.makeType);
      c.Item(product);
      c.Label("Drag optional materials here from Inventory.");
      for (const auto& item : w.materials) {
        if (!item.itemIndex) continue;
        c.Button("Remove " + ItemTitle(item), [id = item.itemId](UIWindow& target) {
          target.SendMsg(nullptr, UM_CLEAR_ITEM, reinterpret_cast<std::intptr_t>(id.c_str()), 0, 0, 0);
        }, true, ItemIcon(item));
      }
      c.BeginActions();
      c.Button("Cancel", Command(ID_CANCEL));
      c.Primary("Forge", Command(ID_OK));
      c.EndActions();
    }
  };

  class MixAccept final : public ControlsWindow {
  public:
    using ControlsWindow::ControlsWindow;
    void Build(Controls& c, UIWindow&) override {
      c.Confirm(RichText(LookupMessage(MSI_MIX_ACCEPT)), Command(ID_OK), Command(ID_CANCEL), "Mix");
    }
  };

  class SelectCart final : public ControlsWindow {
  public:
    using ControlsWindow::ControlsWindow;
    std::uint64_t Stamp(UIWindow& window) const override {
      Hash h;
      for (int type : static_cast<UISelectCartWnd&>(window).cartTypes) h.Add(type);
      return h.value;
    }
    void Build(Controls& c, UIWindow& window) override {
      constexpr const char* names[] = {"Gift box", "Poring cargo", "Poring", "Magic"};
      for (int type : static_cast<UISelectCartWnd&>(window).cartTypes) {
        c.Button(type >= 10 && type <= 13 ? names[type - 10] : "Handcart " + to_string(type), Command(9000 + type));
      }
      c.BeginActions();
      c.Button("Cancel", Command(ID_CLOSE));
      c.EndActions();
    }
  };

  class Graffiti final : public ControlsWindow {
  public:
    using ControlsWindow::ControlsWindow;
    void Build(Controls& c, UIWindow& window) override {
      auto submit = [this](UIWindow& target) {
        auto* edit = static_cast<UIGraffiStrboxWnd&>(target).edit;
        const auto text = FromUtf8(Value("text"));
        if (text.size() > static_cast<size_t>(edit->maximum)) {
          Hover("Message too long", "Use at most 20 bytes.");
          return;
        }
        edit->SetText(text.c_str());
        if (text == edit->Text()) Command(ID_OK)(target);
      };
      c.Field("text", "Message (20 bytes)", ToUtf8(static_cast<UIGraffiStrboxWnd&>(window).edit->Text()), 20, FieldType::Text, submit);
      c.BeginActions();
      c.Button("Cancel", Command(ID_CANCEL));
      c.Primary("Send", submit);
      c.EndActions();
    }
  };

  class Bank final : public ControlsWindow {
  public:
    using ControlsWindow::ControlsWindow;
    std::uint64_t Stamp(UIWindow& window) const override {
      Hash h; h.Add(g_session.m_bankBalance); h.Add(g_session.m_zeny); h.Add(static_cast<UIBank_NewWnd&>(window).m_status);
      return h.value;
    }
    void Build(Controls& c, UIWindow& window) override {
      auto& w = static_cast<UIBank_NewWnd&>(window);
      c.Label("Bank: " + Grouped(g_session.m_bankBalance) + " z");
      c.Label("Carried: " + Grouped(g_session.m_zeny) + " z");
      c.Field("amount", "Amount", ToUtf8(w.m_amountEdit->Text()), 10);
      auto action = [this](int id) -> Action {
        return [this, id](UIWindow& target) {
          auto* edit = static_cast<UIBank_NewWnd&>(target).m_amountEdit;
          const auto text = FromUtf8(Value("amount"));
          if (id != ID_BANK_MAX && text != edit->Text()) {
            if (text.find_first_not_of("0123456789") != std::string::npos) return;
            edit->SetText(text.c_str());
            if (text != edit->Text()) return;
          }
          Command(id)(target);
          Refresh();
        };
      };
      c.BeginRow(); c.Button("-", action(ID_DOWN)); c.Button("+", action(ID_UP)); c.Button("Max", action(ID_BANK_MAX)); c.EndRow();
      c.Rich(RichText(w.m_status.c_str()));
      c.BeginActions();
      c.Button("Close", Command(ID_CLOSE));
      c.Button("Withdraw", action(ID_BANK_WITHDRAW));
      c.Primary("Deposit", action(ID_BANK_DEPOSIT));
      c.EndActions();
    }
  };

  class Package final : public ControlsWindow {
  public:
    using ControlsWindow::ControlsWindow;
    std::uint64_t Stamp(UIWindow& window) const override {
      auto& w = static_cast<CUISelectPackageItemBox&>(window);
      Hash h; h.Add(w.packageId); h.Add(w.tabList->selected); h.Add(w.okButton->disabled);
      for (const auto& tab : w.tabList->data) h.Add(tab.name);
      for (const auto& item : w.itemList->data) { h.Add(item.itemId); h.Add(item.quantity); }
      return h.value;
    }
    void Build(Controls& c, UIWindow& window) override {
      auto& w = static_cast<CUISelectPackageItemBox&>(window);
      int row = 0;
      c.BeginList();
      for (const auto& tab : w.tabList->data) {
        c.Row(ToUtf8(tab.name.c_str()), w.tabList->selected == row, [row](UIWindow& target) {
          auto& list = *static_cast<CUISelectPackageItemBox&>(target).tabList;
          if (static_cast<size_t>(row) >= list.data.size()) return;
          list.selected = row;
          list.onSelect(nullptr, *std::next(list.data.begin(), row));
          list.Invalidate();
        });
        ++row;
      }
      c.EndList();
      for (const auto& item : w.itemList->data) c.Item(item);
      c.BeginActions();
      c.Button("Cancel", Close(Id()));
      c.Primary("Open package", [](UIWindow& target) {
        auto* button = static_cast<CUISelectPackageItemBox&>(target).okButton;
        if (!button->disabled && button->onClick) button->onClick();
      }, !w.okButton->disabled && w.tabList->selected >= 0 && static_cast<std::size_t>(w.tabList->selected) < static_cast<std::size_t>(row));
      c.EndActions();
    }
  };

  class SwapEquipment final : public ControlsWindow {
  public:
    using ControlsWindow::ControlsWindow;
    std::uint64_t Stamp(UIWindow&) const override {
      Hash h; h.Add(g_session.swapArrowIndex);
      for (int i = 0; i < 10; ++i) { h.Add(g_session.swapCostumeItems[i].itemIndex); h.Add(g_session.swapEquippedItems[i].itemIndex); }
      return h.value;
    }
    void Build(Controls& c, UIWindow&) override {
      c.Label("Drag equipment here to register it. Select Swap for one item or swap the entire set.");
      auto show = [&](const ITEM_INFO& item, int slot, int page) {
        if (!item.itemIndex || item.quantity <= 0) return;
        c.Item(item);
        c.Button("Swap", [index = item.itemIndex](UIWindow&) {
          auto current = g_session.LookupClientItemByIdentity(index);
          if (auto* mode = g_modeMgr.GetGameMode(); mode && current.itemIndex == index)
            mode->SendMsg(MM_SWAP_EQUIPMENT_BY_INDEX, reinterpret_cast<std::intptr_t>(&current), 0, 0, 0);
        });
        c.Button("Remove", [slot, page](UIWindow&) {
          if (auto* mode = g_modeMgr.GetGameMode()) mode->SendMsg(MM_TAKE_OFF_SWAP_EQUIP, slot, page, 0, 0);
        });
      };
      for (int i = 0; i < 10; ++i) show(g_session.swapCostumeItems[i], i, 0);
      if (g_session.swapArrowIndex) show(g_session.GetSwapCostumeItem(15), 15, 0);
      for (int i = 0; i < 10; ++i) show(g_session.swapEquippedItems[i], i, 1);
      c.BeginActions();
      c.Button("Close", Command(ID_CANCEL));
      c.Primary("Swap entire set", Command(SWAPEQUIP_BUTTON_SWAP));
      c.EndActions();
    }
  };
}

namespace cui {
  std::unique_ptr<Window> MakeComposition() { return std::make_unique<Composition>(); }
  std::unique_ptr<Window> MakeIdentify() { return std::make_unique<Identify>(WID_ITEMIDENTIFYWND, "identify", "Identify item"); }
  std::unique_ptr<Window> MakeInsertCard() { return std::make_unique<Identify>(WID_ITEMCOMPOSITIONWND, "insertcard", "Insert card"); }
  std::unique_ptr<Window> MakeMakeArrows() { return std::make_unique<Identify>(WID_MAKINGARROWLISTWND, "makearrows", "Production"); }
  std::unique_ptr<Window> MakeRepair() { return std::make_unique<ProductionList<UIItemRepairWnd>>(WID_ITEMREPAIRWND, "repair", "Repair equipment"); }
  std::unique_ptr<Window> MakeWeaponRefine() { return std::make_unique<ProductionList<UIWeaponRefineWnd>>(WID_WEAPONREFINEWND, "weaponrefine", "Refine weapon"); }
  std::unique_ptr<Window> MakeRecipe() { return std::make_unique<ProductionList<UIMakeTargetListWnd>>(WID_MAKETARGETLISTWND, "recipe", "Choose recipe"); }
  std::unique_ptr<Window> MakeForge() { return std::make_unique<Forge>(WID_MAKETARGETPROCESSWND, "forge", "Forge item"); }
  std::unique_ptr<Window> MakeForgeResult() { return std::make_unique<Forge>(WID_MAKETARGETRESULTWND, "forgeresult", "Crafting result"); }
  std::unique_ptr<Window> MakeMixAccept() { return std::make_unique<MixAccept>(WID_MIXACCEPTWND, "mixaccept", "Confirm mixing"); }
  std::unique_ptr<Window> MakeSelectCart() { return std::make_unique<SelectCart>(WID_SELECTCARTWND, "selectcart", "Choose cart design"); }
  std::unique_ptr<Window> MakeGraffiti() { return std::make_unique<Graffiti>(WID_GRAFFISTRBOXWND, "graffiti", "Skill message"); }
  std::unique_ptr<Window> MakeBank() { return std::make_unique<Bank>(WID_BANK_NEWWND, "bank", "Account bank"); }
  std::unique_ptr<Window> MakePackage() { return std::make_unique<Package>(WID_SELECTPACKAGEITEMBOX, "package", "Choose a reward"); }
  std::unique_ptr<Window> MakeSwapEquipment() { return std::make_unique<SwapEquipment>(WID_SWAPEQUIPMENTWND, "swapequipment", "Alternate equipment"); }
}
