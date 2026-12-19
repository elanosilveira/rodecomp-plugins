// CustomUI: the game's windows replaced by documents of an HTML/CSS engine (RmlUi, ThirdParty/rmlui), drawn into the
// game's own render queue. docs/custom-ui.md has the design and the list of windows.
// Hooks (all chained, the original always runs):
// - CGameMode::DrawMiniMap (minimapzoom only) draws separately from the other windows.
// - UIWindowMgr::DrawWindows, which draws the game's windows each frame (login, loading and game modes): the replaced
//   windows' geometry.visible is cleared around the original so the game does not draw them, then the documents are
//   updated and submitted after the game's windows (cui::Frame).
// - UIWindowMgr::ProcessMouse, the game's per-frame mouse handling of its windows: the replaced windows are hidden
//   from its hit test the same way; when the pointer is over a document (or a press started on one) the original sees
//   the pointer off screen and no button or wheel, and the mouse is reported handled, so neither a game window nor
//   the world takes the click. The buttons and wheel stay cleared for the rest of the frame (CGameMode::ProcessInput
//   reads g_mouse after it).
//   A game drag (an item or skill picked up in one of our documents or a game window) released over a document goes
//   to the replaced game window's own DragAndDrop, as UIWindowMgr::DropAt does for a game window under the pointer.
//   Actions of our documents that run game code (use, equip, drag) are deferred to after the original, where the
//   game runs its own windows' clicks.
// - WindowProc: keys and characters go to a document's text field while it has the focus, else to the game as
//   before (hotkeys keep opening windows, which then show as their replacement).
// The game windows themselves keep existing and running: their logic, their SendMsg and every plugin or tool driving
// them work as without CustomUI.
// GameControl panel "Custom interface": a switch (cui::SetEnabled) under which every detour above, the minimap's and
// the world labels' only call the original, so the game draws and drives its own windows again; and the theme, size
// and opacity, applied in game (cui::Restyle) and saved with the panel's Save.
#include "RoPlugin.h"

#include "CustomUI.h"
#include "../../System/GameControl/ExtensionApi.h"
#include <jsoncons/json.hpp>

#include "Client/Application/ApplicationWindow.h"
#include "Client/Input/Mouse.h"
#include "Client/Mode/CGameMode.h"
#include "Client/Mode/ModeDragState.h"
#include "Client/Mode/ModeMessage.h"
#include "Client/Mode/ModeMgr.h"
#include "UI/Dialogs/UIRPImageWnd.h"
#include "UI/Window/WindowId.h"
#include "UI/Window/UIWindow.h"
#include "UI/Window/UIWindowMgr.h"

#include <windows.h>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <iterator>
#include <typeinfo>
#include <vector>

namespace cui {
  const RoHostApi* g_host;
  Settings g_settings;
}

namespace {
  using cui::kName;

  void (UIWindowMgr::*g_drawWindows)();
  int (UIWindowMgr::*g_processMouse)();
  decltype(&WindowProc) g_windowProc;
  bool g_installed;

  // The replaced windows hidden for the duration of one original call.
  class Hidden {
  public:
    Hidden() {
      cui::VisitReplacements(this, [](void* data, int id) {
        auto& hidden = *static_cast<Hidden*>(data);
        UIWindow* window = cui::Lookup(id);
        if (window && window->geometry.visible && hidden.m_count < kMax) {
          hidden.m_entries[hidden.m_count++] = {id, window};
          window->geometry.visible = 0;
          // The creator adds a separate, unregistered bitmap of an empty native roster.
          if (id == WID_NEWMAKECHARWND) {
            for (auto* layer : g_windowMgr.rendered) {
              auto* image = dynamic_cast<UIRPImageWnd*>(layer);
              if (image && image->geometry.visible && image->m_imageName.find("\\make_character_ver2\\bg_back2.tga") != std::string::npos) {
                hidden.m_backdrop = image;
                image->geometry.visible = 0;
                break;
              }
            }
          }
        }
      });
    }
    ~Hidden() {
      const auto& layers = g_windowMgr.rendered;
      if (m_backdrop && std::find(layers.begin(), layers.end(), m_backdrop) != layers.end()) m_backdrop->geometry.visible = 1;
      // A window the original destroyed is no longer in the map: only those still there are shown again.
      for (int i = 0; i < m_count; ++i) {
        if (cui::Lookup(m_entries[i].id) == m_entries[i].window) {
          m_entries[i].window->geometry.visible = 1;
        }
      }
    }

  private:
    static constexpr int kMax = 320;
    struct Entry {
      int id;
      UIWindow* window;
    };

    UIWindow* m_backdrop = nullptr;
    Entry m_entries[kMax];
    int m_count = 0;
  };

