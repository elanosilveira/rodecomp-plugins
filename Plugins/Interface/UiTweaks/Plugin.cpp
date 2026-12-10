// Small UI rules; each setting installs its own hooks, only when it differs from the client:
// - RodexTax: UIRodexComposeWnd::Paint charges 2500 zeny per attached item (plus 2% of the zeny sent) and draws it.
//   After the original Paint the detour recomputes m_tax with the setting, which the send checks read, and redraws the
//   tax box and the zeny field colour over the original's.
// - GuildExpLimit: UIGuildPositionManageWnd::SendMsg clamps a position's tax (exp donation) to 0..50; the detour handles
//   that edit (UM_COMMAND, ID_PAYRATE_EDIT) with the setting as limit, then runs the original's common tail.
// - AgencyLevelRange: the adventurer agency windows fill their level boxes with level-5..level+5. UIRegisterPartyWnd
//   (OnCreate, NormalizeLevels) and UIAdvenPartyBoardWnd (OnCreate, then reset and search in SendMsg; ResetSearch and
//   Search are inlined) get the setting's offsets instead.
// - EnglishArrows: UIHotkeyGuideWnd::OnCreate labels the arrow and menu keys with Korean double-byte symbols; the detour
//   relabels them "<", "^", ">", "v" and "=" as WARP does.
// - MvpDropIdentified: the ZC_MVP_GETTING_ITEM handler (inside CGameMode::ProcessIncomingPackets) names the drop with
//   an unidentified ITEM_INFO. It looks up MSI_YOU_RECEIVE_MVP_ITEM2 (used nowhere else) just before calling
//   ITEM_INFO::DisplayName, so the LookupMessage detour arms a flag that the next DisplayName call consumes, naming a
//   copy of the item marked identified.
// - HideZeroLastLogin: UIGuildMemberManageWnd::DrawMember formats a member's last login with
//   strftime(LookupMessage(MSI_TIME_TYPE4), _localtime32(&lastOfflineTime)), so 0 shows 1970-01-01. For such a member
//   the detour makes the LookupMessage detour return "" for MSI_TIME_TYPE4 (an empty date, as WARP writes) and sets
//   lastOfflineTime to one day while the original runs, so _localtime32 never gets a time before 1970 in a timezone
//   west of UTC (it would return null).
// - CloseCutinOnEsc: UIWindowMgr::ProcessHotkeyAction's Esc branch first handles the chat suggestions, a hovered
//   chat-tab or retained child, a modal window and replay; then WARP closes the NPC cutin (WID_ILLUSTWND) and clears
//   the shown image (MM_SHOW_IMAGE "", -1, 1) instead of closing the top window. The detour runs those same checks
//   and, when none applies and the cutin was open, does that and returns; otherwise the original runs.
// - ChatAltGr: AltGr is Ctrl+Alt, so AltGr+key (the '@' of many keyboard layouts, AltGr+0 on French AZERTY) reaches
//   UIWindowMgr::ProcessKeyDown as an Alt shortcut: AltGr+0 is Alt+0, the tenth emotion line of the Alt+M window.
//   When ProcessShortcutKey takes it, ProcessKeyDown clears imeInputActive and WM_CHAR then drops the typed character.
//   While a text box (any UIEditCtrl: chat, whisper, the Alt+M lines...) is hovered and both Ctrl and Alt are down, the
//   ProcessShortcutKey detour skips the shortcut and imeInputActive is set back to 1 after ProcessKeyDown, as WARP
//   FixChatAt's "mov byte [esi+25h], 1" does for the chat box only. Alt or Ctrl alone still runs its shortcut.
// - VendingLimit: UIMerchantShopMakeWnd caps a vending price at 1,000,000,000 where it reads the price edits' text while
//   typing (OnProcess), on leaving an edit and on opening the shop (CommitPrice), and in the chat summary
//   (PrintSellList). Around those calls, an edit holding more than 1,000,000,000 and at most the limit is set to
//   1,000,000,000, and its own text is put back afterwards with the game's price colours, so the cap never fires for
//   prices up to the limit. SendMsg's open-shop path reads and sends the edits' prices, so it is left alone: its own
//   check above 1,000,000,000 only asks for confirmation (MSI_OVERPRICE_MAX). Prices are 32-bit, so the limit is at
//   most 2,147,483,647. WARP CustomVendingLimit also raises the trade window's zeny cap; this leaves it alone.
// - PlainNameBrackets: UINameBalloonText::SetName writes "name『party』" and "guild『position』" when g_serviceType is
//   ServiceKorea, else "name (party)" and "guild [position]"; those are its only service-type checks. It runs with
//   g_serviceType moved off Korea, so Korea gets the plain brackets too (WARP GuildBrackets).
// - SkillShoutSuffix: CGameMode::SendMsg's MM_MAKE_SKILL_USED_MSG case makes the caster say "<skill> !!" (AM_CHAT to
//   the actor). While that case runs, the virtual CGameActor::SendMsg detour rewrites an AM_CHAT text ending in " !!"
//   to end in the setting instead (NEMO MonsterCastSkillSuffix). NEMO ChangeMaxFriendsValue is not offered: 40 is the
//   size of UIMessengerGroupWnd's gauge and icon arrays, not just a displayed number.
// - EmoteCoin: CCashEmotionMgr::Initialize creates g_cashEmotionMgr, whose purchaseItemId (ITEMID_NYANGVINE_FRUIT,
//   6909) is the item an emote pack costs: UICashEmotionWnd checks the inventory count of it and sends it in
//   CZ_REQ_BUY_EMOTION_EXPANSION. After Initialize the detour sets it to the setting (NEMO ChangeEmoteCoin).
#include "RoPlugin.h"
#include "Contents/Actors/GameActor.h"
#include "Contents/CashEmotion/CashEmotionMgr.h"
#include "Contents/Items/ItemId.h"

