// - MissingLauncherMessage: WinMain shows ShowErrorDialog(g_runPatcherMessage, 0) when no launcher argument is given,
//   before InitializeServiceStrings has set g_runPatcherMessage (so the game's own text is still ""). g_runPatcherMessage
//   has no other reader, so the ShowErrorDialog detour swaps the text when it is that pointer.
// - OpeningToServiceSelect: UILoginWnd::SendMsg handles the Opening button (id 285) like the login window's Cancel,
//   which sends LMM_GOTOSELECTACCOUNT (the ClientInfo plugin turns that into its server list).
// - AutoSelectSingleServer: after CLoginMode::OnChangeState(6) (the server selection state, which loads the list
//   and opens WID_SELECTSERVERWND), a list of exactly one server selects server 0, closes the window and sends
//   LMM_SELECTSVR, as if the player had picked it.
// - StartScreen: WinMain sets g_loginStartMode to LOGIN_STATE_WARNING (Korea and most others: the warning screen),
//   LOGIN_STATE_LICENSE (Taiwan, Malaysia, Singapore, Indonesia, Brazil: the licence agreement) or
//   LOGIN_STATE_SELECT_ACCOUNT, and CLoginMode::Initialize starts in that state. Before Initialize, Skip turns the
//   warning or licence into LOGIN_STATE_SELECT_ACCOUNT (both screens lead there; WARP HideLicense) and License turns
//   them into LOGIN_STATE_LICENSE (WARP ShowLicense). Other start states (back from a map, replays) are left alone.
#include "RoPlugin.h"

#include "Client/Application/ErrorDialog.h"
#include "Client/Mode/CLoginMode.h"
#include "Client/Mode/ModeMessage.h"
#include "Client/Mode/ModeMgr.h"
#include "Client/Mode/CMode.h"
#include "Contents/Configuration/ServiceConfiguration.h"
#include "UI/Login/UILoginWnd.h"
#include "UI/Window/UIEnums.h"
#include "UI/Window/UIWindowMgr.h"
#include "UI/Window/WindowId.h"

#include <cstdint>
#include <cstring>

namespace {
  constexpr const char* kName = "LoginFlow";
  constexpr std::intptr_t kOpeningButton = 285;
  constexpr int kSelectServerState = 6;

  int g_startScreen;  // -1 game's, else the state to start in instead of the warning or licence screen
  const char* g_message;

  int (*g_showErrorDialog)(const char*, UINT);
  int (UILoginWnd::*g_sendMsg)(UIWindow*, int, std::intptr_t, std::intptr_t, std::intptr_t, std::intptr_t);
  void (CLoginMode::*g_onChangeState)(int);
  void (CLoginMode::*g_initialize)(const char*);

  int ShowErrorDialogDetour(const char* text, UINT type) {
    return g_showErrorDialog(text == g_runPatcherMessage ? g_message : text, type);
  }

  struct LoginWndHook : UILoginWnd {
    int SendMsgDetour(UIWindow* sender, int message, std::intptr_t a, std::intptr_t b, std::intptr_t c, std::intptr_t d) {
      if (message == UM_COMMAND && a == kOpeningButton) {
        // UILoginWnd's own Cancel does exactly this.
        g_modeMgr.currentMode->SendMsg(LMM_GOTOSELECTACCOUNT, 0, 0, 0, 0);
        return 0;
      }
      return (this->*g_sendMsg)(sender, message, a, b, c, d);
    }
  };

  struct LoginModeHook : CLoginMode {
    void InitializeDetour(const char* name) {
      if (g_loginStartMode == LOGIN_STATE_WARNING || g_loginStartMode == LOGIN_STATE_LICENSE) {
        g_loginStartMode = g_startScreen;
      }
      (this->*g_initialize)(name);
    }

    void OnChangeStateDetour(int value) {
      (this->*g_onChangeState)(value);
      if (value == kSelectServerState && this->serverCount == 1) {
        this->selectedServer = 0;
        g_windowMgr.CloseWindow(WID_SELECTSERVERWND);
        this->SendMsg(LMM_SELECTSVR, 0, 0, 0, 0);
      }
    }
  };
}

RO_PLUGIN_EXPORT bool RoPlugin_Init(const RoHostApi* host) {
  if (host->version < 6) {
    host->Log("%s: needs RoPluginHost API 6 for settings, found %u", kName, host->version);
    return false;
  }
  const char* message = host->SettingString(kName, "MissingLauncherMessage");
  g_message = message[0] != '\0' ? message : nullptr;
  const bool opening = host->SettingBool(kName, "OpeningToServiceSelect");
  const bool autoSelect = host->SettingBool(kName, "AutoSelectSingleServer");
  const char* start = host->SettingString(kName, "StartScreen");
  g_startScreen = std::strcmp(start, "Skip") == 0 ? LOGIN_STATE_SELECT_ACCOUNT : std::strcmp(start, "License") == 0 ? LOGIN_STATE_LICENSE : -1;
  return (g_message == nullptr ||
          ro::Hook(host, static_cast<int (*)(const char*, UINT)>(&ShowErrorDialog), &ShowErrorDialogDetour, g_showErrorDialog, kName)) &&
         (!opening || ro::HookVirtual<&UILoginWnd::SendMsg>(host, &LoginWndHook::SendMsgDetour, g_sendMsg, kName)) &&
         (!autoSelect || ro::HookVirtual<&CLoginMode::OnChangeState>(host, &LoginModeHook::OnChangeStateDetour, g_onChangeState, kName)) &&
         (g_startScreen < 0 || ro::HookVirtual<&CLoginMode::Initialize>(host, &LoginModeHook::InitializeDetour, g_initialize, kName));
}
