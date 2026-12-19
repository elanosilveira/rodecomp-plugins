// The RmlUi context and the replaced windows' documents: created on the first frame (the renderer and the game's
// resources exist by then), updated and drawn once per frame after the game's windows, fed the game's mouse and
// keyboard.
// - A document is shown while its game window exists and is visible, so every way the game opens or closes a window
//   (hotkeys, scripts, packets) drives it. Its position is saved in CustomUI/layout.ini when dragged.
// - CustomUI/theme.rcss (after the built-in sheet) and CustomUI/<key>.rml (instead of the built-in body) are re-read
//   when their modification time changes, checked once per second.
// - The GameControl panel (Plugin.cpp) switches the whole replacement off and on (SetEnabled) and changes the theme,
//   size and opacity in game (Restyle).
#include "CustomUI.h"

#include "RoPlugin.h"

#include "Client/Input/Mouse.h"
#include "Client/Mode/CGameMode.h"
#include "Client/Mode/ModeMessage.h"
#include "Client/Mode/ModeMgr.h"
#include "Network/TextEncoding.h"
#include "Render/Renderer.h"
#include "UI/Dialogs/UIMessageBox.h"
#include "UI/Dialogs/UIMessageBoxAutoreturn.h"
#include "UI/Window/UIWindow.h"
#include "UI/Window/UIWindowMgr.h"
#include "UI/Window/WindowId.h"

#include <windows.h>

#include <cmath>
#include <cstdio>
#include <fstream>
#include <jsoncons/json.hpp>
#include <map>
#include <sstream>

namespace {
  using namespace cui;

  struct Document {
    std::unique_ptr<Window> window;
    Rml::ElementDocument* document = nullptr;
    std::unique_ptr<Rml::DataTypeRegister> types;
    Rml::DataModelHandle model;
    std::string markupFile;  // the CustomUI/<key>.rml its document was made from, "" built-in
    FILETIME markupTime{};
    bool shown = false;
    bool placed = false;  // a saved or dragged position
    bool opening = false;
    bool nativeMoved = false;
    float previousHeight = 0;
    bool reported = false;  // first appearance logged
    float x = 0, y = 0;
  };

  class System final : public Rml::SystemInterface {
  public:
    double GetElapsedTime() override { return static_cast<double>(GetTickCount64()) / 1000.0; }
    bool LogMessage(Rml::Log::Type type, const Rml::String& message) override {
      if (type <= Rml::Log::LT_WARNING && m_logged < 50) {
        ++m_logged;
        g_host->Log("%s: %s", kName, message.c_str());
      }
      return true;
    }
    void SetClipboardText(const Rml::String& text) override {
      const std::wstring wide = Wide(text);
      if (!OpenClipboard(nullptr)) {
        return;
      }
      EmptyClipboard();
      if (HGLOBAL memory = GlobalAlloc(GMEM_MOVEABLE, (wide.size() + 1) * sizeof(wchar_t))) {
        std::memcpy(GlobalLock(memory), wide.c_str(), (wide.size() + 1) * sizeof(wchar_t));
        GlobalUnlock(memory);
        SetClipboardData(CF_UNICODETEXT, memory);
      }
      CloseClipboard();
    }
    void GetClipboardText(Rml::String& text) override {
      text.clear();
      if (!OpenClipboard(nullptr)) {
        return;
      }
      if (HANDLE data = GetClipboardData(CF_UNICODETEXT)) {
        const auto* wide = static_cast<const wchar_t*>(GlobalLock(data));
        const int bytes = WideCharToMultiByte(CP_UTF8, 0, wide, -1, nullptr, 0, nullptr, nullptr);
        text.resize(bytes > 0 ? bytes - 1 : 0);
        WideCharToMultiByte(CP_UTF8, 0, wide, -1, text.data(), bytes, nullptr, nullptr);
        GlobalUnlock(data);
      }
      CloseClipboard();
    }

    static std::wstring Wide(const std::string& utf8) {
      std::wstring out(utf8.size(), L'\0');
      out.resize(MultiByteToWideChar(CP_UTF8, 0, utf8.data(), static_cast<int>(utf8.size()), out.data(), static_cast<int>(out.size())));
      return out;
    }

  private:
    int m_logged = 0;
  };

  System g_system;
  bool g_enabled = true;
  bool g_started;
  bool g_failed;
  Rml::Context* g_context;
  std::vector<Document> g_documents;
  Rml::SharedPtr<Rml::StyleSheetContainer> g_sheet;
  float g_sheetOpacity;  // the opacity g_sheet was built with
  std::string g_themeClass;
  bool g_restyle;  // g_settings' look changed (Restyle), applied by a later Frame
  DWORD g_styledAt;
  FILETIME g_userSheetTime{};
  DWORD g_lastCheck;
  int g_width, g_height;

  bool g_buttons[2];      // as RmlUi last saw them
  // A title-bar drag, driven here from the game's mouse: RmlUi's <handle> needs per-move events it doesn't get.
  struct TitleDrag {
    Rml::ElementDocument* document = nullptr;
    Rml::Vector2f grab;
  } g_titleDrag;
  bool g_menuDragging;  // the Menu's own title drag was seen (Dock)
  bool g_layoutDirty;

  std::vector<std::function<void()>> g_deferred;

  // Anchor interactive hints while crossing the gap between a slot and its links.
  struct HoverModel {
    std::string title, body;
    float x = 0, y = 0;
  };
  HoverModel g_hover;
  Rml::DataModelHandle g_hoverModel;
  Rml::ElementDocument* g_hoverDocument;
  bool g_hoverWanted;
  DWORD g_hoverLastSeen;
  std::string g_hoverTitle, g_hoverBody;

  constexpr const char* kHoverMarkup =
    R"(<div class="cui-tooltip-title">{{title}}</div><div class="cui-tooltip-body" data-rml="body"></div>)";

  std::string Folder() {
    char path[MAX_PATH];
    GetModuleFileNameA(nullptr, path, MAX_PATH);
    std::string folder(path);
    folder.resize(folder.find_last_of("\\/") + 1);
    return folder + "CustomUI\\";
  }

