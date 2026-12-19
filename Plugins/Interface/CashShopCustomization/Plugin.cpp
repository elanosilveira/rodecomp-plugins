// UICashShopWnd::OnCreate applies TabOrder, Names, Tooltips and BMPs by
// original ID and attaches the enabled search rows. SendMsg keeps selection
// valid and handles only our controls. Paint draws the search row backgrounds.
// UIBmpRadioBtn::Paint draws custom bitmaps and fits ten tabs in the catalog.
// UIEditCtrl::Synchronize rejects non-numeric input in the two Level fields.
// Neither search modifies the item identity, cart, sale parameters or packets.
#include "RoPlugin.h"
#include "TabResources.h"
#include "Client/Session/Session.h"
#include "Contents/Tables/MessageTable.h"
#include "Resource/MSGSTRINGID.h"
#include "UI/Buttons/UIBmpTextButton.h"
#include "UI/Buttons/UINoneVisibleButton.h"
#include "UI/CashShop/UICashShopWnd.h"
#include "UI/Edit/UIEditCtrl.h"
#include "UI/Lists/UIComboBoxEx.h"
#include "UI/Window/UIEnums.h"
#include "UI/Window/UIWindowMgr.h"
#include "Jobs.h"
#include "Search.h"

namespace {
using namespace shop;
constexpr const char* kName = "CashShopCustomization";
const RoHostApi* api;
Tab tabs[10];
std::vector<long long> order;
bool manage, images, tabSearch;
std::unordered_map<unsigned, int> minimums;

bool ignoreCase() {
  static const bool enabled = [] {
    if (!api->PluginVersion("CaseInsensitiveSearch")) return false;
    auto module = GetModuleHandleW(L"CaseInsensitiveSearch.dll");
    auto active = reinterpret_cast<bool (*)()>(GetProcAddress(module, "CaseInsensitiveSearch_CashShopEnabled"));
    return active && active();
  }();
  return enabled;
}
struct Options {
  bool byClass, byLevel;
  bool enabled() const { return byClass || byLevel; }
};
Options options[2];

// Local child IDs. The native shop has one instance. Store selected option
// numbers only and look up child windows on the live parent for each event.
enum Control { Search = 30100, ClassButton = 30102, Level = 30104, TabName = 30106, ClassList = 30107 };
int selected[2], dropdown = -1;
std::optional<Query> applied;
Results results;
std::string labels[2];

decltype(&UICashShopWnd::OnCreate) createShop;
decltype(&UICashShopWnd::SendMsg) sendShop;
decltype(&UICashShopWnd::Paint) paintShop;
decltype(&UIBmpRadioBtn::Paint) paintRadio;
decltype(&UIEditCtrl::Synchronize) syncEdit;

UIWindow* child(UIWindow& window, int id) {
  for (auto* control : window.m_children)
    if (control && control->geometry.id == id) return control;
  return nullptr;
}

bool visible(int id) {
  return std::find(order.begin(), order.end(), id) != order.end();
}

struct RadioHook : UIBmpRadioBtn {
  void PaintDetour() {
    if (parent && parent == g_windowMgr.cashShopWnd) {
      for (auto& pair : static_cast<UICashShopWnd*>(parent)->m_tabButtons) {
        int id = pair.first;
        if (pair.second != this || id < 0 || id >= 10) continue;
        if (auto* bitmap = tabs[id].image(*this, order.size() == 10)) {
          ClearSurface(0xFFFF00FF);
          DrawBitmapScaled(0, 0, geometry.width, geometry.height, bitmap, 0);
          if (!m_label.empty()) {
            DrawCenteredText(1, 10, m_label.c_str(), geometry.width, 0, 12, 0xffffff, 0);
            DrawCenteredText(0, 9, m_label.c_str(), geometry.width, 0, 12, 0, 0);
          }
          return;
        }
      }
    }
    (this->*paintRadio)();
  }
};

struct EditHook : UIEditCtrl {
  void SyncDetour() {
    if ((geometry.id != Level && geometry.id != Level + 1) || !parent || parent != g_windowMgr.cashShopWnd) {
      (this->*syncEdit)();
      return;
    }
    std::string previous = text;
    (this->*syncEdit)();
    if (text.size() > 5 || text.find_first_not_of("0123456789") != std::string::npos) {
      firstVisible = 0;
      SetText(previous.c_str());
    }
  }
};

void setText(UIBmpRadioBtn& button, const char* value, int id, bool tooltip) {
  if (!*value) return;
  auto encoded = encode(value, g_textCodePage);
  if (encoded.empty() || (!tooltip && button.TextWidth(encoded.c_str(), 0, 0, 12, 0, 0) > button.geometry.width - 2)) {
    api->Log("%s: tab %d %s too long or invalid for code page %u, keeping original",
             kName, id, tooltip ? "tooltip" : "name", g_textCodePage);
    return;
  }
  if (tooltip) button.m_tooltip = encoded;
  else button.SetLabel(encoded);
}

void configureTabs(UICashShopWnd& w) {
  if (manage && visible(CASHSHOP_TAB_BARGAIN)) {
    auto* special = new UIBmpRadioBtn();
    const std::string prefix = std::string(g_uiTexturePathPrefix) + "cashshop\\img_shop_tap8_";
    const char* states[] = {"off.bmp", "off.bmp", "on.bmp", "disable.bmp"};
    for (int i = 0; i < 4; ++i) {
      if (!special->SetBitmap((prefix + states[i]).c_str(), i)) {
        auto* fallback = static_cast<UIBmpRadioBtn*>(w.m_tabButtons.at(0));
        special->SetBitmap(fallback->m_normalName.c_str(), i);
        api->Log("%s: missing original Special image %d, using tab 0", kName, i);
      }
    }
    special->m_tooltip = LookupMessage(MSI_CASHSHOP_TAB_BARGAIN);
    special->m_value = 0;
    w.AddChild(special);
    w.m_tabButtons.at(CASHSHOP_TAB_BARGAIN) = special;
  }
  for (int id = 0; id < 10; ++id) {
    auto* button = static_cast<UIBmpRadioBtn*>(w.m_tabButtons.at(id));
    if (!button) continue;
    if (manage) {
      auto it = std::find(order.begin(), order.end(), id);
      if (it == order.end()) {
        button->Show(WINDOW_HIDDEN);
        continue;
      }
      int count = static_cast<int>(order.size());
      if (count == 10) button->Resize(tabWidth(count), 31);
      button->Move(tabX(static_cast<int>(it - order.begin()), count), 72);
    }
    auto& tab = tabs[id];
    setText(*button, tab.name, id, false);
    setText(*button, tab.tooltip, id, true);
    for (int i = 0; i < 3; ++i) {
      if (!tab.images[i].load()) {
        api->Log("%s: tab %d image state %d is missing or invalid (expected 56x31 RGB24 BMP), keeping original",
                 kName, id, i);
        tab.images[i].path = L"";
      }
    }
  }
}

void notify(const char* text) {
  g_windowMgr.Confirm(text, 0, true, false, 0, "Cash Shop", 320, 120, 0);
}

struct ShopHook : UICashShopWnd {
  void state() {
    for (auto& pair : m_tabButtons) {
      if (pair.second) pair.second->SendMsg(this, UM_SETSTATE, pair.first == m_selectedTab, 0, 0, 0);
    }
    m_refreshButton->Enable(m_selectedTab == CASHSHOP_TAB_ACCOUNT_LIMITED);
    Invalidate();
  }

