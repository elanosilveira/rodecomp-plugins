#include "Controls.h"
#include "Client/Session/Session.h"
#include "Client/Session/MemorialDungeonState.h"
#include "Contents/Skills/SkillInfo.h"
#include "UI/Acceptance/UIJoinPartyAcceptWnd.h"
#include "UI/Buttons/UIStaticBitmap.h"
#include "UI/Text/UIStaticText.h"
#include "UI/Dialogs/UIMessageBox.h"
#include "UI/Dialogs/UIMessageBoxAutoreturn.h"
#include "UI/Dialogs/UINoticeConfirmWnd.h"
#include "UI/Text/UIStaticText.h"
#include "UI/Dialogs/UINoticeWnd.h"
#include "UI/Dialogs/UITipOfTheDayWnd.h"
#include "UI/EntryQueue/UIEntryQueueWnd.h"
#include "UI/Items/UINotifyItemObtainWnd.h"
#include "UI/Items/UISpellListWnd.h"
#include "UI/Navigation/UIMemorialDunWnd.h"
#include "UI/Replay/UIReplayControlWnd.h"
#include "UI/Text/UITextViewer.h"
#include "UI/Window/UIEnums.h"
#include "UI/Window/WindowId.h"
#include <algorithm>
#include <ctime>

namespace {
  using namespace cui;
  using std::to_string;

  std::string Text(UITextViewer* viewer) {
    std::string result;
    if (viewer) for (const auto& line : viewer->lines) {
      if (!result.empty()) result += "<br/>";
      result += RichText(line.c_str());
    }
    return result;
  }

  // The viewer wraps at the native font's column limit. Preserve authored line breaks, but
  // prefer the live viewer if UM_CHANGEMSG replaced the text without updating messageText.
  std::string MessageBody(const std::string& text, UITextViewer* viewer) {
    size_t pos = 0;
    auto skipSpaces = [&] { while (pos < text.size() && static_cast<unsigned char>(text[pos]) <= ' ') ++pos; };
    if (viewer) for (const auto& line : viewer->lines) {
      for (unsigned char ch : line) {
        if (ch <= ' ') continue;
        skipSpaces();
        if (pos == text.size() || static_cast<unsigned char>(text[pos++]) != ch) return Text(viewer);
      }
    }
    skipSpaces();
    return pos == text.size() ? RichText(text.c_str()) : Text(viewer);
  }