  bool ReadFile(const std::string& path, std::string& text, FILETIME& time) {
    WIN32_FILE_ATTRIBUTE_DATA data;
    if (!GetFileAttributesExA(path.c_str(), GetFileExInfoStandard, &data)) {
      return false;
    }
    time = data.ftLastWriteTime;
    std::ifstream file(path, std::ios::binary);
    std::ostringstream content;
    content << file.rdbuf();
    text = content.str();
    return true;
  }

  bool Changed(const std::string& path, const FILETIME& known) {
    WIN32_FILE_ATTRIBUTE_DATA data;
    const bool exists = GetFileAttributesExA(path.c_str(), GetFileExInfoStandard, &data) != 0;
    const bool knownExists = known.dwLowDateTime != 0 || known.dwHighDateTime != 0;
    if (!exists) {
      return knownExists;
    }
    return CompareFileTime(&data.ftLastWriteTime, &known) != 0;
  }

  std::string LayoutPath() { return Folder() + "layout.ini"; }

  // The Menu is magnetised under Basic Info: it follows it while docked (default), leaves the dock when the
  // player drags it away, and docks again when dropped close to Basic Info's bottom edge. The dock is saved in
  // layout.ini as "menudock 1|0".
  bool g_menuDocked = true;

  // key -> "x y"
  std::map<std::string, std::pair<float, float>> ReadLayout() {
    std::map<std::string, std::pair<float, float>> layout;
    std::ifstream file(LayoutPath());
    std::string key;
    float x, y;
    while (file >> key >> x >> y) {
      layout[key] = {x, y};
    }
    return layout;
  }
  bool ReadMenuDock() {
    std::ifstream file(LayoutPath());
    std::string line;
    while (std::getline(file, line)) {
      if (line.rfind("menudock ", 0) == 0) return line != "menudock 0";
    }
    return true;
  }

  void WriteLayout() {
    CreateDirectoryA(Folder().c_str(), nullptr);
    auto layout = ReadLayout();
    for (const Document& d : g_documents) {
      if (d.placed && !d.window->NativePosition()) {
        layout[d.window->Key()] = {d.x, d.y};
      }
    }
    std::ofstream file(LayoutPath(), std::ios::trunc);
    for (const auto& [key, position] : layout) {
      file << key << ' ' << position.first << ' ' << position.second << '\n';
    }
    file << "menudock " << (g_menuDocked ? 1 : 0) << '\n';
  }

  void LoadSheet() {
    std::string custom;
    g_userSheetTime = {};
    ReadFile(Folder() + "theme.rcss", custom, g_userSheetTime);
    g_sheet = Rml::Factory::InstanceStyleSheetString(ThemeSheet() + "\n" + custom);
    g_sheetOpacity = g_settings.opacity;
  }

  // The body class of the documents for the theme in g_settings (Theme.cpp's rules per theme).
  std::string ThemeClass() {
    std::string name = "theme-" + g_settings.theme;
    for (char& c : name) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return name;
  }

  // Share the parsed rules but keep media-query invalidation local to each document.
  void ApplySheet(Rml::ElementDocument& document) {
    if (g_sheet) document.SetStyleSheetContainer(g_sheet->CombineStyleSheetContainer(Rml::StyleSheetContainer{}));
  }

  Rml::ElementDocument* CreateDocument(const std::string& key, const std::string& classes, const std::string& body) {
    // LoadDocumentFromMemory performs an initial layout before the shared sheet can be attached.
    const std::string rml = "<rml><head><style>body { font-family: 'Segoe UI'; }</style></head><body class=\"" + classes + " " + g_themeClass +
                            "\" data-model=\"" + key + "\">" + body + "</body></rml>";
    auto* document = g_context->LoadDocumentFromMemory(rml, key);
    if (document) ApplySheet(*document);
    return document;
  }

  void LoadHover() {

    g_hoverDocument = CreateDocument("hover", "cui-hover", kHoverMarkup);
  }

  // Shows the tooltip a window asked for this frame, next to the pointer and inside the screen, or hides it.
  void PlaceHover() {
    if (!g_hoverDocument) {
      return;
    }
    auto* hover = g_context->GetHoverElement();
    const bool inside = hover && hover->GetOwnerDocument() == g_hoverDocument;
    if (inside) g_hoverLastSeen = GetTickCount();
    if (!g_hoverWanted) {
      if (g_hoverDocument->IsVisible() && (g_buttons[0] || GetTickCount() - g_hoverLastSeen > 220) && !inside) {
        g_hoverDocument->Hide();
      }
      return;
    }
    g_hoverWanted = false;
    g_hoverLastSeen = GetTickCount();
    const bool changed = !g_hoverDocument->IsVisible() || g_hover.title != g_hoverTitle || g_hover.body != g_hoverBody;
    if (!changed) return;
    Set(g_hoverModel, "title", g_hover.title, g_hoverTitle);
    Set(g_hoverModel, "body", g_hover.body, g_hoverBody);
    g_hoverDocument->SetScrollTop(0);
    if (!g_hoverDocument->IsVisible()) {
      g_hoverDocument->Show(Rml::ModalFlag::None, Rml::FocusFlag::None);
    }
    g_hoverDocument->PullToFront();
    // data-rml changes layout on Context::Update, not on DirtyVariable.
    g_context->Update();
    const float w = g_hoverDocument->GetOffsetWidth(), h = g_hoverDocument->GetOffsetHeight();
    float x = static_cast<float>(g_mouse.x) + 18.0f, y = static_cast<float>(g_mouse.y) + 18.0f;
    if (x + w > g_width) {
      x = std::max(0.0f, static_cast<float>(g_mouse.x) - w - 8.0f);
    }
    y = std::clamp(y, 0.f, std::max(0.f, g_height - h));
    if (x != g_hover.x || y != g_hover.y) {
      g_hover.x = x, g_hover.y = y;
      g_hoverDocument->SetProperty("left", std::to_string(x) + "px");
      g_hoverDocument->SetProperty("top", std::to_string(y) + "px");
    }
  }