  void layout() {
    m_page = 0;
    m_itemsPerPage = m_selectedTab == CASHSHOP_TAB_ACCOUNT_LIMITED ? 6 : 9;
    m_pageCount = (static_cast<int>(m_items.size()) + m_itemsPerPage - 1) / m_itemsPerPage;
    LayoutPage();
  }

  void selectTab(int id) {
    m_selectedTab = id;
    applied.reset();
    state();
    SendMsg(nullptr, UM_REFRESHITEM, 0, 0, 0, 0);
  }

  void attach(UIWindow* control, int id, int x, int y, int width, int height) {
    control->SetId(id);
    control->SetSize(width, height);
    control->Move(x, y);
    AddChild(control);
  }

  void row(int index, int y) {
    const auto& opt = options[index];
    int right = 383;
    if (opt.byLevel) {
      auto* level = new UIEditCtrl();
      level->flat = 0;
      // Inspect the whole edit after paste before accepting up to five digits.
      level->preserveInput = 1;
      level->SetTooltip("Displayed minimum level (English tooltips only)");
      attach(level, Level + index, 341, y, 42, 18);
      right = 299;
    }
    if (opt.byClass) {
      labels[index] = FitTextToWidth(LookupMessage(MSI_JOB), 127);
      attach(new UINoneVisibleButton(), ClassButton + index, right - 148, y, 148, 18);
      right -= 152;
    }
    if (!index) {
      m_searchEdit->Move(42, y);
      m_searchEdit->Resize(right - 42, 18);
      m_searchEdit->flat = 0;
      // A separate command lets the two plugins coexist in either hook order.
      child(*this, ID_SEARCH)->SetId(Search);
    } else {
      auto* name = new UIEditCtrl();
      name->flat = 0;
      name->preserveInput = 1;
      name->SetTooltip(LookupMessage(MSI_ITEM_SEARCH));
      attach(name, TabName, 42, y, right - 42, 18);
      auto* native = static_cast<UIBitmapButton*>(child(*this, Search));
      auto* button = new UIBitmapButton();
      button->SetBitmap(native->m_normalName.c_str(), 0, 0);
      button->SetBitmap(native->m_hoverName.c_str(), 1, 0);
      button->SetBitmap(native->m_pressedName.c_str(), 2, 0);
      attach(button, Search + 1, 392, y, native->geometry.width, native->geometry.height);
    }
  }