#include "Client/Mode/CGameMode.h"
#include "Client/Mode/ModeMessage.h"
#include "Client/Mode/ModeMgr.h"
#include "Client/Replay/Replay.h"
#include "Client/Session/Session.h"
#include "Contents/Guild/GuildInfo.h"
#include "Contents/Items/ItemInfo.h"
#include "Contents/Tables/MessageTable.h"
#include "Resource/Bitmap/BitmapResource.h"
#include "Resource/Bitmap/TextureNames.h"
#include "Resource/MSGSTRINGID.h"
#include "Resource/ResourceMgr.h"
#include "UI/Buttons/UIBitmapButton.h"
#include "UI/Chat/UINewChatWnd.h"
#include "UI/Edit/UIEditCtrl.h"
#include "UI/Edit/UIEditCtrl_Currency.h"
#include "UI/GameSettings/UIHotkeyGuideWnd.h"
#include "UI/Guild/UIGuildWnd.h"
#include "UI/Party/UIAdvenPartyBoardWnd.h"
#include "UI/Party/UIRegisterPartyWnd.h"
#include "UI/Rodex/UIRodexComposeWnd.h"
#include "UI/Shop/PriceColor.h"
#include "UI/Shop/UIMerchantShopMakeWnd.h"
#include "UI/Window/UIEnums.h"
#include "UI/Window/UIWindowMgr.h"
#include "UI/Window/WindowId.h"
#include "Utility/Text/FormatString.h"
#include "Utility/Text/GroupedInteger.h"
#include "Contents/Configuration/ServiceConfiguration.h"
#include "Contents/Configuration/ServiceEnums.h"
#include "UI/Text/UINameBalloonText.h"

#include <algorithm>
#include <cctype>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <string>

namespace {
  constexpr const char* kName = "UiTweaks";
  constexpr int kClientRodexTax = 2500;
  constexpr int kClientGuildExpLimit = 50;
  constexpr int kClientAgencyRange = 5;

