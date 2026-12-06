// NPC dialog (WID_SAYDIALOGWND, g_windowMgr.sayDialogWnd) and choice menu (WID_CHOOSEWND, g_windowMgr.choose3Wnd)
// layout. Per setting:
// - CenterDialog: UISayDialogWnd::SendMsg(UM_SETSAYDIALOG) on the NPC dialog (ZC_SAY_DIALOG; the overlay dialog of
//   ZC_WAIT_DIALOG is another window and is left alone) moves it to ((viewport width - width) / 2,
//   (viewport height - height) / 2 - 40), clamped to y >= 0.
// - AttachMenu: the menu is put at (dialog x, dialog bottom + 4) after CGameMode::ReceiveWindow17Entries (ZC_MENU_LIST,
//   which (re)creates it) and after each NPC message. Dragging either window (UIFrameWnd::OnMouseMove while it has the
//   capture) moves the other to keep that offset. UIFrameWnd::Move is shared with UIChatRoomWnd::Move by /OPT:ICF and
//   cannot be hooked, so a move by other code (e.g. the saved placement on creation) is followed at the next message
//   or drag instead of at once.
// - ScrollWithMenu: UITagTextViewer::SendMsg ignores the scroll messages (wheel, page up/down) of the NPC dialog's text
//   while that dialog has no Next or Close button, i.e. while a choice menu is shown. The detour clears the parent's
//   window id for the call, so that WID_SAYDIALOGWND test is skipped, as WARP NpcDialogueScrolling's jnz -> jmp.
// - KeepPosition: the saved placement of the choice menu and the NPC dialog only counts when its size is exactly the
//   default (ChooseWndInfo::IsValid 280x120, SayDialogWndInfo::IsValid 280x180); a menu that grew with its options is
//   reset to its default position. The detours accept any saved size that is still on screen (WARP FixSelectMenuReset).
#include "RoPlugin.h"

#include "Client/Mode/CGameMode.h"
#include "Contents/UserData/NormalItemSlots.h"
#include "Render/Renderer.h"
#include "UI/Dialogs/UIChooseWnd.h"
#include "UI/Dialogs/UISayDialogWnd.h"
#include "UI/Text/UITagTextViewer.h"
#include "UI/Window/UIEnums.h"
#include "UI/Window/UIFrameWnd.h"
#include "UI/Window/UIWindowMgr.h"

#include <cstdint>

namespace {
  constexpr const char* kName = "NpcDialogLayout";
  constexpr int kMenuGap = 4;
  constexpr int kDialogLift = 40;

  bool g_center, g_attach;

  int (UITagTextViewer::*g_viewerSendMsg)(UIWindow*, int, std::intptr_t, std::intptr_t, std::intptr_t, std::intptr_t);
  int (ChooseWndInfo::*g_chooseIsValid)() const;
  int (SayDialogWndInfo::*g_sayIsValid)() const;

  // The original rule without the exact-size test: a positive size that fits the viewport at (x, y).
  bool OnScreen(const WindowPlacement& placement) {
    return placement.width > 0 && placement.height > 0 && placement.x >= 0 && placement.y >= 0 &&
           placement.x <= g_renderer->viewport.width - placement.width && placement.y <= g_renderer->viewport.height - placement.height;
  }

  struct ChooseInfoHook : ChooseWndInfo {
    int IsValidDetour() const { return OnScreen(*this) ? 1 : 0; }
  };

  struct SayInfoHook : SayDialogWndInfo {
    int IsValidDetour() const { return OnScreen(*this) ? 1 : 0; }
  };

  struct ViewerHook : UITagTextViewer {
    int SendMsgDetour(UIWindow* sender, int message, std::intptr_t a1, std::intptr_t a2, std::intptr_t a3, std::intptr_t a4) {
      const bool scroll = message == UM_SCROLLVERT || message == UM_SCROLLVERTPAGEUP || message == UM_SCROLLVERTPAGEDOWN;
      if (!scroll || !this->parent || this->parent->geometry.id != WID_SAYDIALOGWND) {
        return (this->*g_viewerSendMsg)(sender, message, a1, a2, a3, a4);
      }
      this->parent->geometry.id = 0;
      const int result = (this->*g_viewerSendMsg)(sender, message, a1, a2, a3, a4);
      this->parent->geometry.id = WID_SAYDIALOGWND;
      return result;
    }
  };

