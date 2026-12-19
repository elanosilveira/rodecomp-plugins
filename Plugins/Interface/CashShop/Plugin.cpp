// UICashShopWnd::OnCreate applies TabOrder, Names, Tooltips and BMPs by
// original ID and attaches the enabled search controls. ShopServices handles
// MoveIcon, equipment previews and BuyLimit. Paint temporarily applies
// ZeroSecondaryPoints and scopes single-line page layout. SendMsg keeps selection
// valid and handles only our controls. Paint draws the shared search bar.
// UIBmpRadioBtn::Paint draws custom bitmaps and fits ten tabs in the catalog.
// UIEditCtrl::Synchronize rejects non-numeric input in the level field.
// OnBeginEdit clears the shop prompt before native selection. OnProcess keeps
// the stock shop from putting it back while the player edits an empty query.
// Neither search modifies the item identity, cart, sale parameters or packets.
#include "RoPlugin.h"
#include "ShopServices.h"
#include "TabResources.h"
#include "Client/Session/Session.h"
#include "Contents/Tables/MessageTable.h"
#include "Resource/MSGSTRINGID.h"
#include "UI/Buttons/UIBmpTextButton.h"
#include "UI/Buttons/UINoneVisibleButton.h"
#include "UI/CashShop/UICashShopWnd.h"
#include "UI/Edit/UIEditCtrl.h"
#include "UI/Edit/UIEditCtrl_Currency.h"
#include "UI/Lists/UIComboBoxEx.h"
#include "UI/Window/UIEnums.h"
#include "UI/Window/UIWindowMgr.h"
#include "Jobs.h"
#include "Search.h"

namespace {
using namespace shop;
bool zeroSecondaryPoints, customize;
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

// The shop is a singleton. Keep IDs, not pointers into the window tree.
enum Control { Search = 30100, ClassButton, ScopeButton, Level, ClassList, ScopeList };
constexpr const char* scopes[] = {"All tabs", "Current tab"};
int scope, selectedJob, dropdown, currentTab;
std::optional<Query> applied;
Results results;
std::string jobLabel;
constexpr char levelCaption[] = "Min Lv";
constexpr int rowY = 516, rowHeight = 18, gap = 6;
constexpr int pointsLabelX = 550, pointsLabelY = 450, currencyRight = 708;
constexpr int jobWidth = 108, scopeWidth = 90;
int captionX;

decltype(&UICashShopWnd::OnCreate) createShop;
decltype(&UICashShopWnd::SendMsg) sendShop;
decltype(&UICashShopWnd::Paint) paintShop;
decltype(&UIBmpRadioBtn::Paint) paintRadio;
decltype(&UIEditCtrl::Synchronize) syncEdit;
decltype(&UIEditCtrl::OnBeginEdit) beginEdit;
decltype(&UICashShopWnd::OnProcess) processShop;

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
  void BeginEditDetour() {
    auto* shop = g_windowMgr.cashShopWnd;
    if (shop && this == shop->m_searchEdit && text == LookupMessage(MSI_ITEM_SEARCH)) {
      text.clear();
      firstVisible = 0;
      TextColor(0, 0, 0, 0xFFFFFFFFu);
    }
    (this->*beginEdit)();
  }

