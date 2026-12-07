// - RestoreAfterLoad: the game keeps the shortcut bar's layout (geometry, shown, ItemSlotActive) in
//   g_windowMgr.m_normalItemSlotWindow and saves it only to the server's web service (charconfig), so without one it
//   resets on every restart. The plugin keeps it per character in plugins\ShortcutWindow.ini, section
//   "<server name> - <character id>": CCharacterLinkedUserDataMgr::Load (entering a character, before the game UI)
//   loads it into m_normalItemSlotWindow; UIShortCutWnd::StoreInfo (bar moved or resized) and
//   UIWindowMgr::ShowWindowById(WID_SHORTCUTWND) write it when it changed. UIShortCutWnd::RestoreLayout checks it with
//   NormalItemSlotWindow::IsValid as for the server's copy. When the web service answers,
//   CCharacterLinkedUserDataMgr::LoadNormalItemSlots reads the server's copy but does not apply it to an open shortcut
//   window; when the save has a NormalItemSlot list (the original returns early otherwise), the detour does what WARP
//   FixSkillbarReset does: moves and resizes WID_SHORTCUTWND to the saved geometry, shows or hides it, sends it
//   UM_SETINFO with the saved window and UM_COMMAND 588/589 (item slots on/off).
// - AllItems: inside UIShortCutWnd::DragAndDrop, CSession::LookupClientItemByIdentity reports a non-wearable item
//   (identity[2] == 0) of an unlisted type as TYPE_SPECIAL, the case the drop switch accepts, as WARP sends every type
//   to the same case. Using it later goes through MM_USEITEM. UIQuickSlotWnd::DragAndDrop (the second shortcut bar)
//   has the same type switch and is scoped the same way (WARP ShortcutForAll patches both).
// - HideItemBar: after UIShortCutWnd::OnCreate and SendMsg the private m_showItems/m_hideItems (0x184/0x188, the last
//   two fields; sizeof is pinned to 0x18C) are made invisible.
// - HighlightColor: UIShortCutWnd::Paint and UIQuickSlotWnd::Paint fill the hovered slot with the skin palette colour of
//   cell (2, 2) (CSkinMgr::PaletteColor; 0xB4FFB4 in the default skin). While either Paint runs, the PaletteColor
//   detour answers that cell with the setting (NEMO HighlightSkillSlotColor, whose fixed colour this client no longer has).
// - RepeatHeldKeys: WndProc passes ProcessKeyDown pressed = !(lParam bit 30), so a held key's auto-repeat skips
//   ProcessShortcutKey and only reaches ProcessHotkeyAction. For a repeat (pressed 0) that ProcessShortcutKey takes, the
//   detour runs it too (NEMO AllowRepeateKeys); a key that is not a shortcut goes on to the original unchanged. Every
//   hotkey ProcessShortcutKey handles repeats, window toggles (Alt+E...) included, as with NEMO's patch.
#include "RoPlugin.h"
#include "Contents/Skin/SkinMgr.h"
#include "Resource/Bitmap/SkinPalette.h"
#include "Client/Mode/ModeMgr.h"

#include "Client/Session/Session.h"
#include "Contents/Items/ItemType.h"
#include "Contents/UserData/CharacterLinkedUserDataMgr.h"
#include "UI/Buttons/UIBitmapButton.h"
#include "UI/Shortcuts/UIShortCutWnd.h"
#include "UI/Shortcuts/UIQuickSlotWnd.h"
#include "UI/Window/UIEnums.h"
#include "UI/Window/UIWindowMgr.h"
#include "UI/Window/WindowId.h"

#include <cstdint>
#include <climits>
#include <string>
#include <windows.h>

// Plugins get /I rodecomp/Source only; jsoncpp's headers include each other by relative path.
#include "../ThirdParty/jsoncpp/include/json/value.h"

namespace {
  constexpr const char* kName = "ShortcutWindow";

  bool g_inDrop;

