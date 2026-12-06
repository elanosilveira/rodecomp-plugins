// Per setting:
// - FixedHeight: UIChoose3Wnd::SendMsg(UM_SETCHOOSE) grows the menu by one line per option between m_minimumLines and
//   m_maximumLines. Setting m_maximumLines to m_minimumLines before each add disables that growth, so the list box
//   scrolls like old clients (WARP turns the growth test always false).
// - IgnoreColorCodes: the same message adds the option with UIListBox::AddLine, which measures the raw text, so the
//   seven characters of each ^RRGGBB colour code count towards the width the menu then grows to. While UM_SETCHOOSE
//   runs, the AddLine detour measures the line with the codes removed instead (WARP FixSelectMenuWidthExpansion,
//   which strips them before the measuring call).
#include "RoPlugin.h"

#include "UI/Dialogs/UIChooseWnd.h"
#include "UI/Lists/UIListBox.h"
#include "UI/Window/UIEnums.h"

#include <algorithm>
#include <cstdint>
#include <string>

namespace {
  constexpr const char* kName = "NpcSelectMenu";

  bool g_fixedHeight;
  bool g_ignoreColors;
  bool g_inSetChoose;

  int (UIChoose3Wnd::*g_sendMsg)(UIWindow*, int, std::intptr_t, std::intptr_t, std::intptr_t, std::intptr_t);
  void (UIListBox::*g_addLine)(const char*);

  bool IsHex(char c) {
    return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F');
  }

  // Whether `p` starts a ^RRGGBB code; stops at the terminator, so it never reads past a short string.
  bool IsColorCode(const char* p) {
    if (p[0] != '^') {
      return false;
    }
    for (int i = 1; i <= 6; ++i) {
      if (!IsHex(p[i])) {
        return false;
      }
    }
    return true;
  }

  // `text` without its ^RRGGBB colour codes.
  std::string WithoutColorCodes(const char* text) {
    std::string plain;
    for (const char* p = text; *p != '\0';) {
      if (IsColorCode(p)) {
        p += 7;
        continue;
      }
      plain += *p++;
    }
    return plain;
  }

  struct ListHook : UIListBox {
    void AddLineDetour(const char* text) {
      const int before = this->contentWidth;
      (this->*g_addLine)(text);
      if (g_inSetChoose && text != nullptr) {
        const std::string plain = WithoutColorCodes(text);
        this->contentWidth = std::max(before, this->TextWidth(plain.c_str(), 0, 0, 12, 0, 0));
      }
    }
  };

  struct ChooseHook : UIChoose3Wnd {
    int SendMsgDetour(UIWindow* sender, int message, std::intptr_t a, std::intptr_t b, std::intptr_t c, std::intptr_t d) {
      if (message != UM_SETCHOOSE) {
        return (this->*g_sendMsg)(sender, message, a, b, c, d);
      }
      if (g_fixedHeight) {
        this->m_maximumLines = this->m_minimumLines;
      }
      g_inSetChoose = g_ignoreColors;
      const int result = (this->*g_sendMsg)(sender, message, a, b, c, d);
      g_inSetChoose = false;
      return result;
    }
  };
}

RO_PLUGIN_EXPORT bool RoPlugin_Init(const RoHostApi* host) {
  if (host->version < 6) {
    host->Log("%s: needs RoPluginHost API 6 for settings, found %u", kName, host->version);
    return false;
  }
  g_fixedHeight = host->SettingBool(kName, "FixedHeight");
  g_ignoreColors = host->SettingBool(kName, "IgnoreColorCodes");
  if (!g_fixedHeight && !g_ignoreColors) {
    host->Log("%s: FixedHeight and IgnoreColorCodes are off, nothing to do", kName);
    return true;
  }
  return ro::HookVirtual<&UIChoose3Wnd::SendMsg>(host, &ChooseHook::SendMsgDetour, g_sendMsg, kName) &&
         (!g_ignoreColors || ro::HookVirtual<&UIListBox::AddLine>(host, &ListHook::AddLineDetour, g_addLine, kName));
}