  class Prompt final : public ControlsWindow {
  public:
    using ControlsWindow::ControlsWindow;
    bool FollowsGame() const override { return Id() == WID_NOTIFYITEMOBTAINWND; }
    std::uint64_t Stamp(UIWindow& w) const override {
      Hash hash;
      switch (Id()) {
      case kModalId: {
        auto& box = static_cast<UIMessageBox&>(w);
        if (box.viewer) for (auto& line : box.viewer->lines) hash.Add(line);
        hash.Add(box.caption);
        break;
      }
      case kAutoReturnId: return static_cast<UIMessageBoxAutoreturn&>(w).remaining;
      case WID_NOTIFYITEMOBTAINWND: return static_cast<UINotifyItemObtainWnd&>(w).m_shownTick;
      case WID_NOTICEWND: {
        auto& n = static_cast<UINoticeWnd&>(w);
        hash.Add(n.m_index); hash.Add(n.m_scroll);
        break;
      }
      case WID_TIPOFTHEDAYWND: {
        auto& t = static_cast<UITipOfTheDayWnd&>(w);
        hash.Add(t.m_tipIndex); hash.Add(t.m_showTipsAtStartup);
        break;
      }
      case WID_ENTRYQUEUEREQUESTWND: return static_cast<UIEntryQueueRequestWnd&>(w).m_elapsed;
      case WID_ENTRYQUEUESTANDBYWND: {
        auto& q = static_cast<UIEntryQueueStandByWnd&>(w);
        hash.Add(q.m_queueName); hash.Add(q.m_waiting); hash.Add(q.m_ranking);
        break;
      }
      case WID_PETEGGLISTWND:
      case WID_SPELLLISTWND: {
        auto& list = static_cast<UIItemIdentifyWnd&>(w);
        hash.Add(list.m_selected);
        if (Id() == WID_SPELLLISTWND) {
          for (int id : static_cast<UISpellListWnd&>(w).m_skills) hash.Add(id);
        } else for (auto& item : list.m_items) hash.Add(item.itemIndex);
        break;
      }
      case WID_MEMORIALDUNWND:
        hash.Add(g_session.memorialDungeonName); hash.Add(g_session.memorialDungeonState);
        hash.Add(g_session.memorialExpirationTime); hash.Add(g_session.memorialCreationTime);
        hash.Add(g_session.memorialQueuePosition); hash.Add(g_session.partyLeader);
        break;
      case WID_REPLAYCONTROLWND: {
        auto& replay = static_cast<UIReplayControlWnd&>(w);
        replay.RefreshInfo();
        hash.Add(replay.m_paused);
        for (auto* text : replay.m_texts) if (text) hash.Add(text->text);
        break;
      }
      }
      return hash.value;
    }
    void Build(Controls& c, UIWindow& w) override {
      switch (Id()) {
      case kModalId: {
        auto& box = static_cast<UIMessageBox&>(w);
        // The game passes the Korean "메시지" ("Message") as the caption of most confirms, which is what the title
        // bar already says; in a non-Korean client it shows as garbage. Only an ASCII caption adds information.
        const bool readable = std::all_of(box.caption.begin(), box.caption.end(), [](char ch) { return static_cast<unsigned char>(ch) < 0x80; });
        if (!box.caption.empty() && readable) c.Rich(RichText(box.caption.c_str()));
        for (auto* child : w.m_children) {
          if (auto* icon = dynamic_cast<UIStaticBitmap*>(child); icon && child->geometry.visible && !icon->bitmap.empty())
            c.Image(ResourceSource(icon->bitmap));
        }
        c.Rich(MessageBody(box.messageText, box.viewer));
        c.BeginRow();
        for (auto* child : w.m_children) {
          if (!child->geometry.visible) continue;
          switch (child->geometry.id) {
          case ID_OK: c.Primary("OK", Command(ID_OK)); break;
          case ID_CANCEL: c.Button("Cancel", Command(ID_CANCEL)); break;
          case ID_YES: c.Button("Yes", Command(ID_YES)); break;
          case ID_NO: c.Button("No", Command(ID_NO)); break;
          case ID_RESTART_WEB_LINK: c.Button("Open website", Message(UM_TEXT_LBTN_UP, ID_RESTART_WEB_LINK)); break;
          }
        }
        c.EndRow();
        break;
      }
      case kAutoReturnId: {
        // WindowFrameUpdate calls OnProcess even for hidden windows; the native timer owns the response.
        auto& box = static_cast<UIMessageBoxAutoreturn&>(w);
        c.Rich(MessageBody(box.messageText, box.viewer));
        if (box.seconds) c.Progress("Seconds left", box.remaining, box.seconds);
        c.Button("Cancel", Command(ID_CANCEL));
        break;
      }
      case WID_NOTICECONFIRMWND:
        c.Confirm(Text(static_cast<UINoticeConfirmWnd&>(w).m_viewer), Command(ID_OK), Command(ID_CANCEL), "Continue", "Quit");
        break;
      case WID_STARPLACEACCEPTWND:
      case WID_YOURITEMWND:
        c.Confirm(Text(static_cast<UIExchangeAcceptWnd&>(w).viewer), Command(ID_OK), Command(ID_CANCEL));
        break;
      case WID_NOTICEWND: {
        auto& n = static_cast<UINoticeWnd&>(w);
        for (auto* line : n.m_texts) if (line && !line->text.empty()) c.Rich(RichText(line->text.c_str()));
        c.BeginRow();
        c.Button("Previous", Command(ID_PREV), n.m_index > 0);
        c.Button("Page up", Message(UM_SCROLLVERT, -19), n.m_scroll > n.m_scrollPositions[n.m_index]);
        c.Button("Page down", Message(UM_SCROLLVERT, 19), n.m_scroll + 19 < n.m_bottomPositions[n.m_index]);
        c.Button("Next", Command(ID_NEXT), n.m_index < n.m_noticeCount);
        c.Button("OK", Command(ID_OK));
        c.EndRow();
        break;
      }
      case WID_TIPOFTHEDAYWND: {
        auto& t = static_cast<UITipOfTheDayWnd&>(w);
        c.Rich(Text(t.m_textViewer));
        c.Check("Show tips at startup", t.m_showTipsAtStartup != 0, Command(ID_CHECK, !t.m_showTipsAtStartup));
        c.BeginRow();
        c.Button("Previous", Command(ID_PREV)); c.Button("Next", Command(ID_NEXT)); c.Button("Close", Command(ID_CLOSE));
        c.EndRow();
        break;
      }
      case WID_ENTRYQUEUEREQUESTWND: {
        auto& q = static_cast<UIEntryQueueRequestWnd&>(w);
        if (q.m_countdown) c.Label(ToUtf8(q.m_countdown->text.c_str()));
        c.Confirm(Text(q.m_viewer), Command(0), Command(1), "Join", "Decline");
        break;
      }
      case WID_ENTRYQUEUESTANDBYWND:
        c.Confirm(Text(static_cast<UIEntryQueueStandByWnd&>(w).m_viewer), Command(1), Command(0), "Hide", "Leave queue");
        break;
      case WID_ENTRYQUEUEHELPWND:
        c.Rich(Text(static_cast<UIEntryQueueHelpWnd&>(w).m_viewer)); c.Button("Close", Command(0)); break;
      case WID_NOTIFYITEMOBTAINWND: {
        auto& loot = static_cast<UINotifyItemObtainWnd&>(w);
        if (loot.m_kind == ITEM_OBTAIN_NOTICE_ITEM) c.Image(ItemIcon(loot.m_item));
        c.Rich(RichText(loot.m_message.c_str()));
        break;
      }
      case WID_NOTIFYLEVELUPWND: c.Button("Level up!  View stats", Command(ID_STATUS)); break;
      case WID_NOTIFYJOBLEVELUPWND: c.Button("Job level up!  View skills", Command(ID_STATUS)); break;
      case WID_NOTIFYQUESTWND: c.Button("Quest update", Command(ID_STATUS)); break;
      case WID_NCASH_CALLWND: c.Button("Cash shop", Command(ID_STATUS)); break;
      case WID_OPENROULLETTEWND: c.Button("Roulette", Command(ID_STATUS)); break;
      case WID_REBIRTHWND:
        c.Button("Resurrect here", Command(ID_REBIRTH));
        c.Button("Return to save point", Command(ID_RESTART));
        c.Button("Character selection", Command(ID_TO_CHARACTER_SELECT));
        c.Button("Quit game", Command(ID_QUIT)); c.Button("Cancel", Command(ID_CANCEL)); break;
      case WID_PETEGGLISTWND:
      case WID_SPELLLISTWND: {
        auto& list = static_cast<UIItemIdentifyWnd&>(w);
        int i = 0;
        auto row = [&](const std::string& name, const std::string& icon) {
          auto select = [i](UIWindow& target) { static_cast<UIItemIdentifyWnd&>(target).m_selected = i; target.Invalidate(); };
          c.Row(name, list.m_selected == i, select, [select](UIWindow& target) { select(target); Command(ID_OK)(target); }, icon);
          ++i;
        };
        c.BeginList();
        if (Id() == WID_SPELLLISTWND) {
          for (int id : static_cast<UISpellListWnd&>(w).m_skills) row(ToUtf8(CSkillInfo::DisplayName(id)), {});
        } else for (auto& item : list.m_items) row(ToUtf8(item.DisplayName(0).c_str()), ItemIcon(item));
        c.EndList();
        c.BeginRow();
        c.Button(Id() == WID_SPELLLISTWND ? "Choose" : "Hatch", Command(ID_OK), list.m_selected >= 0 && list.m_selected < i);
        c.Button("Cancel", Command(ID_CANCEL)); c.EndRow();
        break;
      }
      case WID_MEMORIALDUNWND: {
        c.Label(ToUtf8(g_session.memorialDungeonName.c_str()));
        const auto state = g_session.memorialDungeonState;
        if (state == MEMORIAL_DUNGEON_STATE_ENTRY_EXPIRED) {
          c.Label("The entry period has expired."); c.Button("OK", Command(ID_OK)); break;
        }
        if (state == MEMORIAL_DUNGEON_STATE_WAITING) c.Label("Queue position: " + to_string(g_session.memorialQueuePosition));
        else {
          const bool ready = state == MEMORIAL_DUNGEON_STATE_READY;
          c.Label(ready ? "Ready to enter" : "In progress");
          auto time = ready ? g_session.memorialExpirationTime : g_session.memorialCreationTime;
          if (time) {
            char buffer[48];
            if (const auto* local = _localtime32(&time); local && std::strftime(buffer, sizeof(buffer), "%Y-%m-%d %H:%M", local))
              c.Label(std::string(ready ? "Enter by " : "Started ") + buffer);
          }
          if (ready && g_session.partyLeader && static_cast<UIMemorialDunWnd&>(w).m_partyButton)
            c.Button("Destroy dungeon", Command(ID_DELETE));
        }
        c.Button("Hide", Command(ID_CLOSE)); break;
      }
      case WID_REPLAYCONTROLWND: {
        auto& replay = static_cast<UIReplayControlWnd&>(w);
        for (auto* text : replay.m_texts) if (text && !text->text.empty()) c.Label(ToUtf8(text->text.c_str()));
        c.BeginRow();
        c.Button("Slower", Command(ID_DECREASE_REPLAY_SPEED));
        c.Button(replay.m_paused ? "Pause" : "Resume", Command(replay.m_paused ? ID_PAUSE_REPLAY : ID_RESUME_REPLAY));
        c.Button("Faster", Command(ID_INCREASE_REPLAY_SPEED));
        c.Button("Restart", Command(ID_RESTART_REPLAY)); c.Button("Exit", Command(ID_EXIT_REPLAY)); c.EndRow();
        break;
      }
      }
    }
  };
}