  std::unique_ptr<Window> MakeWindow(const std::string& key) {
#define CUI_WINDOW_SHARED(Name, Key) if (key == Key) return Make##Name();
#define CUI_WINDOW(Name, Key) CUI_WINDOW_SHARED(Name, Key)
#include "AdditionalWindows.inc"
#undef CUI_WINDOW
#undef CUI_WINDOW_SHARED
    if (key == "basicinfo") return MakeBasicInfo();
    if (key == "status") return MakeStatus();
    if (key == "inventory") return MakeInventory();
    if (key == "equipment") return MakeEquipment();
    if (key == "skills") return MakeSkills();
    if (key == "tooltip") return MakeTooltip();
    if (key == "roundtooltip") return MakeRoundTooltip();
    if (key == "map") return MakeMap();
    if (key == "minimap") return MakeMinimap();
    if (key == "minimapzoom") return MakeMinimapZoom();
    if (key == "guild") return MakeGuild();
    if (key == "quests") return MakeQuests();
    if (key == "questdetail") return MakeQuestDetail();
    if (key == "questrecommendation") return MakeQuestRecommendation();
    if (key == "friends") return MakeFriends();
    if (key == "escoption") return MakeEscOption();
    if (key == "options") return MakeOptions();
    if (key == "menu") return MakeMenu();
    return nullptr;
  }

  void Load(Document& d) {
    if (d.document) {
      d.document->Close();
      d.document = nullptr;
    }
    std::string body = d.window->Markup();
    d.markupFile = Folder() + d.window->Key() + ".rml";
    std::string custom;
    if (ReadFile(d.markupFile, custom, d.markupTime)) {
      body = custom;
    } else {
      d.markupTime = {};
    }
    const std::string classes = std::string("cui-window cui-") + d.window->Key() + " " + d.window->BodyClass();
    d.document = CreateDocument(d.window->Key(), classes, body);
    if (!d.document && !custom.empty()) {
      g_host->Log("%s: %s could not be read, the built-in %s window is used", kName, d.markupFile.c_str(), d.window->Key());
      d.document = CreateDocument(d.window->Key(), classes, d.window->Markup());
    }
    if (d.document) {
      d.document->SetProperty("left", std::to_string(d.x) + "px");
      d.document->SetProperty("top", std::to_string(d.y) + "px");
      if (d.shown) {
        d.document->Show(Rml::ModalFlag::None, Rml::FocusFlag::None);
      }
    }
  }

  void Start() {
    g_started = true;
    Rml::SetSystemInterface(&g_system);
    Rml::SetRenderInterface(Renderer());
    Rml::SetFontEngineInterface(Fonts());
    if (!Rml::Initialise()) {
      g_failed = true;
      g_host->Log("%s: the UI engine failed to start, the game's windows stay", kName);
      return;
    }
    g_width = g_renderer->viewport.width;
    g_height = g_renderer->viewport.height;
    g_context = Rml::CreateContext("game", {g_width, g_height});
    g_context->SetDensityIndependentPixelRatio(g_settings.scale);
    g_themeClass = ThemeClass();
    LoadSheet();

    if (Rml::DataModelConstructor hover = g_context->CreateDataModel("hover")) {
      BindLinks(hover);
      hover.Bind("title", &g_hover.title);
      hover.Bind("body", &g_hover.body);
      g_hoverModel = hover.GetModelHandle();
    }
    LoadHover();

    const auto layout = ReadLayout();
    g_menuDocked = ReadMenuDock();
    g_documents.reserve(g_settings.windows.size());
    std::vector<std::string> seen;
    for (const std::string& key : g_settings.windows) {
      // "additional" may repeat a key the list names explicitly.
      if (std::find(seen.begin(), seen.end(), key) != seen.end()) continue;
      seen.push_back(key);
      std::unique_ptr<Window> window = MakeWindow(key);
      if (!window) {
        g_host->Log("%s: Windows: no window named %s, ignored", kName, key.c_str());
        continue;
      }
      Document d;
      d.window = std::move(window);
      auto found = layout.find(d.window->Key());
      if (found != layout.end() && !d.window->FollowsGame() && !d.window->NativePosition()) {
        d.x = found->second.first;
        d.y = found->second.second;
        d.placed = true;
      }
      // Document variants can bind the same row type without sharing registration order.
      d.types = std::make_unique<Rml::DataTypeRegister>();
      Rml::DataModelConstructor model = g_context->CreateDataModel(d.window->Key(), d.types.get());
      if (!model) {
        g_host->Log("%s: unable to bind window %s (duplicate key?)", kName, key.c_str());
        continue;
      }
      BindLinks(model);
      d.window->Bind(model);
      d.model = model.GetModelHandle();
      g_documents.push_back(std::move(d));
    }
    for (Document& d : g_documents) {
      Load(d);
    }
    g_host->Log("%s: started, %u window(s) replaced, dp ratio %.2f, theme %s", kName, static_cast<unsigned>(g_documents.size()),
                g_settings.scale, g_settings.theme.c_str());
  }

  void Reload() {
    const DWORD now = GetTickCount();
    if (now - g_lastCheck < 1000) {
      return;
    }
    g_lastCheck = now;
    const std::string sheet = Folder() + "theme.rcss";
    const bool restyle = Changed(sheet, g_userSheetTime);
    if (restyle) {
      LoadSheet();
      if (g_hoverDocument) ApplySheet(*g_hoverDocument);
    }
    for (Document& d : g_documents) {
      if (Changed(d.markupFile, d.markupTime)) {
        Load(d);
      } else if (restyle && d.document) {
        ApplySheet(*d.document);
      }
    }
  }

  const Document* DocumentAt() {
    Rml::Element* hover = g_context ? g_context->GetHoverElement() : nullptr;
    Rml::ElementDocument* document = hover ? hover->GetOwnerDocument() : nullptr;
    for (const Document& d : g_documents) {
      if (d.document && d.document == document) {
        return &d;
      }
    }
    return nullptr;
  }

  bool Visible(WindowId id) {
    UIWindow* window = cui::Lookup(id);
    return window && window->geometry.visible;
  }

  // Native prompts and popup menus must remain clickable above the documents.
  int ModalId(UIWindow* top) {
    const auto found = g_windowMgr.windows.find(static_cast<WindowId>(top->geometry.id));
    if (found != g_windowMgr.windows.end() && found->second == top) return top->geometry.id;
    if (dynamic_cast<UIMessageBox*>(top)) return kModalId;
    if (dynamic_cast<UIMessageBoxAutoreturn*>(top)) return kAutoReturnId;
    return -1;
  }

  bool Registered(int id) {
    for (const auto& d : g_documents) {
      if (d.document && d.window->Id() == id) return true;
    }
    return false;
  }

