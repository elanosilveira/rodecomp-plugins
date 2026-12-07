// The minimap window repainted itself on every frame on a map with town buttons (the building icons on the minimap):
// CGameMode::DrawMiniMapMarker, for each town marker on each frame, sends the window UM_COMMAND
// ID_SHOW_MINIMAP_ZOOM_BUTTON or ID_HIDE_MINIMAP_ZOOM_BUTTON, and UIMinimapZoomWnd::SendMsg answers both by enabling
// or disabling the button (UIButton::Enable, which invalidates it), moving it, and invalidating the window. So the
// window, and every town button, was painted and its texture uploaded again each frame with nothing changed.
//
// UIMinimapZoomWnd::SendMsg is hooked: a show or hide that would leave the button exactly as it is (shown at that
// place already, or hidden already), or that names no button, is dropped. Anything else reaches the game's code,
// which invalidates as before; the window still repaints when the player's cell changes
// (CGameMode::DrawMiniMapMarker invalidates it itself then).
#include "RoPlugin.h"

#include "UI/Buttons/UIBitmapButton.h"
#include "UI/Navigation/UIMinimapZoomWnd.h"
#include "UI/Window/UIEnums.h"
#include "UI/Window/UIWindow.h"

#include <cstdint>

namespace {
  constexpr const char* kName = "FixMinimapWindowFps";

  int (UIMinimapZoomWnd::*g_sendMsg)(UIWindow*, int, std::intptr_t, std::intptr_t, std::intptr_t, std::intptr_t);

  struct MinimapHook : UIMinimapZoomWnd {
    int SendMsgDetour(UIWindow* sender, int message, std::intptr_t argument1, std::intptr_t argument2, std::intptr_t argument3,
                      std::intptr_t argument4) {
      if (message == UM_COMMAND && (argument1 == ID_SHOW_MINIMAP_ZOOM_BUTTON || argument1 == ID_HIDE_MINIMAP_ZOOM_BUTTON)) {
        const auto found = this->m_zoom.find(static_cast<int>(argument2));
        if (found == this->m_zoom.end()) {
          return 0;
        }
        // UIButton::Enable(value): m_disabled = value ^ 1, visible = value.
        const UIBitmapButton* button = found->second;
        const bool unchanged = argument1 == ID_SHOW_MINIMAP_ZOOM_BUTTON
                                 ? button->m_disabled == 0 && button->geometry.visible == 1 &&
                                     button->geometry.x == static_cast<int>(argument3) - this->geometry.x &&
                                     button->geometry.y == static_cast<int>(argument4) - this->geometry.y
                                 : button->m_disabled == 1 && button->geometry.visible == 0;
        if (unchanged) {
          return 0;
        }
      }
      return (this->*g_sendMsg)(sender, message, argument1, argument2, argument3, argument4);
    }
  };
}

RO_PLUGIN_EXPORT bool RoPlugin_Init(const RoHostApi* host) {
  return ro::HookVirtual<&UIMinimapZoomWnd::SendMsg>(host, &MinimapHook::SendMsgDetour, g_sendMsg, kName);
}