  // Each kind of game window the game still draws itself (not replaced), once, so missing replacements show in the log.
  void ReportNative() {
    static std::vector<const std::type_info*> reported;
    for (UIWindow* window : g_windowMgr.rendered) {
      if (!window->geometry.visible) continue;
      const std::type_info& type = typeid(*window);
      if (std::find(reported.begin(), reported.end(), &type) != reported.end()) continue;
      reported.push_back(&type);
      cui::g_host->Log("%s: native window drawn: id %d, %s, %dx%d", kName, window->geometry.id, type.name(),
                       window->geometry.width, window->geometry.height);
    }
  }

  struct WindowMgrHook : UIWindowMgr {
    void DrawWindowsDetour() {
      if (!cui::Enabled()) {
        (this->*g_drawWindows)();
        return;
      }
      {
        Hidden hidden;
        ReportNative();
        (this->*g_drawWindows)();
      }
      cui::Frame();
    }

    int ProcessMouseDetour() {
      if (!cui::Enabled()) {
        return (this->*g_processMouse)();
      }
      if (!cui::Mouse()) {
        int result;
        {
          Hidden hidden;
          result = (this->*g_processMouse)();
        }
        cui::RunDeferred();
        return result;
      }
      const int x = g_mouse.x, y = g_mouse.y;
      const bool released = g_mouse.buttons[0] == MOUSE_BUTTON_RELEASED;
      g_mouse.x = g_mouse.y = -10000;
      g_mouse.buttons[0] = g_mouse.buttons[1] = MOUSE_BUTTON_IDLE;
      g_mouse.wheel = 0;
      {
        Hidden hidden;
        (this->*g_processMouse)();
      }
      g_mouse.x = x, g_mouse.y = y;
      if (CGameMode* game = g_modeMgr.GetGameMode(); game && released && game->drag.source != DRAG_NONE) {
        int localX, localY;
        if (UIWindow* target = cui::DropTarget(localX, localY)) {
          target->RecordDrop(localX, localY, game->drag, -1);
          game->drag.sourceWindow = target;
          target->DragAndDrop(localX, localY, reinterpret_cast<std::intptr_t>(&game->drag));
        }
        cui::FinishDrop();
      }
      cui::RunDeferred();
      return MOUSE_INPUT_HANDLED;
    }
  };

  LRESULT CALLBACK WindowProcDetour(HWND window, UINT message, WPARAM wParam, LPARAM lParam) {
    if (cui::Enabled() && cui::Key(message, wParam, lParam)) {
      return 0;
    }
    return g_windowProc(window, message, wParam, lParam);
  }

  // The panel: plugin.toml's Theme values in order, Scale and Opacity in percent (their min and max).
  constexpr const char* kThemes[] = {"Dark", "Light", "Classic"};
  constexpr const wchar_t* kThemeLabels[] = {L"Dark", L"Light", L"Classic"};
  struct Look {
    std::string theme;
    float scale, opacity;
  };
  Look g_saved;  // plugin.toml's values, then the last saved ones: Restore goes back to them

  int ThemeIndex() {
    const auto found = std::find(std::begin(kThemes), std::end(kThemes), cui::g_settings.theme);
    return found == std::end(kThemes) ? 0 : static_cast<int>(found - std::begin(kThemes));
  }

  const char* InterfaceStatus(CGameMode&) {
    static std::string reply;
    const auto usage = cui::CurrentUsage();
    const auto& settings = cui::g_settings;
    reply.clear();
    jsoncons::ojson(jsoncons::json_object_arg, {{"enabled", cui::Enabled()}, {"started", usage.started},
      {"failed", usage.failed}, {"replaced", usage.replaced}, {"shown", usage.shown},
      {"theme", settings.theme}, {"scale", settings.scale}, {"opacity", settings.opacity}}).dump(reply);
    return reply.c_str();
  }

  const gamecontrol::Operation kDatasets[] = {
    {"windows", "CustomUI windows with current game IDs, visibility, shown bounds in pixels and saved or dragged positions.",
     {}, [](CGameMode&, const char*, const char*, bool* success) {
       *success = true;
       return cui::WindowsJson();
     }, "key,id,replaced,shown,placed,follows_game,x,y,width,height"},
  };
  const gamecontrol::ExtensionV2 kExtension = {nullptr, 0, kDatasets, unsigned(std::size(kDatasets)), InterfaceStatus};