  bool NativeOverlay() {
    if (auto* top = g_windowMgr.Top()) {
      const int id = ModalId(top);
      return id == -1 || !Registered(id);
    }
    for (WindowId id : {WID_MENUWND, WID_HOTKEYWND, WID_TIPBOXWND}) {
      if (Visible(id) && !Registered(id)) return true;
    }
    return false;
  }

  // Prefer the game's location. Only on first open, try the adjacent free edges of existing windows.
  // Saved positions always win, even when the player deliberately stacks panels.
  // A document's on-screen size: a Controls window's body can lay out narrower than the panel inside it.
  Rml::Vector2f Extent(Rml::ElementDocument* document) {
    Rml::Vector2f size{document->GetOffsetWidth(), document->GetOffsetHeight()};
    if (Rml::Element* panel = document->GetFirstChild()) {
      size.x = std::max(size.x, panel->GetOffsetWidth());
      size.y = std::max(size.y, panel->GetOffsetHeight());
    }
    return size;
  }

  // Where a docked Menu goes; false when Basic Info isn't shown.
  bool MenuDock(float& x, float& y) {
    auto* info = cui::FindDocument("basicinfo");
    if (!g_menuDocked || !info || !info->IsVisible()) return false;
    x = std::round(info->GetAbsoluteLeft());
    y = std::round(info->GetAbsoluteTop() + Extent(info).y);
    return true;
  }

  // Each frame for the Menu: follow Basic Info while docked; a drag of the Menu itself undocks it, and its drop
  // within kSnap of the dock point docks it again (and snaps it there).
  void Dock(Document& d) {
    float x, y;
    if (g_titleDrag.document == d.document) {
      g_menuDragging = true;
      return;
    }
    if (g_menuDragging) {
      g_menuDragging = false;
      const bool was = g_menuDocked;
      g_menuDocked = true;
      const float snap = 24 * g_settings.scale;
      g_menuDocked = MenuDock(x, y) && std::abs(d.document->GetAbsoluteLeft() - x) < snap &&
                     std::abs(d.document->GetAbsoluteTop() - y) < snap;
      if (was != g_menuDocked) g_layoutDirty = true;
    }
    if (!MenuDock(x, y)) return;
    if (d.document->GetAbsoluteLeft() != x || d.document->GetAbsoluteTop() != y) {
      d.document->SetProperty(Rml::PropertyId::Left, Rml::Property(x, Rml::Unit::PX));
      d.document->SetProperty(Rml::PropertyId::Top, Rml::Property(y, Rml::Unit::PX));
    }
  }

  bool IsCornerAnchor(const Document& d) {
    return d.window->Id() == WID_BASICINFOWND || d.window->Id() == WID_MINIMAPZOOMWND;
  }
  // Within 24dp of its corner, an anchor sits exactly in it (Basic Info top-left, the minimap top-right).
  void SnapToCorner(Document& d, float width) {
    const float snap = 24 * g_settings.scale;
    const float cornerX = d.window->Id() == WID_MINIMAPZOOMWND ? std::max(0.f, g_width - width) : 0.f;
    if (std::abs(d.x - cornerX) < snap && d.y < snap) d.x = cornerX, d.y = 0;
  }

  bool CenterPrompt(int id) {
    return id == cui::kModalId || id == cui::kAutoReturnId || id == WID_WAITWND;
  }

  void Place(Document& d) {
    const Rml::Vector2f extent = Extent(d.document);
    const float w = extent.x, h = extent.y;
    const float maxX = std::max(0.f, g_width - w), maxY = std::max(0.f, g_height - h);
    if (CenterPrompt(d.window->Id())) {
      d.x = std::round(maxX / 2);
      d.y = std::round(maxY / 2);
      d.document->SetProperty(Rml::PropertyId::Left, Rml::Property(d.x, Rml::Unit::PX));
      d.document->SetProperty(Rml::PropertyId::Top, Rml::Property(d.y, Rml::Unit::PX));
      return;
    }
    // The two HUD anchors start in their corners, where players look for them: Basic Info top-left, the minimap
    // top-right. A saved position near the corner snaps back to it; one dragged clearly away is kept.
    if (IsCornerAnchor(d)) {
      if (!d.placed) {
        d.x = d.window->Id() == WID_MINIMAPZOOMWND ? maxX : 0.f;
        d.y = 0;
      }
      SnapToCorner(d, w);
      d.document->SetProperty(Rml::PropertyId::Left, Rml::Property(std::round(d.x), Rml::Unit::PX));
      d.document->SetProperty(Rml::PropertyId::Top, Rml::Property(std::round(d.y), Rml::Unit::PX));
      return;  // other windows move off an anchor, not the other way round
    }
    if (d.window->Id() == WID_MENUICONWND && MenuDock(d.x, d.y)) {
      d.document->SetProperty(Rml::PropertyId::Left, Rml::Property(d.x, Rml::Unit::PX));
      d.document->SetProperty(Rml::PropertyId::Top, Rml::Property(d.y, Rml::Unit::PX));
      return;  // docked: it goes under Basic Info even if something else is there
    }
    const float originX = std::clamp(d.x, 0.f, maxX), originY = std::clamp(d.y, 0.f, maxY);
    float x = originX, y = originY;
    struct Rect { float left, top, right, bottom; };
    std::vector<Rect> used;
    const float gap = std::round(8 * g_settings.scale);
    for (const Document& other : g_documents) {
      // A document still waiting for its first placement has no meaningful position yet, except a bar the game
      // already placed (shortcuts and quick slots open together).
      if (&other == &d || !other.shown || !other.document || other.window->FollowsGame()) continue;
      if (other.opening && !other.window->NativePosition()) continue;
      // Of two native bars opening on the same frame, the first keeps its spot and the second moves off it.
      if (other.opening && d.window->NativePosition() && &other > &d) continue;
      const Rml::Vector2f size = Extent(other.document);
      used.push_back({other.x - gap, other.y - gap, other.x + size.x + gap, other.y + size.y + gap});
    }
    for (WindowId id : {WID_SHORTCUTWND, WID_QUIKSLOTWND, WID_CHATWND}) {
      if (cui::Replaces(id)) continue;  // their documents are already in `used`
      if (UIWindow* window = cui::Lookup(id); window && window->geometry.visible) {
        const auto& r = window->geometry;
        used.push_back({r.x - gap, r.y - gap, r.x + r.width + gap, r.y + r.height + gap});
      }
    }
    float bestArea = w * h * (used.size() + 1), bestDistance = 0;
    const auto consider = [&](float left, float top) {
      left = std::clamp(left, 0.f, maxX);
      top = std::clamp(top, 0.f, maxY);
      float area = 0;
      for (const auto& r : used) {
        area += std::max(0.f, std::min(left + w, r.right) - std::max(left, r.left)) *
                std::max(0.f, std::min(top + h, r.bottom) - std::max(top, r.top));
      }
      const float distance = std::abs(left - originX) + std::abs(top - originY);
      if (area < bestArea || (area == bestArea && distance < bestDistance)) {
        x = left, y = top, bestArea = area, bestDistance = distance;
      }
    };
    consider(x, y);
    if (bestArea > 0) {
      for (const auto& a : used) {
        for (float left : {originX, a.left - w, a.right}) {
          consider(left, originY);
          for (const auto& b : used) {
            consider(left, b.top - h);
            consider(left, b.bottom);
          }
        }
      }
    }
    d.x = x = std::round(x);
    d.y = y = std::round(y);
    d.document->SetProperty(Rml::PropertyId::Left, Rml::Property(x, Rml::Unit::PX));
    d.document->SetProperty(Rml::PropertyId::Top, Rml::Property(y, Rml::Unit::PX));
  }