  int g_rodexTax;
  int g_guildExpLimit;
  int g_agencyBelow;
  int g_agencyAbove;
  bool g_mvp;
  bool g_mvpPending;
  bool g_zeroLastLogin;

  // ---- RodexTax ----
  void (UIRodexComposeWnd::*g_rodexPaint)();

  struct RodexHook : UIRodexComposeWnd {
    void PaintDetour() {
      (this->*g_rodexPaint)();
      if (this->m_zeny->Text() == nullptr) {
        return;
      }
      char inputBuf[260] = {};
      strcpy_s(inputBuf, sizeof(inputBuf), this->m_zeny->Text());
      g_session.IsNumberWithCommas(inputBuf);
      const std::int64_t inputZeny = _atoi64(inputBuf);
      const std::int64_t tax = static_cast<std::int64_t>(g_session.CountSelectionItems()) * g_rodexTax + (inputZeny * 2) / 100;
      this->m_tax = tax;

      this->DrawBitmap(9, 377, static_cast<CBitmapRes*>(ResourceMgr::Instance().Load(Resolve("유저인터페이스\\basic_interface\\rodexsystem\\renewal\\bg_tax.bmp"))), true);
      char taxBuf[260] = {};
      FormatGroupedInteger(tax, taxBuf, sizeof(taxBuf));
      const std::uint32_t taxColor = (inputZeny + tax > g_session.m_zeny) ? 0x4E71CF : 0;
      this->DrawRightAlignedText(104, 382, taxBuf, 0, 0, 11, taxColor, 0);
      if (this->m_zeny->Length() != 0) {
        if (inputZeny > g_session.m_zeny || inputZeny + tax > g_session.m_zeny) {
          this->m_zeny->TextColor(0xFF, 0, 0, 0xFFFFFFFF);
        } else {
          this->m_zeny->TextColor(0, 0, 0, 0xFFFFFFFF);
        }
      }
    }
  };

  // ---- GuildExpLimit ----
  int (UIGuildPositionManageWnd::*g_guildSendMsg)(UIWindow*, int, std::intptr_t, std::intptr_t, std::intptr_t, std::intptr_t);

  struct GuildPositionHook : UIGuildPositionManageWnd {
    int SendMsgDetour(UIWindow* sender, int message, std::intptr_t a1, std::intptr_t a2, std::intptr_t a3, std::intptr_t a4) {
      if (message != UM_COMMAND || a1 != ID_PAYRATE_EDIT) {
        return (this->*g_guildSendMsg)(sender, message, a1, a2, a3, a4);
      }
      if (!this->taxEdits[0]) {
        return 0;
      }
      int row = static_cast<int>(a1) - 276;
      for (int index = 0; index < 11; ++index) {
        if (this->taxEdits[index] == sender) {
          row = index;
          break;
        }
      }
      int found;
      GuildPositionEntry& position = this->PositionAt(this->m_scrollTop + row, &found);
      if (found) {
        position.tax = std::atoi(this->taxEdits[row]->Text());
        if (position.tax < 0 || position.tax > g_guildExpLimit) {
          g_windowMgr.SendNotice(UIM_PUSHINTOCHATHISTORY,
                                 reinterpret_cast<std::intptr_t>(FormatOwnedString(LookupMessage(MSI_CANNOT_OFFER_GUILD_EXP_MAX_RATE), g_guildExpLimit, 0).c_str()),
                                 0xFF, 0, 0, 0);
          position.tax = std::clamp(position.tax, 0, g_guildExpLimit);
        }
        this->m_positionMap[position.positionId] = position;
      }
      if (g_guildInfo.isMaster && this->m_positionMap.size()) {
        this->m_button->Move(this->geometry.width - 61, this->geometry.height - 23);
      } else {
        this->m_button->Move(-200, -200);
      }
      this->InvalidateChildren();
      return 0;
    }
  };