  void (UIShortCutWnd::*g_dragAndDrop)(int, int, std::intptr_t);
  void (UIQuickSlotWnd::*g_quickDragAndDrop)(int, int, std::intptr_t);
  void (UIShortCutWnd::*g_onCreate)(int, int);
  int (UIShortCutWnd::*g_sendMsg)(UIWindow*, int, std::intptr_t, std::intptr_t, std::intptr_t, std::intptr_t);
  ITEM_INFO (CSession::*g_lookup)(std::uint32_t) const;
  void (CCharacterLinkedUserDataMgr::*g_loadNormalItemSlots)(Json::Value&);
  void (CCharacterLinkedUserDataMgr::*g_load)(std::uint32_t, std::uint32_t, std::string);
  void (UIShortCutWnd::*g_storeInfo)();
  bool (UIWindowMgr::*g_showWindowById)(int, int);

  // Moves an open shortcut window to g_windowMgr.m_normalItemSlotWindow and ItemSlotActive.
  void ApplyToOpenWindow() {
    UIWindow* window = g_windowMgr.LookupWindow(WID_SHORTCUTWND);
    if (!window) {
      return;
    }
    NormalItemSlotWindow& saved = g_windowMgr.m_normalItemSlotWindow;
    window->geometry.x = saved.x;
    window->geometry.y = saved.y;
    window->geometry.width = saved.width;
    window->geometry.height = saved.height;
    g_windowMgr.ShowWindowById(WID_SHORTCUTWND, saved.show);
    window->SendMsg(nullptr, UM_SETINFO, reinterpret_cast<std::intptr_t>(&saved), 0, 0, 0);
    window->SendMsg(nullptr, UM_COMMAND, g_session.ItemSlotActive() ? 588 : 589, 0, 0, 0);
  }

  // plugins\ShortcutWindow.ini: one section per character, "<server name> - <character id>".
  struct Layout {
    int x, y, height, show, itemSlots;
    bool operator==(const Layout& other) const {
      return x == other.x && y == other.y && height == other.height && show == other.show && itemSlots == other.itemSlots;
    }
  };
  std::wstring g_file;
  std::wstring g_section;  // empty until a character is entered
  Layout g_written;
  bool g_hasWritten;

  Layout Current() {
    const NormalItemSlotWindow& saved = g_windowMgr.m_normalItemSlotWindow;
    return {saved.x, saved.y, saved.height, saved.show != 0, g_session.ItemSlotActive() ? 1 : 0};
  }

  void LoadLayout(std::uint32_t characterId) {
    // The server name comes from the server list in the game's code page; ']' would end the section name.
    const std::string& server = g_session.m_serverName;
    std::wstring section(server.size(), L'\0');
    section.resize(MultiByteToWideChar(CP_ACP, 0, server.data(), static_cast<int>(server.size()), section.data(),
                                       static_cast<int>(section.size())));
    for (wchar_t& c : section) {
      if (c == L']') {
        c = L'_';
      }
    }
    g_section = section + L" - " + std::to_wstring(characterId);
    g_hasWritten = false;

    const wchar_t* name = g_section.c_str();
    const wchar_t* file = g_file.c_str();
    const int x = static_cast<int>(GetPrivateProfileIntW(name, L"X", INT_MIN, file));
    if (x == INT_MIN) {
      return;  // nothing saved for this character yet: the game's (or the server's) layout stays
    }
    NormalItemSlotWindow& saved = g_windowMgr.m_normalItemSlotWindow;
    saved.x = x;
    saved.y = static_cast<int>(GetPrivateProfileIntW(name, L"Y", 0, file));
    saved.width = 290;
    saved.height = static_cast<int>(GetPrivateProfileIntW(name, L"Height", 76, file));
    saved.show = GetPrivateProfileIntW(name, L"Show", 1, file) != 0;
    g_session.ItemSlotActive() = GetPrivateProfileIntW(name, L"ItemSlots", 1, file) != 0;
    g_written = Current();
    g_hasWritten = true;
    ApplyToOpenWindow();
  }

  void SaveLayout() {
    if (g_section.empty()) {
      return;
    }
    const Layout layout = Current();
    if (g_hasWritten && layout == g_written) {
      return;
    }
    const wchar_t* name = g_section.c_str();
    const wchar_t* file = g_file.c_str();
    WritePrivateProfileStringW(name, L"X", std::to_wstring(layout.x).c_str(), file);
    WritePrivateProfileStringW(name, L"Y", std::to_wstring(layout.y).c_str(), file);
    WritePrivateProfileStringW(name, L"Height", std::to_wstring(layout.height).c_str(), file);
    WritePrivateProfileStringW(name, L"Show", std::to_wstring(layout.show).c_str(), file);
    WritePrivateProfileStringW(name, L"ItemSlots", std::to_wstring(layout.itemSlots).c_str(), file);
    g_written = layout;
    g_hasWritten = true;
  }