  // Keeps the documents inside the screen and notes a drag's new position.
  void Track(Document& d) {
    if (!d.document) {
      return;
    }
    const Rml::Vector2f at = d.document->GetAbsoluteOffset(Rml::BoxArea::Border);
    const Rml::Vector2f extent = Extent(d.document);
    const float w = extent.x, h = extent.y;
    float x = std::clamp(at.x, 0.0f, std::max(0.0f, static_cast<float>(g_width) - w));
    float y = std::clamp(at.y, 0.0f, std::max(0.0f, static_cast<float>(g_height) - h));
    if (x != at.x || y != at.y) {
      d.document->SetProperty("left", std::to_string(x) + "px");
      d.document->SetProperty("top", std::to_string(y) + "px");
    }
    if (!d.window->FollowsGame() && (x != d.x || y != d.y)) {
      d.x = x, d.y = y;
      // A drop near its corner snaps an anchor into it, once the drag is over.
      if (IsCornerAnchor(d) && !g_titleDrag.document) {
        SnapToCorner(d, w);
        if (d.x != x || d.y != y) {
          d.document->SetProperty("left", std::to_string(d.x) + "px");
          d.document->SetProperty("top", std::to_string(d.y) + "px");
        }
      }
      if (d.window->NativePosition()) {
        d.nativeMoved = true;
      } else {
        d.placed = true;
        g_layoutDirty = true;
      }

    }
  }

  Rml::Input::KeyIdentifier KeyOf(WPARAM key) {
    using namespace Rml::Input;
    if (key >= 'A' && key <= 'Z') {
      return static_cast<KeyIdentifier>(KI_A + (key - 'A'));
    }
    if (key >= '0' && key <= '9') {
      return static_cast<KeyIdentifier>(KI_0 + (key - '0'));
    }
    switch (key) {
    case VK_BACK: return KI_BACK;
    case VK_TAB: return KI_TAB;
    case VK_RETURN: return KI_RETURN;
    case VK_ESCAPE: return KI_ESCAPE;
    case VK_SPACE: return KI_SPACE;
    case VK_LEFT: return KI_LEFT;
    case VK_RIGHT: return KI_RIGHT;
    case VK_UP: return KI_UP;
    case VK_DOWN: return KI_DOWN;
    case VK_HOME: return KI_HOME;
    case VK_END: return KI_END;
    case VK_DELETE: return KI_DELETE;
    case VK_PRIOR: return KI_PRIOR;
    case VK_NEXT: return KI_NEXT;
    default: return KI_UNKNOWN;
    }
  }

  int Modifiers() {
    int state = 0;
    if (GetKeyState(VK_CONTROL) & 0x8000) state |= Rml::Input::KM_CTRL;
    if (GetKeyState(VK_SHIFT) & 0x8000) state |= Rml::Input::KM_SHIFT;
    if (GetKeyState(VK_MENU) & 0x8000) state |= Rml::Input::KM_ALT;
    return state;
  }

  // A text field of a document has the focus.
  bool Typing() {
    if (!g_context) {
      return false;
    }
    Rml::Element* focus = g_context->GetFocusElement();
    if (!focus) {
      return false;
    }
    const Rml::String& tag = focus->GetTagName();
    if (tag != "input") return tag == "textarea";
    const auto type = focus->GetAttribute<Rml::String>("type", "text");
    return type == "text" || type == "password" || type == "number";
  }

  // Applies a Restyle to the documents, in the frame like every other change to them. A slider being dragged changes
  // the look on every move: the sheet is rebuilt at most every 100 ms, the last value always applied.
  void ApplyStyle() {
    const DWORD now = GetTickCount();
    if (now - g_styledAt < 100) return;
    g_styledAt = now;
    g_restyle = false;
    if (g_context->GetDensityIndependentPixelRatio() != g_settings.scale) {
      g_context->SetDensityIndependentPixelRatio(g_settings.scale);
      // Every text size changed: the glyph atlas and the fonts start over, rather than keep each size the slider
      // passes through until the atlas is full (new glyphs would no longer show).
      Rml::ReleaseFontResources();
    }
    const std::string themeClass = ThemeClass();
    const bool theme = themeClass != g_themeClass;
    if (!theme && g_sheetOpacity == g_settings.opacity) return;
    if (theme) {
      g_windowMgr.InvalidateAll();  // the labels over the world repaint in the theme's colours (WorldLabels.cpp)
      for (Document& d : g_documents) {
        if (!d.document) continue;
        d.document->SetClass(g_themeClass, false);
        d.document->SetClass(themeClass, true);
      }
      if (g_hoverDocument) {
        g_hoverDocument->SetClass(g_themeClass, false);
        g_hoverDocument->SetClass(themeClass, true);
      }
      g_themeClass = themeClass;
      // Game text is coloured for the theme's panel (TextColour): the shown windows drop what they cached (OnHide,
      // as when they close) and build it again on their next Update, where they are.
      for (Document& d : g_documents) {
        if (d.shown) d.window->OnHide();
      }
    }
    LoadSheet();
    if (g_hoverDocument) ApplySheet(*g_hoverDocument);
    for (Document& d : g_documents) {
      if (d.document) ApplySheet(*d.document);
    }
  }
}