  // ---- AgencyLevelRange ----
  void (UIRegisterPartyWnd::*g_registerOnCreate)(int, int);
  void (UIRegisterPartyWnd::*g_normalizeLevels)();
  void (UIAdvenPartyBoardWnd::*g_boardOnCreate)(int, int);
  int (UIAdvenPartyBoardWnd::*g_boardSendMsg)(UIWindow*, int, std::intptr_t, std::intptr_t, std::intptr_t, std::intptr_t);

  bool Digits(const char* text) {
    if (text == nullptr || *text == '\0') {
      return false;
    }
    for (; *text != '\0'; ++text) {
      if (!std::isdigit(static_cast<unsigned char>(*text))) {
        return false;
      }
    }
    return true;
  }

  void SetLevel(UIEditCtrl* edit, int level) {
    char number[10] = {};
    StringFormat(number, sizeof(number), _TRUNCATE, "%d", level);
    edit->SetText(number);
  }

  int MinimumLevel() {
    return std::max(1, g_session.m_level - g_agencyBelow);
  }

  int MaximumLevel() {
    return g_session.m_level + g_agencyAbove;
  }

  struct RegisterPartyHook : UIRegisterPartyWnd {
    void OnCreateDetour(int width, int height) {
      (this->*g_registerOnCreate)(width, height);
      SetLevel(this->minimum, MinimumLevel());
      SetLevel(this->maximum, MaximumLevel());
    }

    void NormalizeLevelsDetour() {
      if (!Digits(this->minimum->Text())) {
        SetLevel(this->minimum, MinimumLevel());
      }
      if (!Digits(this->maximum->Text())) {
        SetLevel(this->maximum, MaximumLevel());
      }
    }
  };

  struct PartyBoardHook : UIAdvenPartyBoardWnd {
    void OnCreateDetour(int width, int height) {
      (this->*g_boardOnCreate)(width, height);
      SetLevel(this->minimum, MinimumLevel());
      SetLevel(this->maximum, MaximumLevel());
    }

    int SendMsgDetour(UIWindow* sender, int message, std::intptr_t a, std::intptr_t b, std::intptr_t c, std::intptr_t d) {
      if (message == UM_COMMAND && a == ID_FIND) {
        if (!Digits(this->minimum->Text())) {
          SetLevel(this->minimum, MinimumLevel());
        }
        if (!Digits(this->maximum->Text())) {
          SetLevel(this->maximum, MaximumLevel());
        }
      }
      const int result = (this->*g_boardSendMsg)(sender, message, a, b, c, d);
      if (message == UM_COMMAND && a == ID_RESET) {
        SetLevel(this->minimum, MinimumLevel());
        SetLevel(this->maximum, MaximumLevel());
      }
      return result;
    }
  };

  // ---- EnglishArrows ----
  void (UIHotkeyGuideWnd::*g_hotkeyOnCreate)(int, int);

  struct HotkeyGuideHook : UIHotkeyGuideWnd {
    void OnCreateDetour(int width, int height) {
      (this->*g_hotkeyOnCreate)(width, height);
      static constexpr std::pair<int, const char*> kLabels[] = {{8, "<"}, {37, "<"}, {38, "^"}, {39, ">"}, {40, "v"}, {93, "="}};
      for (const auto& [key, text] : kLabels) {
        if (const auto found = this->m_labels.find(key); found != this->m_labels.end()) {
          found->second.text = text;
        }
      }
    }
  };

  // ---- MvpDropIdentified / HideZeroLastLogin ----
  decltype(&LookupMessage) g_lookupMessage;
  std::string (ITEM_INFO::*g_displayName)(unsigned char) const;

  const char* LookupMessageDetour(int id) {
    if (g_zeroLastLogin && id == MSI_TIME_TYPE4) {
      return "";
    }
    if (g_mvp && id == MSI_YOU_RECEIVE_MVP_ITEM2) {
      g_mvpPending = true;
    }
    return g_lookupMessage(id);
  }