  void SyncDetour() {
    if (geometry.id != Level || !parent || parent != g_windowMgr.cashShopWnd) {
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

decltype(&UIWindow::DrawWrappedFormattedText) drawWrapped;
UIWindow* paintingShop;

// The stock 43px label wraps into the search bar. Keep its center and the
// native bold markup, moving each arrow pair together only when space is tight.
struct PageLabel : UIWindow {
  int draw(int x, int y, const std::string& text, int width, int spacing, int align,
           int family, int height, std::uint32_t color, unsigned char bold) {
    if (this != paintingShop || x != 247 || y != 494 || width != 43)
      return (this->*drawWrapped)(x, y, text, width, spacing, align, family, height, color, bold);

    const int needed = FormattedTextWidth(text, family, height, bold) + 8;
    const int shift = std::max(0, (needed - width + 1) / 2);
    auto place = [this](int id, int left) {
      auto* arrow = child(*this, id);
      if (arrow && arrow->geometry.x != left) arrow->Move(left, arrow->geometry.y);
    };
    place(ID_FIRST_PAGE, 217 - shift);
    place(ID_PREV_PAGE, 236 - shift);
    place(ID_NEXT_PAGE, 290 + shift);
    place(ID_LAST_PAGE, 304 + shift);
    DrawFormattedText(x - shift, y, text, width + 2 * shift, align, family, height, color, bold);
    return height;
  }
};

struct ShopHook : UICashShopWnd {
  void ProcessDetour() {
    if (g_windowMgr.GetHoverWindow() != m_searchEdit || *m_searchEdit->Text()) {
      (this->*processShop)();
      return;
    }
    // The native empty-text branch writes the hint into the IME buffer.
    // Only the points field and banner timers still need processing here.
    if (!*m_pointsEdit->Text()) m_pointsEdit->SetText("0");
    m_banner->OnProcess();
    if (m_secondBanner) m_secondBanner->OnProcess();
  }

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

  void prepareSearchButton(UIBitmapButton& button) {
    // The Cash Shop sprite is an open-ended search bar cap. RODEX supplies a
    // standalone magnifier in the same skin, including hover and pressed states.
    const int searchRight = button.geometry.x + button.geometry.width;
    const std::string prefix = std::string(g_uiTexturePathPrefix) + "basic_interface\\rodexsystem\\renewal\\btn_search_";
    const std::string states[] = {prefix + "out.bmp", prefix + "over.bmp", prefix + "press.bmp"};
    for (const auto& path : states) {
      if (!ResourceMgr::Instance().Load(Resolve(path.c_str()))) {
        api->Log("%s: missing search button artwork, retaining Cash Shop skin", kName);
        return;
      }
    }
    for (int i = 0; i < 3; ++i) button.SetBitmap(states[i].c_str(), i, i == 0);
    button.Resize(button.BitmapWidth(), button.BitmapHeight());
    button.Move(searchRight - button.geometry.width, button.geometry.y);
  }

  void layoutSearch() {
    const auto& opt = options[scope];
    int right = child(*this, Search)->geometry.x - gap;
    if (auto* level = child(*this, Level)) {
      level->Show(opt.byLevel ? WINDOW_VISIBLE : WINDOW_HIDDEN);
      if (opt.byLevel) right = captionX - gap;
    }
    if (auto* job = child(*this, ClassButton)) {
      job->Show(opt.byClass ? WINDOW_VISIBLE : WINDOW_HIDDEN);
      if (opt.byClass) {
        job->Move(right - jobWidth, rowY);
        right -= jobWidth + gap;
      }
    }
    const int left = gap + (tabSearch ? scopeWidth + gap : 0);
    m_searchEdit->Move(left, rowY);
    m_searchEdit->Resize(right - left, rowHeight);
    Invalidate();
  }

  void CreateDetour(int width, int height) {
    applied.reset();
    scope = selectedJob = dropdown = 0;
    (this->*createShop)(width, height);
    // Native Paint draws the translated caption at x=550 in 12px regular text.
    // Keep the amount aligned with the currency suffix and leave room for editing.
    if (!g_session.m_launchPassCommandLine) {
      const auto& box = m_pointsEdit->geometry;
      const int labelEnd = pointsLabelX + TextWidth(LookupMessage(MSI_CASHSHOP_FREE_POINT_TO_USE), 0, 0, 12, 0, 0);
      const int shift = std::min(labelEnd + 4 - box.x, box.width - 36);
      if (shift > 0) {
        m_pointsEdit->Move(box.x + shift, box.y);
        m_pointsEdit->Resize(box.width - shift, box.height);
      }
    }
    configureTabs(*this);
    if (manage) selectTab(static_cast<int>(order.front()));
    if (options[0].byClass || options[1].byClass) {
      initializeJobs(api, kName);
      if (jobNames.empty()) options[0].byClass = options[1].byClass = false;
    }
    if (!manage && !options[0].enabled() && !tabSearch) return;
    auto* button = static_cast<UIBitmapButton*>(child(*this, ID_SEARCH));
    button->SetId(Search);
    if (!options[0].enabled() && !tabSearch) return;
    currentTab = m_selectedTab;
    prepareSearchButton(*button);
    m_searchEdit->flat = 0;
    if (tabSearch) {
      attach(new UINoneVisibleButton(), ScopeButton, gap, rowY, scopeWidth, rowHeight);
      auto* list = new UIComboBoxEx();
      attach(list, ScopeList, gap, 0, scopeWidth, 36);
      list->Show(WINDOW_HIDDEN);
      for (auto label : scopes) list->AddLine(label, 0);
    }
    if (options[0].byLevel || options[1].byLevel) {
      auto* level = new UIEditCtrl();
      level->flat = 0;
      level->preserveInput = 1;
      level->SetTooltip("Displayed minimum level (English tooltips only)");
      const int x = button->geometry.x - gap - 42;
      attach(level, Level, x, rowY, 42, rowHeight);
      captionX = x - gap - TextWidth(levelCaption, 0, 0, 12, 0, 0);
    }
    if (options[0].byClass || options[1].byClass) {
      jobLabel = FitTextToWidth(LookupMessage(MSI_JOB), jobWidth - 21);
      attach(new UINoneVisibleButton(), ClassButton, 0, rowY, jobWidth, rowHeight);
      auto* list = new UIComboBoxEx();
      attach(list, ClassList, 0, 0, 190, 160);
      list->Show(WINDOW_HIDDEN);
      list->AddLine("All", 0);
      for (const auto& name : jobNames) list->AddLine(name.c_str(), 0);
    }
    layoutSearch();
  }

  void drawSelector(int id, const char* label) {
    const auto& box = child(*this, id)->geometry;
    FillRegion(box.x, rowY, box.width, rowHeight, 0xffffff);
    DrawRectOutline(box.x, rowY, box.width, rowHeight, 0);
    DrawTextAt(box.x + 4, rowY + 3, label, 0, 0, 12, 0, 0, 0);
    DrawTextAt(box.x + box.width - 13, rowY + 3, dropdown == id ? "^" : "v", 0, 0, 12, 0, 1, 0);
  }

  void paintPointsRow(const BitmapImage& skin) {
    const auto& box = m_pointsEdit->geometry;
    constexpr int rowEnd = 711; // Exclusive right edge of the inset in both native skins.
    if (!skin.pixels || skin.width < rowEnd || skin.height < box.y + box.height) return;

    // The skin bakes a recessed amount box into the panel. Render this entire
    // row as flat content, sharing the panel color with the native editable field.
    const auto panel = skin.pixels[box.y * skin.width + pointsLabelX];
    const int red = (panel >> 16) & 255, green = (panel >> 8) & 255, blue = panel & 255;
    if (m_pointsEdit->red != red || m_pointsEdit->green != green || m_pointsEdit->blue != blue)
      m_pointsEdit->Background(red, green, blue);
    FillRegion(pointsLabelX, box.y, rowEnd - pointsLabelX, box.height, RGB(red, green, blue));
    DrawTextAt(pointsLabelX, pointsLabelY, LookupMessage(MSI_CASHSHOP_FREE_POINT_TO_USE), 0, 0, 12, 0, 0, 0);
    DrawRightAlignedText(currencyRight, pointsLabelY, "C", 0, 0, 12, 0, 0);
  }

  void PaintDetour() {
    const int balance = m_secondaryPoints;
    if (zeroSecondaryPoints) m_secondaryPoints = 0;
    paintingShop = this;
    (this->*paintShop)();
    paintingShop = nullptr;
    if (zeroSecondaryPoints) m_secondaryPoints = balance;
    if (!customize) return;
    static const std::string regular = std::string(g_uiTexturePathPrefix) + "cashshop\\img_shop_bg.bmp";
    static const std::string limited = std::string(g_uiTexturePathPrefix) + "cashshop\\img_shop_bg2.bmp";
    const auto& skin = m_selectedTab == CASHSHOP_TAB_ACCOUNT_LIMITED ? limited : regular;
    auto* bg = static_cast<CBitmapRes*>(ResourceMgr::Instance().Load(Resolve(skin.c_str())));
    if (bg && !g_session.m_launchPassCommandLine) paintPointsRow(bg->image);
    if (!tabSearch && !options[0].enabled()) return;
    // Replace only the bitmap's embedded search box with the adjacent skin stripes.
    for (int x = 90; x < 448; x += 88)
      DrawBitmapRegion(x, 515, bg, false, false, 2, 515, 2 + std::min(88, 448 - x), 538);
    if (tabSearch) drawSelector(ScopeButton, scopes[scope]);
    if (options[scope].byClass) drawSelector(ClassButton, jobLabel.c_str());
    if (options[scope].byLevel) DrawTextAt(captionX, rowY + 3, levelCaption, 0, 0, 12, 0x233752, 0, 0);
  }

  void toggle(int id) {
    if (dropdown) child(*this, dropdown == ScopeButton ? ScopeList : ClassList)->Show(WINDOW_HIDDEN);
    dropdown = dropdown == id ? 0 : id;
    if (dropdown) {
      const bool choosingScope = id == ScopeButton;
      auto* list = child(*this, choosingScope ? ScopeList : ClassList);
      list->Move(child(*this, id)->geometry.x, rowY - list->geometry.height);
      list->SendMsg(this, UM_SETCURITEM, choosingScope ? scope : selectedJob, 0, 0, 0);
      list->Show(WINDOW_VISIBLE);
    }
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

  void search() {
    // Global results use a synthetic tab. Keep the last browsed category for a scope change.
    if (!applied || applied->tab >= 0) currentTab = m_selectedTab;
    if (scope && (currentTab < 0 || currentTab >= CASHSHOP_TAB_SEARCH)) {
      notify("Select a tab before searching it.");
      return;
    }
    std::string name(m_searchEdit->Text());
    if (name == LookupMessage(MSI_ITEM_SEARCH)) name.clear();
    int level = -1;
    if (options[scope].byLevel) {
      std::string_view text(static_cast<UIEditCtrl*>(child(*this, Level))->Text());
      unsigned value;
      if (!text.empty()) {
        if (!number(text, 65535, value)) {
          notify("Enter a level from 0 to 65535.");
          return;
        }
        level = static_cast<int>(value);
      }
    }
    if (!scope && !options[0].enabled() && name.empty()) return;
    applied = Query{std::move(name), scope ? currentTab : -1, options[scope].byClass ? selectedJob : 0, level,
                    ignoreCase(), options[0].enabled()};
    refreshSearch(0);
    if (m_items.empty()) notify(LookupMessage(MSI_NOTHING_SEARCH_ITEM));
  }

  int MessageDetour(UIWindow* sender, int message, std::intptr_t a, std::intptr_t b,
                    std::intptr_t c, std::intptr_t d) {
    if (message == UM_COMBOBOX_SELECTED && dropdown) {
      const int control = dropdown;
      toggle(0);
      if (control == ScopeButton && (a == 0 || a == 1)) {
        scope = a;
        layoutSearch();
      } else if (control == ClassButton && a >= 0 && static_cast<unsigned>(a) <= jobNames.size()) {
        selectedJob = a;
        jobLabel = FitTextToWidth(a ? jobNames[a - 1].c_str() : LookupMessage(MSI_JOB), jobWidth - 21);
      }
      return 0;
    }
    if (message == UM_DEFPUSH && sender && sender->parent == this &&
        (sender == m_searchEdit || sender->geometry.id == Level)) {
      if (dropdown) toggle(0);
      search();
      return 0;
    }
    if (message == UM_COMMAND) {
      if ((a == ClassButton || a == ScopeButton) && sender && sender->geometry.id == a) {
        toggle(a);
        return 0;
      }
      if (dropdown) toggle(0);
      if (applied) {
        switch (a) {
        case ID_FIRST_PAGE: showPage(0); return 0;
        case ID_PREV_PAGE: showPage(m_page - 1); return 0;
        case ID_NEXT_PAGE: showPage(m_page + 1); return 0;
        case ID_LAST_PAGE: showPage(m_pageCount - 1); return 0;
        }
      }
      if (a == Search && sender && sender->geometry.id == a) {
        search();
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
  if (!installShopServices(host)) return false;
  zeroSecondaryPoints = host->SettingBool(kName, "ZeroSecondaryPoints");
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
  customize = manage || names || tips || images || searches;
  host->Log("%s: tab order %d, names %d, tips %d, images %d, global class/minimum %d/%d, tab search %d class/minimum %d/%d",
            kName, manage, names, tips, images, options[0].byClass, options[0].byLevel, tabSearch,
            options[1].byClass, options[1].byLevel);
  return ro::Hook(host, &UIWindow::DrawWrappedFormattedText, &PageLabel::draw, drawWrapped, kName) &&
         (!customize || ro::HookVirtual<&UICashShopWnd::OnCreate>(host, &ShopHook::CreateDetour, createShop, kName)) &&
         (!(manage || searches) || ro::HookVirtual<&UICashShopWnd::SendMsg>(host, &ShopHook::MessageDetour, sendShop, kName)) &&
         ro::HookVirtual<&UICashShopWnd::Paint>(host, &ShopHook::PaintDetour, paintShop, kName) &&
         (!searches || ro::HookVirtual<&UIEditCtrl::OnBeginEdit>(host, &EditHook::BeginEditDetour, beginEdit, kName)) &&
         (!searches || ro::HookVirtual<&UICashShopWnd::OnProcess>(host, &ShopHook::ProcessDetour, processShop, kName)) &&
         (!(images || order.size() == 10) || ro::HookVirtual<&UIBmpRadioBtn::Paint>(host, &RadioHook::PaintDetour, paintRadio, kName)) &&
         (!(options[0].byLevel || options[1].byLevel) || ro::HookVirtual<&UIEditCtrl::Synchronize>(host, &EditHook::SyncDetour, syncEdit, kName));
}