bool cui::Enabled() {
  return g_enabled;
}

void cui::SetEnabled(bool on) {
  if (g_enabled == on) return;
  g_enabled = on;
  // The labels over the world repaint in the theme or in the game's colours (WorldLabels.cpp).
  g_windowMgr.InvalidateAll();
  if (on || !g_context) return;  // on: the next frame shows the documents of the open game windows
  // No press, drag, hover or text entry may carry over to when the documents come back. The pointer leaves first, so
  // releasing the buttons clicks nothing (the release of a drag moves it back over the documents: it leaves again);
  // what a drag's end queues is dropped with the other deferred actions.
  g_context->ProcessMouseLeave();
  for (int button = 0; button < 2; ++button) {
    if (g_buttons[button]) {
      g_context->ProcessMouseButtonUp(button, Modifiers());
      g_buttons[button] = false;
    }
  }
  g_context->ProcessMouseLeave();
  if (Rml::Element* focus = g_context->GetFocusElement()) focus->Blur();
  g_titleDrag = {};
  g_menuDragging = false;
  for (Document& d : g_documents) {
    // As Frame does after a drag: the game's bar shows where the player moved ours.
    if (d.nativeMoved) {
      d.nativeMoved = false;
      if (UIWindow* window = Lookup(d.window->Id())) {
        window->Move(static_cast<int>(d.x), static_cast<int>(d.y));
        window->StoreInfo();
      }
    }
    // Frame shows it again, from scratch, once on while its game window is open.
    if (d.shown) {
      if (d.document) d.document->Hide();
      d.window->OnHide();
      d.shown = false;
    }
    d.opening = false;
  }
  if (g_hoverDocument && g_hoverDocument->IsVisible()) g_hoverDocument->Hide();
  g_hoverWanted = false;
  g_deferred.clear();
  if (g_layoutDirty) {
    g_layoutDirty = false;
    WriteLayout();
  }
  if (g_modeMgr.currentMode) g_modeMgr.currentMode->SetCursorAction(CURSOR_ACTION_DEFAULT);
}

void cui::Restyle() {
  g_restyle = true;
  // Without the engine, only the labels over the world show the theme (ApplyStyle repaints them otherwise).
  if (!g_context) g_windowMgr.InvalidateAll();
}

cui::Usage cui::CurrentUsage() {
  Usage usage{g_started, g_failed, 0, 0};
  for (const Document& d : g_documents) {
    usage.replaced += d.document != nullptr;
    usage.shown += d.shown;
  }
  return usage;
}

const char* cui::WindowsJson() {
  using Json = jsoncons::ojson;
  static std::string reply;
  reply = "[";
  for (const Document& d : g_documents) {
    Json row(jsoncons::json_object_arg, {{"key", d.window->Key()}, {"id", d.window->Id()},
      {"replaced", d.document != nullptr}, {"shown", d.shown}, {"placed", d.placed},
      {"follows_game", d.window->FollowsGame()}});
    if (d.shown) {
      const auto size = Extent(d.document);
      row["x"] = d.document->GetAbsoluteLeft();
      row["y"] = d.document->GetAbsoluteTop();
      row["width"] = size.x;
      row["height"] = size.y;
    } else if (d.placed) {
      row["x"] = d.x;
      row["y"] = d.y;
    }
    if (reply.size() > 1) reply += ',';
    row.dump(reply);
  }
  reply += ']';
  return reply.c_str();
}

void cui::FinishDrop() {
  CGameMode* game = g_modeMgr.GetGameMode();
  if (!game || game->drag.source == DRAG_NONE) return;
  UIWindow* prompt = Lookup(WID_ITEMDROPCNTWND);
  if (prompt && prompt->geometry.visible) return;
  game->SendMsg(MM_CANCEL_DRAG, 0, 0, 0, 0);
}

UIWindow* cui::Lookup(int id) {
  if (id == kModalId || id == kAutoReturnId) {
    auto* top = g_windowMgr.Top();
    return top && ModalId(top) == id ? top : nullptr;
  }
  // The game nulls only some of its typed window pointers on close (loginWnd stays set after the window is freed),
  // so a looked-up window must still be drawn by the manager and not waiting for deletion.
  UIWindow* window = g_windowMgr.LookupWindow(static_cast<WindowId>(id));
  if (!window) return nullptr;
  const auto& retired = g_windowMgr.retired;
  if (std::find(retired.begin(), retired.end(), window) != retired.end()) return nullptr;
  const auto& rendered = g_windowMgr.rendered;
  if (std::find(rendered.begin(), rendered.end(), window) != rendered.end()) return window;
  for (const auto& [key, overlay] : g_windowMgr.overlays) {
    if (overlay == window) return window;
  }
  // Mini party windows are drawn outside `rendered`.
  const auto& excluded = g_windowMgr.snapExcluded;
  if (std::find(excluded.begin(), excluded.end(), window) != excluded.end()) return window;
  // A tab or sub-window lives under a drawn window; compare pointers only, never touch the candidate.
  struct Search {
    static bool Under(const UIWindow* parent, const UIWindow* wanted) {
      for (const UIWindow* child : parent->m_children) {
        if (child == wanted || Under(child, wanted)) return true;
      }
      return false;
    }
  };
  for (const UIWindow* top : rendered) {
    if (Search::Under(top, window)) return window;
  }
  return nullptr;
}

void cui::VisitReplacements(void* data, void (*visit)(void*, int)) {
  if (!g_context || NativeOverlay()) return;
  for (const Document& d : g_documents) {
    if (d.document) visit(data, d.window->Id());
  }
}

bool cui::Replaces(int id) {
  return g_enabled && g_context && Registered(id) && !NativeOverlay();
}