  struct ItemInfoHook : ITEM_INFO {
    std::string DisplayNameDetour(unsigned char detailed) const {
      if (!g_mvpPending) {
        return (this->*g_displayName)(detailed);
      }
      g_mvpPending = false;
      ITEM_INFO identified(*this);
      identified.identified = 1;
      return (identified.*g_displayName)(detailed);
    }
  };

  // ---- HideZeroLastLogin ----
  bool (UIGuildMemberManageWnd::*g_drawMember)(GuildInfo::Member&, int&, int);

  struct GuildMemberHook : UIGuildMemberManageWnd {
    // DrawMember is protected: its address is taken from inside a derived class.
    static bool (UIGuildMemberManageWnd::*Target())(GuildInfo::Member&, int&, int) { return &GuildMemberHook::DrawMember; }

    bool DrawMemberDetour(GuildInfo::Member& member, int& index, int row) {
      if (member.lastOfflineTime != 0) {
        return (this->*g_drawMember)(member, index, row);
      }
      member.lastOfflineTime = 86400;
      g_zeroLastLogin = true;
      const bool result = (this->*g_drawMember)(member, index, row);
      g_zeroLastLogin = false;
      member.lastOfflineTime = 0;
      return result;
    }
  };

  // ---- CloseCutinOnEsc ----
  bool (UIWindowMgr::*g_processHotkeyAction)(int, int);
  bool (UIWindowMgr::*g_processKeyDown)(int, int, int);
  bool (UIWindowMgr::*g_processShortcutKey)(int);
  bool g_inKeyDown = false;
  bool g_altGrShortcut = false;

  struct WindowMgrHook : UIWindowMgr {
    // The Esc branch's checks that come before the point where WARP closes the cutin; true when one of them handles Esc.
    bool EscHandledEarlier() {
      const bool historyChat = this->windowHistory.begin() != this->windowHistory.end() && *this->windowHistory.begin() == 1;
      if ((this->IsHoverOnWindow01C8Button() || historyChat) && this->inputSuggestionsEnabled != 0 && this->chatModeChanged != 0) {
        return true;
      }
      if (this->chatWnd && this->hoverWindow) {
        UIWindow* parent = this->hoverWindow->parent;
        if (parent && this->hoverWindow->geometry.x != -100) {
          if (parent == reinterpret_cast<UIWindow*>(this->chatWnd->m_tabControl)) {
            return true;
          }
          for (const auto& retained : this->retainedWindows) {
            if (retained.second == parent) {
              return true;
            }
          }
        }
      }
      if (this->HasModalWindow()) {
        return true;
      }
      const int id = this->windowHistory.begin() != this->windowHistory.end() ? *this->windowHistory.begin() : -1;
      return g_replayAnimationScaling != 0 && (static_cast<unsigned int>(id) > 10040 || this->policy[id].actions[3] == 0);
    }

    bool ProcessHotkeyActionDetour(int action, int pressed) {
      if (action != VK_ESCAPE || !pressed || this->EscHandledEarlier() || !this->CloseWindow(WID_ILLUSTWND)) {
        return (this->*g_processHotkeyAction)(action, pressed);
      }
      if (this->autoMessageWnd != 0) {
        g_session.m_autoReplyEnabled = false;
      }
      g_modeMgr.GetGameMode()->SendMsg(MM_SHOW_IMAGE, reinterpret_cast<int>(""), -1, 1, 0);
      return false;
    }

    // AltGr is reported as Ctrl and Alt held together; Alt alone or Ctrl alone is a real shortcut.
    static bool AltGrDown() {
      return (GetKeyState(VK_CONTROL) & 0x8000) && (GetKeyState(VK_MENU) & 0x8000);
    }

    bool ProcessShortcutKeyDetour(int action) {
      if (g_inKeyDown && AltGrDown() && dynamic_cast<UIEditCtrl*>(this->hoverWindow) != nullptr) {
        g_altGrShortcut = true;
        return false;
      }
      return (this->*g_processShortcutKey)(action);
    }