  using gamecontrol::ControlKind;
  const gamecontrol::PanelControl kControls[] = {
    {L"Custom interface", ControlKind::Toggle, nullptr, 0, 1, [](CGameMode&) { return int(cui::Enabled()); },
     [](CGameMode&, int v) { cui::SetEnabled(v != 0); }},
    {L"Theme", ControlKind::Choice, kThemeLabels, 0, int(std::size(kThemes)) - 1, [](CGameMode&) { return ThemeIndex(); },
     [](CGameMode&, int v) {
       cui::g_settings.theme = kThemes[v];
       cui::Restyle();
     }},
    {L"Size (%)", ControlKind::Range, nullptr, 50, 200,
     [](CGameMode&) { return int(std::lround(cui::g_settings.scale * 100)); },
     [](CGameMode&, int v) {
       cui::g_settings.scale = v / 100.0f;
       cui::Restyle();
     }},
    {L"Opacity (%)", ControlKind::Range, nullptr, 30, 100,
     [](CGameMode&) { return int(std::lround(cui::g_settings.opacity * 100)); },
     [](CGameMode&, int v) {
       cui::g_settings.opacity = v / 100.0f;
       cui::Restyle();
     }},
    {L"Restore saved look", ControlKind::Action, nullptr, 0, 0, nullptr,
     [](CGameMode&, int) {
       cui::g_settings.theme = g_saved.theme;
       cui::g_settings.scale = g_saved.scale;
       cui::g_settings.opacity = g_saved.opacity;
       cui::Restyle();
     }},
  };
  const gamecontrol::ExtensionPanel kPanel = {
    L"Custom interface", L"Off shows the game's own windows. Look changes apply at once; Save keeps them.", kControls,
    unsigned(std::size(kControls)), [](CGameMode&, wchar_t* text, unsigned size) {
      const cui::Usage usage = cui::CurrentUsage();
      if (usage.failed) {
        swprintf_s(text, size, L"The interface engine failed to start; see RoPluginHost.log");
      } else if (!cui::Enabled()) {
        swprintf_s(text, size, L"Off: the game draws its own windows");
      } else if (!usage.started) {
        swprintf_s(text, size, L"Starting");
      } else {
        swprintf_s(text, size, L"%u windows replaced, %u open", usage.replaced, usage.shown);
      }
    }};
}

RO_PLUGIN_EXPORT const gamecontrol::ExtensionPanel* GameControl_GetPanelV1() { return g_installed ? &kPanel : nullptr; }
RO_PLUGIN_EXPORT const gamecontrol::ExtensionV2* GameControl_GetExtensionV2() { return g_installed ? &kExtension : nullptr; }

// The switch is for this session only: whether CustomUI runs is the plugin's own enabled state.
RO_PLUGIN_EXPORT const char* GameControl_PanelSettingsV1(bool written) {
  static char text[96];
  const cui::Settings& s = cui::g_settings;
  if (written) {
    g_saved = {s.theme, s.scale, s.opacity};
    return text;
  }
  std::snprintf(text, sizeof(text), "{\"Theme\":\"%s\",\"Scale\":%.2f,\"Opacity\":%.2f}", kThemes[ThemeIndex()], s.scale,
                s.opacity);
  return text;
}

RO_PLUGIN_EXPORT bool RoPlugin_Init(const RoHostApi* host) {
  cui::g_host = host;
  if (host->version < 6) {
    host->Log("%s: needs RoPluginHost API 6 for settings, found %u", kName, host->version);
    return false;
  }
  for (int i = 0, count = host->SettingCount(kName, "Windows"); i < count; ++i) {
    const char* key = host->SettingItem(kName, "Windows", i);
    if (std::strcmp(key, "additional") == 0) {
#define CUI_WINDOW_SHARED(Name, Key) cui::g_settings.windows.emplace_back(Key);
#define CUI_WINDOW(Name, Key) CUI_WINDOW_SHARED(Name, Key)
#include "AdditionalWindows.inc"
#undef CUI_WINDOW
#undef CUI_WINDOW_SHARED
    } else {
      cui::g_settings.windows.emplace_back(key);
    }
  }
  cui::g_settings.theme = host->SettingString(kName, "Theme");
  cui::g_settings.scale = static_cast<float>(host->SettingFloat(kName, "Scale"));
  cui::g_settings.opacity = static_cast<float>(host->SettingFloat(kName, "Opacity"));
  g_saved = {cui::g_settings.theme, cui::g_settings.scale, cui::g_settings.opacity};
  if (cui::g_settings.windows.empty()) {
    host->Log("%s: Windows is empty, nothing to do", kName);
    return true;
  }
  g_installed = cui::InstallMinimap(host) && cui::InstallWorldLabels(host) &&
                ro::Hook(host, &UIWindowMgr::DrawWindows, &WindowMgrHook::DrawWindowsDetour, g_drawWindows, kName) &&
                ro::Hook(host, &UIWindowMgr::ProcessMouse, &WindowMgrHook::ProcessMouseDetour, g_processMouse, kName) &&
                ro::Hook(host, &WindowProc, &WindowProcDetour, g_windowProc, kName);
  return g_installed;
}