  void CreateDetour(int width, int height) {
    applied.reset();
    selected[0] = selected[1] = 0;
    dropdown = -1;
    (this->*createShop)(width, height);
    configureTabs(*this);
    if (manage) selectTab(static_cast<int>(order.front()));
    if (options[0].byClass || options[1].byClass) {
      initializeJobs(api, kName);
      if (jobNames.empty()) options[0].byClass = options[1].byClass = false;
    }
    if (options[0].enabled()) row(0, 516);
    else if (manage || tabSearch) child(*this, ID_SEARCH)->SetId(Search);
    if (tabSearch) {
      Resize(width, height + 25);
      row(1, 543);
    }
    if (options[0].byClass || options[1].byClass) {
      auto* list = new UIComboBoxEx();
      attach(list, ClassList, 0, 0, 190, 160);
      list->Show(WINDOW_HIDDEN);
      list->AddLine(LookupMessage(MSI_ALL), 0);
      for (const auto& name : jobNames) list->AddLine(name.c_str(), 0);
    }
  }

  void PaintDetour() {
    (this->*paintShop)();
    for (int i = 0; i < 2; ++i) {
      if (!(i ? tabSearch : options[0].enabled())) continue;
      int y = i ? 543 : 516;
      FillRegion(i ? 0 : 5, y - 3, i ? geometry.width : 383, 24, 0xDDE5F2);
      DrawCenteredText(5, y + 3, i ? "Tab" : "All", 36, 0, 12, 0x233752, 1);
      if (options[i].byLevel) DrawTextAt(302, y + 3, "Min Lv", 0, 0, 12, 0x233752, 0, 0);
      if (options[i].byClass) {
        int x = child(*this, ClassButton + i)->geometry.x;
        FillRegion(x, y, 148, 18, 0xffffff);
        DrawRectOutline(x, y, 148, 18, 0x8295AD);
        DrawTextAt(x + 4, y + 3, labels[i].c_str(), 0, 0, 12, 0, 0, 0);
        DrawTextAt(x + 135, y + 3, dropdown == i ? "^" : "v", 0, 0, 12, 0, 1, 0);
      }
    }
  }

  void toggle(int i) {
    auto* list = static_cast<UIComboBoxEx*>(child(*this, ClassList));
    if (!list) return;
    dropdown = dropdown == i ? -1 : i;
    if (dropdown >= 0) {
      auto* control = child(*this, ClassButton + i);
      list->Move(control->geometry.x, control->geometry.y - list->geometry.height);
      list->SendMsg(this, UM_SETCURITEM, selected[i], 0, 0, 0);
    }
    list->Show(dropdown >= 0 ? WINDOW_VISIBLE : WINDOW_HIDDEN);
    Invalidate();
  }

  void showPage(int index) {
    m_pageCount = static_cast<int>(results.pages.size());
    m_page = m_pageCount ? std::clamp(index, 0, m_pageCount - 1) : 0;
    if (m_pageCount) {
      m_selectedTab = results.pages[m_page].context;
      if (!results.materialize(g_session.inventoryCategories, m_page, m_items)) {
        refreshSearch(m_page);
        return;
      }
    } else {
      m_items.clear();
      m_selectedTab = applied->tab < 0 ? CASHSHOP_TAB_SEARCH : applied->tab;
    }
    state();
    m_itemsPerPage = m_selectedTab == CASHSHOP_TAB_ACCOUNT_LIMITED ? 6 : 9;
    // Native layout indexes into m_items, which contains only this page.
    const int page = m_page;
    m_page = 0;
    LayoutPage();
    m_page = page;
  }