    bool ProcessKeyDownDetour(int key, int keyData, int pressed) {
      g_inKeyDown = true;
      g_altGrShortcut = false;
      const bool result = (this->*g_processKeyDown)(key, keyData, pressed);
      g_inKeyDown = false;
      if (g_altGrShortcut) {
        this->imeInputActive = 1;
      }
      return result;
    }
  };

  // ---- VendingLimit ----
  constexpr std::int64_t kClientVendingLimit = 1000000000;
  constexpr int kVendingMode = 0;  // MERCHANT_SHOP_VENDING, private to UIItemWindows.cpp
  std::int64_t g_vendingLimit;
  void (UIMerchantShopMakeWnd::*g_shopOnProcess)();
  int (UIMerchantShopMakeWnd::*g_commitPrice)(int);
  void (UIMerchantShopMakeWnd::*g_printSellList)();

  // The price edits whose text was swapped for the client's limit, with that text.
  struct SwappedPrices {
    UIEditCtrl* edits[13] = {};
    std::string texts[13];
    int count = 0;
  };

  struct ShopHook : UIMerchantShopMakeWnd {
    SwappedPrices SwapHighPrices() {
      SwappedPrices swapped;
      if (this->mode != kVendingMode) {
        return swapped;
      }
      for (int index = 0; index < this->slotCount && index < 13; ++index) {
        UIEditCtrl* edit = this->priceEdits[index];
        if (edit == nullptr) {
          continue;
        }
        char text[24] = {};
        std::strncpy(text, edit->Text(), sizeof(text) - 1);
        if (!g_session.IsNumberWithCommas(text)) {
          continue;
        }
        const std::int64_t price = _atoi64(text);
        if (price > kClientVendingLimit && price <= g_vendingLimit) {
          swapped.edits[swapped.count] = edit;
          swapped.texts[swapped.count++] = edit->Text();
          edit->text = "1000000000";
        }
      }
      return swapped;
    }

    void Restore(const SwappedPrices& swapped) {
      for (int i = 0; i < swapped.count; ++i) {
        UIEditCtrl* edit = swapped.edits[i];
        char text[24] = {};
        std::strncpy(text, swapped.texts[i].c_str(), sizeof(text) - 1);
        g_session.IsNumberWithCommas(text);
        const std::int64_t price = _atoi64(text);
        const PriceColors colors = this->PriceColor(price);
        edit->TextColor(GetRValue(colors.primary), GetGValue(colors.primary), GetBValue(colors.primary), colors.secondary);
        char grouped[32];
        FormatGroupedInteger(price, grouped, sizeof(grouped));
        edit->text = grouped;
        if (this->previousPriceText == "1,000,000,000" || this->previousPriceText == "1000000000") {
          this->previousPriceText = grouped;
          this->previousPriceLength = static_cast<int>(edit->text.size());
        }
        edit->Invalidate();
      }
    }

    void OnProcessDetour() {
      const SwappedPrices swapped = this->SwapHighPrices();
      (this->*g_shopOnProcess)();
      this->Restore(swapped);
    }

    int CommitPriceDetour(int next) {
      const SwappedPrices swapped = this->SwapHighPrices();
      const int result = (this->*g_commitPrice)(next);
      this->Restore(swapped);
      return result;
    }

    void PrintSellListDetour() {
      const SwappedPrices swapped = this->SwapHighPrices();
      (this->*g_printSellList)();
      this->Restore(swapped);
    }
  };

  void (UINameBalloonText::*g_setName)(const CActorNameCard&, bool, unsigned char);

  struct NameBalloonHook : UINameBalloonText {
    void SetNameDetour(const CActorNameCard& info, bool stripHash, unsigned char monsterType) {
      const int serviceType = g_serviceType;
      if (serviceType == ServiceKorea) {
        g_serviceType = ServiceAmerica;
      }
      (this->*g_setName)(info, stripHash, monsterType);
      g_serviceType = serviceType;
    }
  };
}

