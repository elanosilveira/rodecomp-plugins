// CustomUI internals shared by its sources: the engine (Engine.cpp), RmlUi's interfaces onto the game (Render.cpp,
// Fonts.cpp), the built-in theme (Theme.cpp) and the replaced windows (Window*.cpp).
#ifndef RAGEXE_PLUGIN_CUSTOMUI_CUSTOMUI_H
#define RAGEXE_PLUGIN_CUSTOMUI_CUSTOMUI_H

#include <RmlUi/Core.h>

#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <vector>

struct RoHostApi;
struct ITEM_INFO;
class UIWindow;

namespace cui {
  constexpr const char* kName = "CustomUI";
  constexpr int kModalId = -1000;
  constexpr int kAutoReturnId = -1001;
  UIWindow* Lookup(int id);
  // Ends a drag after a drop, unless the drop opened the quantity prompt (WID_ITEMDROPCNTWND), which finishes the
  // pending drag itself: cancelling then would close the prompt at once and drop nothing.
  void FinishDrop();
#define CUI_WINDOW_SHARED(Name, Key) std::unique_ptr<Window> Make##Name();
#define CUI_WINDOW(Name, Key) CUI_WINDOW_SHARED(Name, Key) std::string Name##Sheet();
  class Window;
#include "AdditionalWindows.inc"
#undef CUI_WINDOW
#undef CUI_WINDOW_SHARED

  extern const RoHostApi* g_host;

  // One replaced game window: a document drawn by CustomUI while the game's window (Id()) exists and is visible. The
  // game's window keeps running underneath, hidden from the game's drawing and hit testing only.
  class Window {
  public:
    virtual ~Window() = default;
    // Its name in the settings, the layout file, its markup file (CustomUI/<key>.rml) and its body class (cui-<key>).
    virtual const char* Key() const = 0;
    virtual int Id() const = 0;
    // The built-in body of its document (inside <body>), with data bindings to the model named Key().
    virtual const char* Markup() const = 0;
    virtual void Bind(Rml::DataModelConstructor& model) = 0;
    // Once per frame while shown: reads the game's state and dirties what changed.
    virtual void Update(Rml::DataModelHandle model) = 0;
    virtual void OnHide() {}
    // Extra classes for the document body (e.g. "cui-framed" when an inner panel draws the window frame).
    virtual const char* BodyClass() const { return ""; }
    // A key press (WM_KEYDOWN, not repeats) while no text field has the focus, offered to the shown windows from the
    // front one back; true consumes it, so the game never sees it.
    virtual bool OnKey(unsigned) { return false; }
    // Shortcut bars share the game's per-character placement rather than the account-wide layout.
    virtual bool NativePosition() const { return false; }
    virtual bool DropPosition(int& x, int& y) const { x = y = 0; return true; }
    virtual void PrepareDrop() {}
    // Placed where the game places its window every frame (tooltips), never dragged or saved in the layout.
    virtual bool FollowsGame() const { return false; }
  };

  std::unique_ptr<Window> MakeBasicInfo();
  std::unique_ptr<Window> MakeStatus();
  std::unique_ptr<Window> MakeInventory();
  std::unique_ptr<Window> MakeEquipment();
  std::unique_ptr<Window> MakeSkills();
  std::unique_ptr<Window> MakeTooltip();
  std::unique_ptr<Window> MakeRoundTooltip();
  std::unique_ptr<Window> MakeMap();
  std::unique_ptr<Window> MakeMinimap();
  std::unique_ptr<Window> MakeMinimapZoom();
  std::unique_ptr<Window> MakeGuild();
  std::unique_ptr<Window> MakeQuests();
  std::unique_ptr<Window> MakeQuestDetail();
  std::unique_ptr<Window> MakeQuestRecommendation();
  std::unique_ptr<Window> MakeFriends();
  std::unique_ptr<Window> MakeEscOption();
  std::unique_ptr<Window> MakeOptions();
  std::unique_ptr<Window> MakeMenu();
  std::string MenuSheet();
  std::string EquipmentSheet();
  bool InstallMinimap(const RoHostApi* host);
  // WorldLabels.cpp: characters' HP/SP bars, shop signboards and chat balloons drawn in the theme.
  bool InstallWorldLabels(const RoHostApi* host);
  struct MapView {
    float zoom = 1, x = 0, y = 0;
    Rml::Vector2f press, start;
    bool panned = false;
    void Bind(Rml::DataModelConstructor& c);
    void Reset(Rml::DataModelHandle h);
  };
  void FitMapLayer(Rml::Element& canvas, std::size_t first, float x, float y, float width, float height);
  std::string MapSheet();
  std::string MinimapSheet();
  std::string GuildSheet();
  std::string QuestsSheet();
  std::string QuestDetailSheet();
  std::string FriendsSheet();
  std::string EscOptionSheet();
  std::string OptionsSheet();

  // Assigns and dirties a model variable when its value changed.
  template <class T>
  void Set(Rml::DataModelHandle model, const char* name, T& field, const T& value) {
    if (!(field == value)) {
      field = value;
      model.DirtyVariable(name);
    }
  }