  void refreshSearch(int page) {
    const auto& q = *applied;
    results.collect(q, g_session.inventoryCategories, [&q](unsigned id, const ITEM_INFO& item) {
      if (q.job && !jobMatches(id, q.job)) return false;
      if (q.level < 0) return true;
      auto [it, inserted] = minimums.try_emplace(id, -1);
      if (inserted) it->second = displayedMinimum(item.Description());
      return it->second >= 0 && it->second <= q.level;
    });
    showPage(page);
  }

  void search(int rowIndex) {
    const int category = m_selectedTab;
    if (rowIndex && (category < 0 || category >= CASHSHOP_TAB_SEARCH)) {
      notify("Select a tab before searching it.");
      return;
    }
    auto* edit = rowIndex ? static_cast<UIEditCtrl*>(child(*this, TabName)) : m_searchEdit;
    std::string name(edit->Text());
    if (!rowIndex && name == LookupMessage(MSI_ITEM_SEARCH)) name.clear();
    int level = -1;
    if (options[rowIndex].byLevel) {
      std::string text(static_cast<UIEditCtrl*>(child(*this, Level + rowIndex))->Text());
      unsigned value;
      if (!text.empty()) {
        if (!number(text, 65535, value)) {
          notify("Enter a level from 0 to 65535.");
          return;
        }
        level = static_cast<int>(value);
      }
    }
    if (!rowIndex && !options[0].enabled() && name.empty()) return;
    applied = Query{std::move(name), rowIndex ? category : -1, selected[rowIndex], level,
                    ignoreCase(), options[0].enabled()};
    refreshSearch(0);
    if (m_items.empty()) notify(LookupMessage(MSI_NOTHING_SEARCH_ITEM));
  }

  int MessageDetour(UIWindow* sender, int message, std::intptr_t a, std::intptr_t b,
                    std::intptr_t c, std::intptr_t d) {
    if (message == UM_COMBOBOX_SELECTED && dropdown >= 0) {
      if (a >= 0 && static_cast<unsigned>(a) <= jobNames.size()) {
        selected[dropdown] = a;
        labels[dropdown] = FitTextToWidth(a ? jobNames[a - 1].c_str() : LookupMessage(MSI_JOB), 127);
      }
      toggle(-1);
      return 0;
    }
    if (message == UM_DEFPUSH && sender && sender->parent == this) {
      const int id = sender->geometry.id;
      if (sender == m_searchEdit || id == Level || id == Level + 1 || id == TabName) {
        if (dropdown >= 0) toggle(-1);
        search(id == Level + 1 || id == TabName);
        return 0;
      }
    }
    if (message == UM_COMMAND) {
      if (applied) {
        switch (a) {
        case ID_FIRST_PAGE: showPage(0); return 0;
        case ID_PREV_PAGE: showPage(m_page - 1); return 0;
        case ID_NEXT_PAGE: showPage(m_page + 1); return 0;
        case ID_LAST_PAGE: showPage(m_pageCount - 1); return 0;
        }
      }
      if ((a == ClassButton || a == ClassButton + 1) && sender && sender->geometry.id == a) {
        toggle(a - ClassButton);
        return 0;
      }
      if (dropdown >= 0) toggle(-1);
      if ((a == Search || a == Search + 1) && sender && sender->geometry.id == a) {
        search(a - Search);
        return 0;
      }
      if (a == ID_RADIOBTN && sender) {
        for (const auto& tab : m_tabButtons) {
          if (sender != tab.second) continue;
          if (manage && !visible(tab.first)) return 0;
          if ((manage && tab.first == CASHSHOP_TAB_BARGAIN) ||
              (applied && tab.first == m_selectedTab)) {
            selectTab(tab.first);
            return 0;
          }
          break;
        }
      }
    }

    if (manage && message == UM_SELECT_CASHSHOP_TAB && a && !visible(a)) return 0;
    if (message == UM_REFRESHITEM) {
      // Account updates preserve the page; tab navigation explicitly resets it.
      if (applied && a) {
        refreshSearch(m_page);
        return 0;
      }
      applied.reset();
      if ((manage || options[0].enabled()) && m_selectedTab == CASHSHOP_TAB_BARGAIN) {
        m_items.clear();
        for (const auto& item : g_session.inventoryCategories[CASHSHOP_TAB_BARGAIN])
          if (item.itemIndex && item.bindOnEquip != 0xffff) m_items.push_back(item);
        layout();
        return 0;
      }
      // A late account update can shrink the last page of a filtered list.
      if (a && m_page > 0 && m_selectedTab >= 0 && m_selectedTab <= CASHSHOP_TAB_SEARCH &&
          m_page * m_itemsPerPage >= static_cast<int>(g_session.inventoryCategories[m_selectedTab].size())) a = 0;
    }
    const int before = m_selectedTab;
    int result = (this->*sendShop)(sender, message, a, b, c, d);
    if ((manage || applied) &&
        (message == UM_SET_CASHSHOP_BALANCE || message == UM_UPDATE_CASHSHOP_BALANCE)) {
      // The stock balance handler reads a registry ID without changing the displayed list.
      // Keep the displayed tab so account-limited drag checks retain their context.
      m_selectedTab = before;
      state();
    } else if (manage && (message == UM_SELECT_CASHSHOP_TAB || (message == UM_COMMAND && a == ID_RADIOBTN))) {
      state();
    }
    return result;
  }
};

int count(const char* key) {
  int n = api->SettingCount(kName, key);
  if (n <= 10) return n;
  api->Log("%s: %s has more than ten entries, ignoring list", kName, key);
  return 0;
}

bool texts(const char* flag, const char* key, bool tooltip) {
  if (!api->SettingBool(kName, flag)) return false;
  bool any = false;
  int n = count(key);
  for (int i = 0; i < n; ++i) {
    auto value = api->SettingItem(kName, key, i);
    (tooltip ? tabs[i].tooltip : tabs[i].name) = value;
    any |= *value != 0;
  }
  return any;
}
} // namespace