namespace {
  std::string g_skillSuffix;
  bool g_inSkillUsed;
  int (CGameMode::*g_modeSendMsg)(int, int, int, int, int);
  void (CGameActor::*g_actorSendMsg)(CGameObject*, std::int64_t, std::int64_t, std::int64_t, std::int64_t, std::int64_t, std::int64_t, std::int64_t);

  struct SkillShoutModeHook : CGameMode {
    int SendMsgDetour(int event, int a, int b, int c, int d) {
      if (event != MM_MAKE_SKILL_USED_MSG) {
        return (this->*g_modeSendMsg)(event, a, b, c, d);
      }
      g_inSkillUsed = true;
      const int result = (this->*g_modeSendMsg)(event, a, b, c, d);
      g_inSkillUsed = false;
      return result;
    }
  };

  struct SkillShoutActorHook : CGameActor {
    void SendMsgDetour(CGameObject* sender, std::int64_t message, std::int64_t b, std::int64_t c, std::int64_t d, std::int64_t e, std::int64_t f, std::int64_t g) {
      if (g_inSkillUsed && message == AM_CHAT) {
        const char* text = reinterpret_cast<const char*>(static_cast<std::intptr_t>(b));
        const std::size_t length = std::strlen(text);
        if (length >= 3 && std::strcmp(text + length - 3, " !!") == 0) {
          const std::string rewritten = std::string(text, length - 3) + g_skillSuffix;
          (this->*g_actorSendMsg)(sender, message, reinterpret_cast<std::intptr_t>(rewritten.c_str()), c, d, e, f, g);
          return;
        }
      }
      (this->*g_actorSendMsg)(sender, message, b, c, d, e, f, g);
    }
  };
}

namespace {
  int g_emoteCoin;
  bool (*g_initializeEmotions)();

  bool InitializeEmotionsDetour() {
    const bool created = g_initializeEmotions();
    if (g_cashEmotionMgr != nullptr) {
      g_cashEmotionMgr->purchaseItemId = g_emoteCoin;
    }
    return created;
  }
}