namespace cui {
#define PROMPT(Name, Key, Id, Title, Width) std::unique_ptr<Window> Make##Name() { return std::make_unique<Prompt>(Id, Key, Title, Width); }
  PROMPT(MessagePrompt, "messageprompt", kModalId, "Message", 390)
  PROMPT(AutoReturn, "autoreturn", kAutoReturnId, "Return", 360)
  PROMPT(NoticeConfirm, "noticeconfirm", WID_NOTICECONFIRMWND, "Notice", 390)
  PROMPT(Notices, "notices", WID_NOTICEWND, "Notices", 610)
  PROMPT(DailyTip, "dailytip", WID_TIPOFTHEDAYWND, "Tip of the day", 390)
  PROMPT(LevelNotice, "levelnotice", WID_NOTIFYLEVELUPWND, "", 176)
  PROMPT(JobNotice, "jobnotice", WID_NOTIFYJOBLEVELUPWND, "", 205)
  PROMPT(QuestNotice, "questnotice", WID_NOTIFYQUESTWND, "", 150)
  PROMPT(LootNotice, "lootnotice", WID_NOTIFYITEMOBTAINWND, "", 310)
  PROMPT(StarPlace, "starplace", WID_STARPLACEACCEPTWND, "Confirm", 370)
  PROMPT(BindEquipment, "bindequipment", WID_YOURITEMWND, "Equip item", 370)
  PROMPT(QueueStandby, "queuestandby", WID_ENTRYQUEUESTANDBYWND, "Battleground queue", 370)
  PROMPT(QueueRequest, "queuerequest", WID_ENTRYQUEUEREQUESTWND, "Battleground ready", 370)
  PROMPT(QueueHelp, "queuehelp", WID_ENTRYQUEUEHELPWND, "Battleground help", 440)
  PROMPT(SpellChoice, "spellchoice", WID_SPELLLISTWND, "Choose a spell", 330)
  PROMPT(PetEggs, "peteggs", WID_PETEGGLISTWND, "Choose a pet egg", 330)
  PROMPT(Rebirth, "rebirth", WID_REBIRTHWND, "Defeated", 245)
  PROMPT(CashLaunch, "cashlaunch", WID_NCASH_CALLWND, "", 125)
  PROMPT(RouletteLaunch, "roulettelaunch", WID_OPENROULLETTEWND, "", 125)
  PROMPT(Memorial, "memorial", WID_MEMORIALDUNWND, "Memorial dungeon", 360)
  PROMPT(ReplayPanel, "replaypanel", WID_REPLAYCONTROLWND, "Replay", 360)
#undef PROMPT
}