void cui::Frame() {
  if (!g_started) {
    Start();
  }
  if (g_failed || !g_context) {
    return;
  }
  if (g_restyle) {
    ApplyStyle();
  }
  if (NativeOverlay()) {
    return;
  }
  if (g_renderer->viewport.width != g_width || g_renderer->viewport.height != g_height) {
    g_width = g_renderer->viewport.width;
    g_height = g_renderer->viewport.height;
    g_context->SetDimensions({g_width, g_height});
    if (g_hoverDocument) g_hoverDocument->Hide();
  }
  Reload();
  // The world map owns the viewport. Keep its Navigation strip free of floating HUD panels.
  UIWindow* top = g_windowMgr.Top();
  const bool worldMap = Visible(WID_ROMAPWND) && !top;
  Document* modal = nullptr;
  for (Document& d : g_documents) {
    const int id = d.window->Id();
    UIWindow* game = Lookup(id);
    if (game && game == top) modal = &d;
    const bool show = game && game->geometry.visible && d.document &&
                      !(id == WID_WAITWND && top && top != game && ModalId(top) == kModalId) &&
                      (!worldMap || id == WID_ROMAPWND || id == WID_TOOLTIPWND || id == WID_ROUNDBOXTOOLTIPWND ||
                       id == WID_NAVIGATIONV4WND || id == WID_NAVIGATIONRUIDEWND);
    if (show) d.window->Update(d.model);
    if (show && d.window->FollowsGame()) {
      const float x = static_cast<float>(game->geometry.x), y = static_cast<float>(game->geometry.y);
      if (x != d.x || y != d.y || !d.shown) {
        d.x = x, d.y = y;
        d.document->SetProperty("left", std::to_string(x) + "px");
        d.document->SetProperty("top", std::to_string(y) + "px");
      }
    }
    if (show != d.shown) {
      if (show) {
        if (!d.placed && !d.window->FollowsGame()) {  // where the game opens its window, until the player moves ours
          d.x = static_cast<float>(game->geometry.x);
          d.y = static_cast<float>(game->geometry.y);
          d.document->SetProperty("left", std::to_string(d.x) + "px");
          d.document->SetProperty("top", std::to_string(d.y) + "px");
        }
        d.document->Show(Rml::ModalFlag::None, Rml::FocusFlag::None);
        // Native-positioned bars keep the game's saved spot, but are moved off a panel they open on top of;
        // the move is stored back into the game window (Track → nativeMoved).
        d.opening = !d.window->FollowsGame() && (!d.placed || IsCornerAnchor(d) || CenterPrompt(id));
        d.document->PullToFront();
      } else {
        d.document->Hide();
        d.window->OnHide();
      }
    }
    if (show && d.document->IsModal() != (game == top)) {
      d.document->Show(game == top ? Rml::ModalFlag::Modal : Rml::ModalFlag::None, Rml::FocusFlag::Document);
    }
    d.shown = show;
  }
  if (modal && modal->shown) {
    modal->document->PullToFront();
    g_hoverWanted = false;
    if (g_hoverDocument && g_hoverDocument->IsVisible()) g_hoverDocument->Hide();
  }
  PlaceHover();
  g_context->Update();
  for (Document& d : g_documents) {
    if (d.shown && (d.window->Id() == WID_TOOLTIPWND || d.window->Id() == WID_ROUNDBOXTOOLTIPWND)) {
      Track(d);
    } else if (d.shown && !d.window->FollowsGame()) {
      const float height = d.document->GetOffsetHeight();
      const bool reposition = d.previousHeight != height &&
        ((!d.placed && d.window->Id() == WID_MENUICONWND) || CenterPrompt(d.window->Id()));
      d.previousHeight = height;
      if (d.opening || reposition) {
        d.opening = false;
        Place(d);
        d.document->UpdateDocument();
        d.document->PullToFront();
      }
      if (!d.reported) {
        d.reported = true;
        g_host->Log("%s: %s shown at %.0f,%.0f size %.0fx%.0f", kName, d.window->Key(), d.document->GetAbsoluteLeft(),
                    d.document->GetAbsoluteTop(), d.document->GetOffsetWidth(), height);
      }
      if (d.window->Id() == WID_MENUICONWND) Dock(d);
      Track(d);
      if (d.nativeMoved && !g_buttons[0] && !g_titleDrag.document) {
        d.nativeMoved = false;
        if (UIWindow* window = Lookup(d.window->Id())) {
          window->Move(static_cast<int>(d.x), static_cast<int>(d.y));
          window->StoreInfo();
        }
      }
    }
  }
  if (g_layoutDirty && !g_buttons[0] && !g_titleDrag.document) {
    g_layoutDirty = false;
    WriteLayout();
  }
  BeginRender();
  g_context->Render();
  FlushFonts();
}