RO_PLUGIN_EXPORT bool RoPlugin_Init(const RoHostApi* host) {
  if (host->version < 6) {
    host->Log("%s: needs RoPluginHost API 6 for settings, found %u", kName, host->version);
    return false;
  }
  g_rodexTax = static_cast<int>(host->SettingInt(kName, "RodexTax"));
  g_guildExpLimit = static_cast<int>(host->SettingInt(kName, "GuildExpLimit"));
  g_agencyBelow = static_cast<int>(host->SettingInt(kName, "AgencyLevelsBelow"));
  g_agencyAbove = static_cast<int>(host->SettingInt(kName, "AgencyLevelsAbove"));
  const bool arrows = host->SettingBool(kName, "EnglishArrows");
  g_mvp = host->SettingBool(kName, "MvpDropIdentified");
  const bool zeroDate = host->SettingBool(kName, "HideZeroLastLogin");
  const bool cutin = host->SettingBool(kName, "CloseCutinOnEsc");
  const bool altGr = host->SettingBool(kName, "ChatAltGr");
  const bool agency = g_agencyBelow != kClientAgencyRange || g_agencyAbove != kClientAgencyRange;
  g_vendingLimit = std::min<std::int64_t>(host->SettingInt(kName, "VendingLimit"), 0x7FFFFFFF);
  const bool vending = g_vendingLimit > kClientVendingLimit;
  const bool plainBrackets = host->SettingBool(kName, "PlainNameBrackets");
  const char* suffix = host->SettingString(kName, "SkillShoutSuffix");
  g_skillSuffix = suffix != nullptr ? suffix : " !!";
  const bool skillShout = g_skillSuffix != " !!";
  g_emoteCoin = static_cast<int>(host->SettingInt(kName, "EmoteCoin"));
  const bool emoteCoin = g_emoteCoin > 0 && g_emoteCoin != ITEMID_NYANGVINE_FRUIT;

  return (g_rodexTax == kClientRodexTax ||
          ro::HookVirtual<&UIRodexComposeWnd::Paint>(host, &RodexHook::PaintDetour, g_rodexPaint, kName)) &&
         (g_guildExpLimit == kClientGuildExpLimit ||
          ro::HookVirtual<&UIGuildPositionManageWnd::SendMsg>(host, &GuildPositionHook::SendMsgDetour, g_guildSendMsg, kName)) &&
         (!agency ||
          (ro::HookVirtual<&UIRegisterPartyWnd::OnCreate>(host, &RegisterPartyHook::OnCreateDetour, g_registerOnCreate, kName) &&
           ro::Hook(host, &UIRegisterPartyWnd::NormalizeLevels, &RegisterPartyHook::NormalizeLevelsDetour, g_normalizeLevels, kName) &&
           ro::HookVirtual<&UIAdvenPartyBoardWnd::OnCreate>(host, &PartyBoardHook::OnCreateDetour, g_boardOnCreate, kName) &&
           ro::HookVirtual<&UIAdvenPartyBoardWnd::SendMsg>(host, &PartyBoardHook::SendMsgDetour, g_boardSendMsg, kName))) &&
         (!arrows ||
          ro::HookVirtual<&UIHotkeyGuideWnd::OnCreate>(host, &HotkeyGuideHook::OnCreateDetour, g_hotkeyOnCreate, kName)) &&
         ((!g_mvp && !zeroDate) || ro::Hook(host, &LookupMessage, &LookupMessageDetour, g_lookupMessage, kName)) &&
         (!g_mvp || ro::Hook(host, &ITEM_INFO::DisplayName, &ItemInfoHook::DisplayNameDetour, g_displayName, kName)) &&
         (!zeroDate || ro::Hook(host, GuildMemberHook::Target(), &GuildMemberHook::DrawMemberDetour, g_drawMember, kName)) &&
         (!cutin || ro::Hook(host, &UIWindowMgr::ProcessHotkeyAction, &WindowMgrHook::ProcessHotkeyActionDetour, g_processHotkeyAction, kName)) &&
         (!altGr ||
          (ro::Hook(host, &UIWindowMgr::ProcessKeyDown, &WindowMgrHook::ProcessKeyDownDetour, g_processKeyDown, kName) &&
           ro::Hook(host, &UIWindowMgr::ProcessShortcutKey, &WindowMgrHook::ProcessShortcutKeyDetour, g_processShortcutKey, kName))) &&
         (!vending ||
          (ro::HookVirtual<&UIMerchantShopMakeWnd::OnProcess>(host, &ShopHook::OnProcessDetour, g_shopOnProcess, kName) &&
           ro::Hook(host, &UIMerchantShopMakeWnd::CommitPrice, &ShopHook::CommitPriceDetour, g_commitPrice, kName) &&
           ro::Hook(host, &UIMerchantShopMakeWnd::PrintSellList, &ShopHook::PrintSellListDetour, g_printSellList, kName))) &&
         (!plainBrackets ||
          ro::HookVirtual<&UINameBalloonText::SetName>(host, &NameBalloonHook::SetNameDetour,
                          g_setName, kName)) &&
         (!skillShout ||
          (ro::HookVirtual<&CGameMode::SendMsg>(host, &SkillShoutModeHook::SendMsgDetour, g_modeSendMsg, kName) &&
           ro::HookVirtual<&CGameActor::SendMsg>(host, &SkillShoutActorHook::SendMsgDetour,
                           g_actorSendMsg, kName))) &&
         (!emoteCoin || ro::Hook(host, &CCashEmotionMgr::Initialize, &InitializeEmotionsDetour, g_initializeEmotions, kName));
}