RO_PLUGIN_EXPORT bool RoPlugin_Init(const RoHostApi* host) {
  if (host->version < 7) {
    host->Log("%s: needs RoPluginHost API 7, found %u", kName, host->version);
    return false;
  }
  api = host;
  if (host->SettingBool(kName, "ManageTabs")) {
    int n = count("TabOrder");
    for (int i = 0; i < n; ++i) order.push_back(host->SettingItemInt(kName, "TabOrder", i));
    manage = validOrder(order);
    if (!manage) {
      host->Log("%s: TabOrder must contain 1-10 unique IDs from 0 through 9, keeping native tabs", kName);
      order.clear();
    }
  }
  bool names = texts("UseNames", "Names", false);
  bool tips = texts("UseTooltips", "Tooltips", true);
  if (host->SettingBool(kName, "UseImages")) {
    const char* keys[] = {"NormalImages", "SelectedImages", "DisabledImages"};
    for (int state = 0; state < 3; ++state) {
      int n = count(keys[state]);
      for (int id = 0; id < n; ++id) {
        auto path = host->SettingPathItem(kName, keys[state], id);
        tabs[id].images[state].path = path;
        images |= *path != 0;
      }
    }
  }
  tabSearch = host->SettingBool(kName, "TabSearch");
  options[0] = {host->SettingBool(kName, "GlobalClass"), host->SettingBool(kName, "GlobalLevel")};
  options[1] = {tabSearch && host->SettingBool(kName, "TabClass"), tabSearch && host->SettingBool(kName, "TabLevel")};
  bool searches = tabSearch || options[0].enabled();
  if (!manage && !names && !tips && !images && !searches) {
    host->Log("%s: no active customizations, nothing to do", kName);
    return true;
  }
  host->Log("%s: tab order %d, names %d, tips %d, images %d, global class/minimum %d/%d, tab search %d class/minimum %d/%d",
            kName, manage, names, tips, images, options[0].byClass, options[0].byLevel, tabSearch,
            options[1].byClass, options[1].byLevel);
  return ro::HookVirtual<&UICashShopWnd::OnCreate>(host, &ShopHook::CreateDetour, createShop, kName) &&
         (!(manage || searches) || ro::HookVirtual<&UICashShopWnd::SendMsg>(host, &ShopHook::MessageDetour, sendShop, kName)) &&
         (!searches || ro::HookVirtual<&UICashShopWnd::Paint>(host, &ShopHook::PaintDetour, paintShop, kName)) &&
         (!(images || order.size() == 10) || ro::HookVirtual<&UIBmpRadioBtn::Paint>(host, &RadioHook::PaintDetour, paintRadio, kName)) &&
         (!(options[0].byLevel || options[1].byLevel) || ro::HookVirtual<&UIEditCtrl::Synchronize>(host, &EditHook::SyncDetour, syncEdit, kName));
}