  struct UserDataHook : CCharacterLinkedUserDataMgr {
    void LoadNormalItemSlotsDetour(Json::Value& data) {
      (this->*g_loadNormalItemSlots)(data);
      const Json::Value& root = data;
      if (root["NormalItemSlot"].isNull()) {
        return;
      }
      ApplyToOpenWindow();
    }
    void LoadDetour(std::uint32_t accountId, std::uint32_t characterId, std::string accountName) {
      LoadLayout(characterId);
      (this->*g_load)(accountId, characterId, accountName);
    }
  };

  struct LayoutWindowMgrHook : UIWindowMgr {
    bool ShowWindowByIdDetour(int id, int visible) {
      const bool result = (this->*g_showWindowById)(id, visible);
      if (id == WID_SHORTCUTWND) {
        SaveLayout();
      }
      return result;
    }
  };

  struct LayoutShortcutHook : UIShortCutWnd {
    void StoreInfoDetour() {
      (this->*g_storeInfo)();
      SaveLayout();
    }
  };

  bool Accepted(std::uint32_t type) {
    switch (type) {
    case TYPE_HEAL: case TYPE_SCHANGE: case TYPE_SPECIAL: case TYPE_ARROW: case TYPE_AMMO: case TYPE_THROWWEAPON:
    case TYPE_CANNONBALL: case TYPE_EVENT:
      return true;
    default:
      return false;
    }
  }

  struct SessionHook : CSession {
    ITEM_INFO LookupDetour(std::uint32_t id) const {
      ITEM_INFO item = (this->*g_lookup)(id);
      if (g_inDrop && item.identity[2] == 0 && !Accepted(item.identity[0])) {
        item.identity[0] = TYPE_SPECIAL;
      }
      return item;
    }
  };

  struct ShortcutHook : UIShortCutWnd {
    void HideButtons() {
      for (UIBitmapButton* button : {this->m_showItems, this->m_hideItems}) {
        if (button != nullptr) {
          button->geometry.visible = 0;
        }
      }
    }
    void DragAndDropDetour(int x, int y, std::intptr_t value) {
      g_inDrop = true;
      (this->*g_dragAndDrop)(x, y, value);
      g_inDrop = false;
    }
    void OnCreateDetour(int width, int height) {
      (this->*g_onCreate)(width, height);
      this->HideButtons();
    }
    int SendMsgDetour(UIWindow* sender, int message, std::intptr_t a, std::intptr_t b, std::intptr_t c, std::intptr_t d) {
      const int result = (this->*g_sendMsg)(sender, message, a, b, c, d);
      this->HideButtons();
      return result;
    }
  };

  struct QuickSlotHook : UIQuickSlotWnd {
    void DragAndDropDetour(int x, int y, std::intptr_t value) {
      g_inDrop = true;
      (this->*g_quickDragAndDrop)(x, y, value);
      g_inDrop = false;
    }
  };
}

namespace {
  std::uint32_t g_highlight;
  int g_painting;
  std::uint32_t (CSkinMgr::*g_paletteColor)(const SkinPaletteCell&, bool);
  void (UIShortCutWnd::*g_paint)();
  void (UIQuickSlotWnd::*g_quickPaint)();
  bool (UIWindowMgr::*g_processKeyDown)(int, int, int);

  struct PaintScope {
    PaintScope() { ++g_painting; }
    ~PaintScope() { --g_painting; }
  };

  struct SkinHook : CSkinMgr {
    std::uint32_t PaletteColorDetour(const SkinPaletteCell& cell, bool resolveSkin) {
      if (g_painting > 0 && cell.column == 2 && cell.row == 2) {
        return g_highlight;
      }
      return (this->*g_paletteColor)(cell, resolveSkin);
    }
  };

  struct ShortcutPaintHook : UIShortCutWnd {
    void PaintDetour() {
      PaintScope scope;
      (this->*g_paint)();
    }
  };

  struct QuickSlotPaintHook : UIQuickSlotWnd {
    void PaintDetour() {
      PaintScope scope;
      (this->*g_quickPaint)();
    }
  };