  int (UISayDialogWnd::*g_sayDialogSendMsg)(UIWindow*, int, std::intptr_t, std::intptr_t, std::intptr_t, std::intptr_t);
  void (CGameMode::*g_receiveMenu)(const unsigned char*);
  void (UIFrameWnd::*g_onMouseMove)(int, int);

  // Moves `window` to (x, y) unless it is already there (Move also re-snaps the window).
  void MoveTo(UIWindow* window, int x, int y) {
    if (window->geometry.x != x || window->geometry.y != y) {
      window->Move(x, y);
    }
  }

  void AttachMenuToDialog() {
    UIWindow* dialog = g_windowMgr.sayDialogWnd;
    UIWindow* menu = g_windowMgr.choose3Wnd;
    if (dialog && menu) {
      MoveTo(menu, dialog->geometry.x, dialog->geometry.y + dialog->geometry.height + kMenuGap);
    }
  }

  void AttachDialogToMenu() {
    UIWindow* dialog = g_windowMgr.sayDialogWnd;
    UIWindow* menu = g_windowMgr.choose3Wnd;
    if (dialog && menu) {
      MoveTo(dialog, menu->geometry.x, menu->geometry.y - dialog->geometry.height - kMenuGap);
    }
  }

  struct SayDialogHook : UISayDialogWnd {
    int SendMsgDetour(UIWindow* sender, int message, std::intptr_t a, std::intptr_t b, std::intptr_t c, std::intptr_t d) {
      const int result = (this->*g_sayDialogSendMsg)(sender, message, a, b, c, d);
      if (message == UM_SETSAYDIALOG && this == g_windowMgr.sayDialogWnd) {
        if (g_center && g_renderer && g_renderer->viewport.width > 0 && g_renderer->viewport.height > 0) {
          const int x = (g_renderer->viewport.width - this->geometry.width) / 2;
          const int y = (g_renderer->viewport.height - this->geometry.height) / 2 - kDialogLift;
          MoveTo(this, x, y < 0 ? 0 : y);
        }
        if (g_attach) {
          AttachMenuToDialog();
        }
      }
      return result;
    }
  };

  struct GameModeHook : CGameMode {
    void ReceiveMenuDetour(const unsigned char* packet) {
      (this->*g_receiveMenu)(packet);
      AttachMenuToDialog();
    }
  };

  struct FrameHook : UIFrameWnd {
    void OnMouseMoveDetour(int x, int y) {
      (this->*g_onMouseMove)(x, y);
      const UIFrameWnd* self = this;
      if (g_windowMgr.Capture() != self) {
        return;
      }
      if (self == g_windowMgr.sayDialogWnd) {
        AttachMenuToDialog();
      } else if (self == g_windowMgr.choose3Wnd) {
        AttachDialogToMenu();
      }
    }
  };
}

RO_PLUGIN_EXPORT bool RoPlugin_Init(const RoHostApi* host) {
  if (host->version < 6) {
    host->Log("%s: needs RoPluginHost API 6 for settings, found %u", kName, host->version);
    return false;
  }
  g_center = host->SettingBool(kName, "CenterDialog");
  g_attach = host->SettingBool(kName, "AttachMenu");
  const bool scroll = host->SettingBool(kName, "ScrollWithMenu");
  const bool keep = host->SettingBool(kName, "KeepPosition");
  return ((!g_center && !g_attach) ||
          ro::HookVirtual<&UISayDialogWnd::SendMsg>(host, &SayDialogHook::SendMsgDetour, g_sayDialogSendMsg, kName)) &&
         (!g_attach || (ro::Hook(host, &CGameMode::ReceiveWindow17Entries, &GameModeHook::ReceiveMenuDetour, g_receiveMenu, kName) &&
                        ro::HookVirtual<&UIFrameWnd::OnMouseMove>(host, &FrameHook::OnMouseMoveDetour, g_onMouseMove, kName))) &&
         (!scroll ||
          ro::HookVirtual<&UITagTextViewer::SendMsg>(host, &ViewerHook::SendMsgDetour, g_viewerSendMsg, kName)) &&
         (!keep || (ro::Hook(host, &ChooseWndInfo::IsValid, &ChooseInfoHook::IsValidDetour, g_chooseIsValid, kName) &&
                    ro::Hook(host, &SayDialogWndInfo::IsValid, &SayInfoHook::IsValidDetour, g_sayIsValid, kName)));
}