bool cui::Mouse() {
  if (!g_context || NativeOverlay()) {
    return false;
  }
  g_context->ProcessMouseMove(g_mouse.x, g_mouse.y, Modifiers());
  // Match UIMinimapZoomWnd: the bare map accepts zoom, not world clicks.
  if (!g_buttons[0] && !g_buttons[1] && !g_mouse.wheel) {
    auto* hover = g_context->GetHoverElement();
    if (hover && hover->IsClassSet("map-passthrough")) return false;
  }
  const bool over = g_context->IsMouseInteracting();

  if (g_titleDrag.document) {
    if (g_mouse.buttons[0] == MOUSE_BUTTON_HELD || g_mouse.buttons[0] == MOUSE_BUTTON_PRESSED) {
      auto* doc = g_titleDrag.document;
      // The whole window stays on screen while it is dragged, not only once it is dropped.
      const Rml::Vector2f size = Extent(doc);
      const float x = std::clamp(std::round(g_mouse.x - g_titleDrag.grab.x), 0.f, std::max(0.f, g_width - size.x));
      const float y = std::clamp(std::round(g_mouse.y - g_titleDrag.grab.y), 0.f, std::max(0.f, g_height - size.y));
      doc->SetProperty(Rml::PropertyId::Left, Rml::Property(x, Rml::Unit::PX));
      doc->SetProperty(Rml::PropertyId::Top, Rml::Property(y, Rml::Unit::PX));
      return true;
    }
    g_titleDrag.document = nullptr;
  }
  if (over && g_mouse.buttons[0] == MOUSE_BUTTON_PRESSED) {
    // Title bars and other move handles, but never their buttons.
    for (auto* e = g_context->GetHoverElement(); e; e = e->GetParentNode()) {
      if (e->GetComputedValues().drag() == Rml::Style::Drag::Block) break;
      if (e->GetTagName() == "handle" && e->GetAttribute<Rml::String>("move_target", "") == "#document") {
        auto* doc = e->GetOwnerDocument();
        g_titleDrag = {doc, {g_mouse.x - doc->GetAbsoluteLeft(), g_mouse.y - doc->GetAbsoluteTop()}};
        doc->PullToFront();
        return true;
      }
      if (e->IsClassSet("cui-icon-button") || e->IsClassSet("cui-button") || e->GetTagName() == "input") break;
    }
  }

  if (!over && g_mouse.buttons[0] == MOUSE_BUTTON_PRESSED && Typing()) {
    g_context->GetFocusElement()->Blur();
  }
  // A press starts on a document or not; what follows until the release goes to the same side.
  for (int button = 0; button < 2; ++button) {
    const int state = g_mouse.buttons[button];
    const bool down = state == MOUSE_BUTTON_PRESSED || state == MOUSE_BUTTON_DOUBLE_CLICKED || state == MOUSE_BUTTON_HELD;
    if (down && !g_buttons[button] && (state != MOUSE_BUTTON_HELD)) {
      if (over) {
        g_context->ProcessMouseButtonDown(button, Modifiers());
        g_buttons[button] = true;
      }
    } else if (!down && g_buttons[button]) {
      g_context->ProcessMouseButtonUp(button, Modifiers());
      g_buttons[button] = false;
    }
  }
  if (g_mouse.wheel != 0 && over) {
    g_context->ProcessMouseWheel(static_cast<float>(-g_mouse.wheel) / WHEEL_DELTA, Modifiers());
  }
  const bool handled = g_context->IsMouseInteracting() || g_buttons[0] || g_buttons[1];
  // The game's cursor is its own animated sprite: over our documents nothing else updates it (the game's buttons
  // set CURSOR_ACTION_BUTTON in their OnMouseHover, UIButton.cpp:204). Follow the hovered element's RCSS cursor.
  if (handled && g_modeMgr.currentMode) {
    bool pointer = false;
    for (auto* e = g_context->GetHoverElement(); e && !pointer; e = e->GetParentNode()) {
      pointer = e->GetComputedValues().cursor() == "pointer";
    }
    g_modeMgr.currentMode->SetCursorAction(pointer ? CURSOR_ACTION_BUTTON : CURSOR_ACTION_DEFAULT);
  }
  // Let a game item/skill drop reach a native target outside our documents.
  return handled;
}

void cui::Defer(std::function<void()> action) {
  g_deferred.push_back(std::move(action));
}

void cui::RunDeferred() {
  // An action may open a modal box whose own frames run more input: take the list first.
  std::vector<std::function<void()>> actions;
  actions.swap(g_deferred);
  for (auto& action : actions) {
    action();
  }
}

Rml::ElementDocument* cui::FindDocument(const char* key) {
  for (const auto& d : g_documents) {
    if (std::strcmp(d.window->Key(), key) == 0) return d.document;
  }
  return nullptr;
}

UIWindow* cui::DropTarget(int& x, int& y) {
  const Document* d = DocumentAt();
  if (!d || !d->window->DropPosition(x, y)) return nullptr;
  auto* target = Lookup(d->window->Id());
  if (target) d->window->PrepareDrop();
  return target;
}

void cui::Hover(const std::string& title, const std::string& body) {
  g_hoverWanted = true;
  g_hoverTitle = title;
  g_hoverBody = body;
}

bool cui::Key(unsigned message, std::uintptr_t wParam, std::intptr_t lParam) {
  if (message != WM_KEYDOWN && message != WM_KEYUP && message != WM_CHAR) return false;
  if (NativeOverlay()) return false;
  if (!Typing()) {
    // lParam bit 30: the key was already down, an auto-repeat.
    if (message != WM_KEYDOWN || (lParam & (1 << 30)) || !g_context) return false;
    for (int i = g_context->GetNumDocuments() - 1; i >= 0; --i) {
      Rml::ElementDocument* document = g_context->GetDocument(i);
      if (!document->IsVisible()) continue;
      for (Document& d : g_documents) {
        if (d.document == document && d.shown && d.window->OnKey(static_cast<unsigned>(wParam))) return true;
      }
    }
    return false;
  }
  if (message == WM_KEYDOWN && wParam == VK_ESCAPE) {
    g_context->GetFocusElement()->Blur();
    return true;
  }
  switch (message) {
  case WM_KEYDOWN:
    g_context->ProcessKeyDown(KeyOf(wParam), Modifiers());
    return true;
  case WM_KEYUP:
    g_context->ProcessKeyUp(KeyOf(wParam), Modifiers());
    return true;
  case WM_CHAR:
    if (wParam >= 32) {
      char32_t codepoint = static_cast<char32_t>(wParam);
      g_context->ProcessTextInput(static_cast<Rml::Character>(codepoint));
    }
    return true;
  default:
    return false;
  }
}

std::string cui::Grouped(long long value) {
  std::string digits = std::to_string(value < 0 ? -value : value);
  for (int at = static_cast<int>(digits.size()) - 3; at > 0; at -= 3) digits.insert(static_cast<size_t>(at), ",");
  return value < 0 ? "-" + digits : digits;
}

std::string cui::ToUtf8(const char* text) {
  if (!text || !*text) {
    return {};
  }
  const int length = static_cast<int>(std::strlen(text));
  std::wstring wide(static_cast<size_t>(length), L'\0');
  wide.resize(MultiByteToWideChar(g_textCodePage, 0, text, length, wide.data(), length));
  std::string out(wide.size() * 3, '\0');
  out.resize(WideCharToMultiByte(CP_UTF8, 0, wide.data(), static_cast<int>(wide.size()), out.data(), static_cast<int>(out.size()), nullptr, nullptr));
  return out;
}

std::string cui::FromUtf8(const std::string& text) {
  const std::wstring wide = System::Wide(text);
  std::string out(wide.size() * 2, '\0');
  out.resize(WideCharToMultiByte(g_textCodePage, 0, wide.data(), static_cast<int>(wide.size()), out.data(), static_cast<int>(out.size()), nullptr, nullptr));
  return out;
}