  struct KeyHook : UIWindowMgr {
    bool ProcessKeyDownDetour(int key, int keyData, int pressed) {
      if (pressed == 0 && g_modeMgr.GetGameMode() != nullptr && this->hotkeyWnd == nullptr &&
          this->ProcessShortcutKey(this->TranslateHotkey(key, keyData))) {
        return true;
      }
      return (this->*g_processKeyDown)(key, keyData, pressed);
    }
  };
}

RO_PLUGIN_EXPORT bool RoPlugin_Init(const RoHostApi* host) {
  if (host->version < 6) {
    host->Log("%s: needs RoPluginHost API 6 for settings, found %u", kName, host->version);
    return false;
  }
  const bool restore = host->SettingBool(kName, "RestoreAfterLoad");
  const bool all = host->SettingBool(kName, "AllItems");
  const bool hide = host->SettingBool(kName, "HideItemBar");
  const std::int64_t highlight = host->SettingInt(kName, "HighlightColor");
  const bool color = highlight >= 0 && highlight != 0xB4FFB4;
  g_highlight = static_cast<std::uint32_t>(highlight);
  const bool repeat = host->SettingBool(kName, "RepeatHeldKeys");
  if (!restore && !all && !hide && !color && !repeat) {
    host->Log("%s: every setting is off, nothing to do", kName);
    return true;
  }
  if (restore) {
    // plugins\ShortcutWindow.ini, next to this DLL.
    HMODULE self = nullptr;
    GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                       reinterpret_cast<LPCWSTR>(&SaveLayout), &self);
    std::wstring path(MAX_PATH, L'\0');
    DWORD length;
    while ((length = GetModuleFileNameW(self, path.data(), static_cast<DWORD>(path.size()))) == path.size()) {
      path.resize(path.size() * 2);
    }
    path.resize(length);
    g_file = path.substr(0, path.find_last_of(L"\\/") + 1) + L"ShortcutWindow.ini";
  }
  return (!restore ||
          (ro::Hook(host, &CCharacterLinkedUserDataMgr::LoadNormalItemSlots, &UserDataHook::LoadNormalItemSlotsDetour,
                    g_loadNormalItemSlots, kName) &&
           ro::Hook(host, &CCharacterLinkedUserDataMgr::Load, &UserDataHook::LoadDetour, g_load, kName) &&
           ro::Hook(host, &UIWindowMgr::ShowWindowById, &LayoutWindowMgrHook::ShowWindowByIdDetour, g_showWindowById,
                    kName) &&
           ro::HookVirtual<&UIShortCutWnd::StoreInfo>(host, &LayoutShortcutHook::StoreInfoDetour, g_storeInfo, kName))) &&
         (!all || (ro::HookVirtual<&UIShortCutWnd::DragAndDrop>(host, &ShortcutHook::DragAndDropDetour, g_dragAndDrop, kName) &&
                   ro::HookVirtual<&UIQuickSlotWnd::DragAndDrop>(host, &QuickSlotHook::DragAndDropDetour, g_quickDragAndDrop,
                                   kName) &&
                   ro::Hook(host, &CSession::LookupClientItemByIdentity, &SessionHook::LookupDetour, g_lookup, kName))) &&
         (!hide || (ro::HookVirtual<&UIShortCutWnd::OnCreate>(host, &ShortcutHook::OnCreateDetour, g_onCreate, kName) &&
                    ro::HookVirtual<&UIShortCutWnd::SendMsg>(host, &ShortcutHook::SendMsgDetour, g_sendMsg, kName))) &&
         (!color || (ro::Hook(host, &CSkinMgr::PaletteColor, &SkinHook::PaletteColorDetour, g_paletteColor, kName) &&
                     ro::HookVirtual<&UIShortCutWnd::Paint>(host, &ShortcutPaintHook::PaintDetour, g_paint, kName) &&
                     ro::HookVirtual<&UIQuickSlotWnd::Paint>(host, &QuickSlotPaintHook::PaintDetour, g_quickPaint, kName))) &&
         (!repeat || ro::Hook(host, &UIWindowMgr::ProcessKeyDown, &KeyHook::ProcessKeyDownDetour, g_processKeyDown, kName));
}