  // FNV-1a over values, to notice a change in a game list without copying it.
  struct Hash {
    std::uint64_t value = 14695981039346656037ull;
    void Add(std::uint64_t v) {
      for (int i = 0; i < 8; ++i, v >>= 8) {
        value = (value ^ (v & 0xFF)) * 1099511628211ull;
      }
    }
    void Add(const std::string& text) {
      for (const char c : text) {
        value = (value ^ static_cast<unsigned char>(c)) * 1099511628211ull;
      }
      Add(text.size());
    }
  };

  // Runs `action` once RmlUi has finished handling the current input, still inside the game's mouse handling, where
  // the game runs its own window clicks: game code that opens a modal box or starts a drag runs outside RmlUi.
  void Defer(std::function<void()> action);
  // Plugin.cpp's mouse hook, after the game's: runs the deferred actions.
  void RunDeferred();
  // Resolve on demand; markup reloads invalidate document pointers.
  Rml::ElementDocument* FindDocument(const char* key);
  // The game window replaced by the document under the pointer, if any: a game drag released there goes to it.
  UIWindow* DropTarget(int& x, int& y);

  // The tooltip next to the pointer (the "hover" document, class cui-hover): shown for the frames in which a window's
  // Update calls it, with a title (text) and a body (RML).
  void Hover(const std::string& title, const std::string& body);

  // An <img> source for a game resource name in the game's bytes (Render.cpp loads it).
  std::string ResourceSource(const std::string& name);

  // Items.cpp
  // Game text (client code page, ^RRGGBB colour codes) as RML: UTF-8, escaped, colours as spans.
  std::string RichText(const char* text);
  std::string TextColour(unsigned red, unsigned green, unsigned blue);
  void BindLinks(Rml::DataModelConstructor& model);
  // The icon of an item as an <img> source (the game's item bitmap).
  std::string ItemIcon(const ITEM_INFO& item);
  // The tooltip of an item: its full name (refine, cards) and its description.
  std::string ItemTitle(const ITEM_INFO& item);
  std::string ItemDescription(const ITEM_INFO& item);
  // What the game's inventory does on a double click: use, equip, or open the card composition list.
  void ActivateItem(const ITEM_INFO& item);
  // What the game's inventory does on a right click: its item description window.
  void DescribeItem(const ITEM_INFO& item);
  // The game's item drag (a left press on an item in its inventory or equipment window), for the shortcut bar and the
  // other windows to receive.
  void DragItem(int source, const ITEM_INFO& item, int slot);

  // Settings read in RoPlugin_Init.
  struct Settings {
    std::vector<std::string> windows;
    std::string theme = "Dark";
    float scale = 1.0f;
    float opacity = 0.92f;
  };
  extern Settings g_settings;

  // Engine.cpp: the GameControl panel's switches (Plugin.cpp), on the game's thread.
  // Off, every hook only calls the game's function: the game draws and drives its own windows. Switching off drops
  // what the documents were doing (press, drag, focus, hover, deferred actions) and hides them.
  bool Enabled();
  void SetEnabled(bool on);
  // g_settings' theme, scale or opacity changed: the documents and the labels over the world take it from the next
  // frames.
  void Restyle();
  struct Usage {
    bool started, failed;
    unsigned replaced, shown;  // documents, and those open now
  };
  Usage CurrentUsage();
  const char* WindowsJson();

  // Engine.cpp: called from the hooks (Plugin.cpp), on the game's thread.
  // True when `id` is replaced and its game window is to be hidden from the game's drawing and hit testing.
  bool Replaces(int id);
  // Visit each active replacement once; some IDs change with the selected game tab.
  void VisitReplacements(void* data, void (*visit)(void*, int));
  // After the game drew its windows: updates and draws the documents.
  void Frame();
  // The mouse as the game just read it (g_mouse); true when it is over (or dragging) a document: the game must not
  // see its buttons and wheel.
  bool Mouse();
  // A window message; true when a document took it (a text field has the focus).
  bool Key(unsigned message, std::uintptr_t wParam, std::intptr_t lParam);

  // Render.cpp
  class RenderInterface;
  Rml::RenderInterface* Renderer();
  // Starts a frame's geometry (the previous frame's vertices stay alive for a renderer still drawing them).
  void BeginRender();
  // The atlas the fonts draw from: (re)uploaded when its pixels changed. ARGB, straight alpha.
  Rml::TextureHandle CreateDynamicTexture(int width, int height);
  void UpdateDynamicTexture(Rml::TextureHandle texture, const std::uint32_t* pixels);

  // Fonts.cpp
  Rml::FontEngineInterface* Fonts();
  // Uploads the glyph atlas if glyphs were added since the last call.
  void FlushFonts();

  // Theme.cpp: the built-in style sheet for the theme and opacity in g_settings.
  std::string ThemeSheet();
  // The theme's colours as 0xRRGGBB (borders without their alpha), for drawing on game surfaces.
  struct ThemeColours { std::uint32_t panel, border, text, muted, accent, track; };
  ThemeColours CurrentColours();

  // Text: the game's code page (g_textCodePage) to UTF-8 and back.
  std::string ToUtf8(const char* text);
  std::string FromUtf8(const std::string& text);
  // 1234567 → "1,234,567".
  std::string Grouped(long long value);
}

#endif
