// RODEX: inbox, letter, draft and the new-mail notice. Every action is the native button's message, so the
// inbox's own confirmations, spam warning, postage checks and server requests still apply.
#include "Controls.h"
#include "Client/Mode/CGameMode.h"
#include "Client/Mode/ModeDragState.h"
#include "Client/Mode/ModeMgr.h"
#include "Client/Session/Session.h"
#include "Contents/Rodex/RodexMailStore.h"
#include "UI/Buttons/UIBasicButton.h"
#include "UI/Buttons/UIBitmapButton.h"
#include "UI/Buttons/UIBmpRadioBtn.h"
#include "UI/Buttons/UICheckBox.h"
#include "UI/Buttons/UIRadioBtn.h"
#include "UI/Edit/UIEditCtrl_Currency.h"
#include "UI/Rodex/UIOpenMailBoxWnd.h"
#include "UI/Rodex/UIRodexComposeWnd.h"
#include "UI/Rodex/UIRodexContentsWnd.h"
#include "UI/Rodex/UIRodexInboxWnd.h"
#include "UI/Text/UIStaticText.h"
#include "UI/Window/UIEnums.h"
#include "UI/Window/UIWindowMgr.h"
#include "UI/Window/WindowId.h"
#include <ctime>

namespace {
  using namespace cui;
  constexpr int kPage = 6;

  std::string Money(long long amount) {
    auto s = std::to_string(amount);
    for (int i = static_cast<int>(s.size()) - 3; i > 0; i -= 3) s.insert(i, ",");
    return s + " z";
  }

  long long Postage(long long amount) {
    return g_session.CountSelectionItems() * 2500LL + amount * 2 / 100;
  }

  const std::vector<RodexMailEntry>& Rows(const UIRodexInboxWnd& w) {
    if (w.searchActive) return w.searchResults;
    switch (g_rodexMailStore->inboxType) {
    case MAIL_INBOX_ACCOUNT: return w.mails1;
    case MAIL_INBOX_RETURNED: return w.mails2;
    default: return w.mails0;
    }
  }

  const RodexMail* Find(int type, std::int64_t id) {
    auto* mails = RodexMailsOfType(type);
    if (!mails) return nullptr;
    auto it = mails->find(id);
    return it == mails->end() ? nullptr : &it->second;
  }

  std::string Days(int expires) {
    const auto left = expires - _time32(nullptr);
    return left <= 0 ? "expired" : left >= 86400 ? std::to_string(left / 86400) + "d left" : std::to_string(left / 3600) + "h left";
  }

  class Inbox final : public ControlsWindow {
  public:
    Inbox() : ControlsWindow(WID_RODEXINBOXWND, "mail", "Mail", 500) {}
    std::uint64_t Stamp(UIWindow& window) const override {
      auto& w = static_cast<UIRodexInboxWnd&>(window);
      Hash h;
      h.Add(g_rodexMailStore->isPageComplete); h.Add(g_rodexMailStore->inboxType); h.Add(w.searchActive);
      h.Add(w.page); h.Add(g_rodexMailStore->unreadCount); h.Add(w.searchModeButtons[1]->geometry.state);
      h.Add(w.receiveButton->geometry.id); h.Add(w.refreshButton->Disabled());
      const auto& rows = Rows(w);
      h.Add(rows.size());
      for (int i = 0; i < kPage; ++i) {
        const auto pos = std::size_t(w.page * kPage + i);
        if (pos >= rows.size()) break;
        h.Add(rows[pos].second); h.Add(w.checks[i]->geometry.state);
        if (auto* m = Find(rows[pos].first, rows[pos].second)) { h.Add(m->isRead); h.Add(m->type); h.Add(m->expiresAt / 3600); }
      }
      return h.value;
    }
    void Build(Controls& c, UIWindow& window) override {
      auto& w = static_cast<UIRodexInboxWnd&>(window);
      auto& store = *g_rodexMailStore;
      c.BeginRow();
      const char* names[] = {"Personal", "Account", "Returned", "Search"};
      UIBmpRadioBtn* UIRodexInboxWnd::*tabs[] = {&UIRodexInboxWnd::mailTab, &UIRodexInboxWnd::accountTab, &UIRodexInboxWnd::returnTab, &UIRodexInboxWnd::searchTab};
      for (int i = 0; i < 4; ++i) {
        const bool on = i == 3 ? w.searchActive != 0 : !w.searchActive && store.inboxType == i;
        c.Tab(names[i], on, [member = tabs[i]](UIWindow& win) {
          auto& box = static_cast<UIRodexInboxWnd&>(win);
          box.SendMsg(box.*member, UM_COMMAND, ID_RADIOBTN, 0, 0, 0);
        });
      }
      c.EndRow();
      if (!store.isPageComplete) {
        c.Label("Loading your mail\xE2\x80\xA6");
        c.Button("Close", Command(ID_CLOSE));
        return;
      }
      c.BeginRow();
      c.Field("query", "", ToUtf8(w.searchEdit->text.c_str()), w.searchEdit->maximum, FieldType::Text, [this](UIWindow& win) { Search(win); });
      c.Check("By sender", w.searchModeButtons[1]->geometry.state == 1, [](UIWindow& win) {
        auto& box = static_cast<UIRodexInboxWnd&>(win);
        box.SendMsg(box.searchModeButtons[box.searchModeButtons[1]->geometry.state != 1], UM_COMMAND, ID_RADIOBTN, ID_SEARCH, 0, 0);
      });
      c.Button("Search", [this](UIWindow& win) { Search(win); });
      c.EndRow();
      const auto& rows = Rows(w);
      // Mail-client list: a selection box, then the unread dot, sender, subject and age on one aligned row,
      // attachments as text tags. Double click (or Open) reads the letter in the reading pane window.
      c.BeginList();
      bool any = false;
      for (int i = 0; i < kPage; ++i) {
        const auto pos = std::size_t(w.page * kPage + i);
        if (pos >= rows.size()) break;
        const auto [type, id] = rows[pos];
        const auto* m = Find(type, id);
        if (!m) continue;
        any = true;
        c.BeginRow();
        c.Check("", w.checks[i]->geometry.state != 0, [i](UIWindow& win) {
          auto* check = static_cast<UIRodexInboxWnd&>(win).checks[i];
          check->SetChecked(check->geometry.state ? CHECKBOX_UNCHECKED : CHECKBOX_CHECKED);
        });
        c.Rich(std::string("<span class='mail-dot") + (m->isRead ? " read" : "") + "'></span><span class='mail-from'>" +
               RichText(m->sender.c_str()) + "</span><span class='mail-subject" + (m->isRead ? "" : " unread") + "'>" +
               RichText(m->title.c_str()) + "</span>" + ((m->type & MAIL_TYPE_ITEM) ? "<span class='mail-tag'>Items</span>" : "") +
               ((m->type & MAIL_TYPE_ZENY) ? "<span class='mail-tag'>Zeny</span>" : "") + "<span class='mail-date'>" + Days(m->expiresAt) + "</span>");
        c.Button("Open", [id = id](UIWindow& win) { win.SendMsg(nullptr, UM_TEXT_LBTN_UP, RODEX_BUTTON_SUBJECT, static_cast<std::intptr_t>(id), 0, 0); });
        c.EndRow();
      }
      c.EndList();
      if (!any) c.Label("No mail here.");
      const int pages = int((rows.size() + kPage - 1) / kPage);
      c.BeginRow();
      c.Button("\xE2\x80\xB9""", Command(ID_PREV_PAGE), w.page > 0);
      c.Label(std::to_string(pages ? w.page + 1 : 0) + " / " + std::to_string(pages));
      c.Button("\xE2\x80\xBA""", Command(ID_NEXT_PAGE), w.page + 1 < pages);
      c.EndRow();
      const bool selected = w.receiveButton->geometry.id == ID_DELETE;
      c.BeginRow();
      // The native ids are swapped: receiveButton deletes and deleteButton claims (see Mail.cpp in GameControl).
      c.Button(selected ? "Delete selected" : "Delete all read", Command(w.receiveButton->geometry.id));
      c.Button(selected ? "Claim selected" : "Claim all", Command(w.deleteButton->geometry.id));
      c.EndRow();
      c.BeginActions();
      c.Button("Refresh", Command(ID_REFRESH), !w.refreshButton->Disabled());
      c.Gap();
      c.Button("Close", Command(ID_CLOSE));
      c.Primary("Write mail", Command(ID_SEND_MAIL));
      c.EndActions();
    }
  private:
    void Search(UIWindow& win) {
      auto& box = static_cast<UIRodexInboxWnd&>(win);
      box.searchEdit->SetText(FromUtf8(Value("query")).c_str());
      box.SendMsg(box.searchButton, UM_COMMAND, ID_SEARCH, 0, 0, 0);
    }
  };

  class Letter final : public ControlsWindow {
  public:
    Letter() : ControlsWindow(WID_RODEXCONTENTSWND, "mailletter", "Letter", 380) {}
    std::uint64_t Stamp(UIWindow& window) const override {
      auto& w = static_cast<UIRodexContentsWnd&>(window);
      Hash h; h.Add(g_rodexMailStore->currentMailId); h.Add(w.m_items.size()); h.Add(std::uint64_t(w.m_zeny));
      h.Add(w.m_itemButton && w.m_itemButton->Disabled()); h.Add(w.m_zenyButton && w.m_zenyButton->Disabled());
      return h.value;
    }
    void Build(Controls& c, UIWindow& window) override {
      auto& w = static_cast<UIRodexContentsWnd&>(window);
      const auto* m = Find(g_rodexMailStore->inboxType, g_rodexMailStore->currentMailId);
      // Reading pane header: subject large, sender and expiry muted, then the body.
      // Native m_title is the reply address, while m_sender holds the subject line.
      c.Rich("<div class='mail-head'><div style='font-size: 16dp; font-weight: bold;'>" + RichText(w.m_sender.c_str()) +
             "</div><div class='cui-muted'>From " + RichText(w.m_title.c_str()) + (m ? " &#183; " + Days(m->expiresAt) : std::string()) + "</div></div>");
      c.Rich(RichText(m ? m->body.c_str() : w.m_contents->text.c_str()));
      if (!w.m_items.empty()) {
        c.Raw("<div class='mail-parcel'>");
        for (const auto& item : w.m_items) {
          c.BeginRow();
          c.Item(item, {}, 0, -1, [item](UIWindow&) { DescribeItem(item); });
          c.Label(ItemTitle(item));
          c.EndRow();
        }
        if (w.m_itemButton) c.Primary("Take items", Command(ID_BUTTON1), !w.m_itemButton->Disabled());
        c.Raw("</div>");
      }
      if (w.m_zeny > 0 && w.m_zenyButton) c.Primary("Take " + Money(w.m_zeny), Command(ID_BUTTON2), !w.m_zenyButton->Disabled());
      c.BeginActions();
      if (w.m_adminButton) c.Button("Reply", Command(ID_SEND_MAIL), !w.m_adminButton->Disabled());
      if (g_rodexMailStore->inboxType == MAIL_INBOX_NORMAL && m && m->isKnownSender == 0) c.Button("Return to sender", Command(ID_REPORT_RODEX));
      c.Danger("Delete", Command(ID_DELETE), w.m_confirmButton && !w.m_confirmButton->Disabled());
      c.Button("Close", Command(ID_CLOSE));
      c.EndActions();
    }
  };

  class Draft final : public ControlsWindow {
    // Preserve local edits on attachment refresh, but also reflect native changes made by GameControl.
    std::string lastTitle, lastBody;
    long long lastZeny = -1, lastTotal = -1;
    unsigned draftId = 0;
    void Copy(UIRodexComposeWnd& w) {
      if (!w.m_recipientId) w.m_recipientEdit->SetText(FromUtf8(Value("to")).c_str());
      w.m_titleEdit->SetText(FromUtf8(Value("title")).c_str());
      // Item and tip links live in the native edit; keep its text while it has them.
      if (w.m_contents->links.empty()) w.m_contents->SetText(FromUtf8(Value("body")).c_str());
      w.m_zeny->SetText(FromUtf8(Value("zeny")).c_str());
    }
  public:
    Draft() : ControlsWindow(WID_RODEXCOMPOSEWND, "mailcompose", "Write mail", 420) {}
    void Update(Rml::DataModelHandle model) override {
      auto& w = *static_cast<UIRodexComposeWnd*>(Lookup(Id()));
      ControlsWindow::Update(model);
      auto* doc = FindDocument(Key());
      if (!doc) return;
      const bool fresh = draftId != w.Uid();
      draftId = w.Uid();
      auto sync = [&](const char* id, const char* text, std::string& previous) {
        if (!fresh && previous == text) return;
        previous = text;
        if (auto* field = rmlui_dynamic_cast<Rml::ElementFormControl*>(doc->GetElementById(id)))
          field->SetValue(ToUtf8(text));
      };
      sync("title", w.m_titleEdit->Text(), lastTitle);
      if (w.m_contents->links.empty()) sync("body", w.m_contents->Text(), lastBody);
      const auto native = w.GetZeny();
      if (fresh || lastZeny != native) {
        lastZeny = native;
        if (auto* field = rmlui_dynamic_cast<Rml::ElementFormControl*>(doc->GetElementById("zeny"))) field->SetValue(std::to_string(native));
      }
      const auto amount = _atoi64(Value("zeny").c_str());
      const auto fee = Postage(amount);
      const auto total = amount + fee;
      if (total == lastTotal) return;
      lastTotal = total;
      if (auto* label = doc->GetElementById("mail-cost")) {
        label->SetInnerRML("Postage: " + Money(fee) + " &#183; Total: " + Money(total) +
          (total > g_session.m_zeny ? "<br/>Not enough zeny" : ""));
        label->SetClass("insufficient", total > g_session.m_zeny);
      }
    }
    bool DropPosition(int& x, int& y) const override { x = 30; y = 290; return true; }
    std::uint64_t Stamp(UIWindow& window) const override {
      auto& w = static_cast<UIRodexComposeWnd&>(window);
      Hash h; h.Add(w.m_recipientId); h.Add(w.m_items.size()); h.Add(std::uint64_t(g_session.m_zeny));
      for (const auto& item : w.m_items) { h.Add(item.itemIndex); h.Add(item.quantity); }
      h.Add(w.m_contents->links.size());
      return h.value;
    }
    void Build(Controls& c, UIWindow& window) override {
      auto& w = static_cast<UIRodexComposeWnd&>(window);
      lastTotal = -1;
      auto send = [this](UIWindow& win) {
        auto& d = static_cast<UIRodexComposeWnd&>(win);
        Copy(d);
        // The native button validates against a cache normally populated by Paint.
        d.m_tax = Postage(d.GetZeny());
        d.SendMsg(nullptr, UM_COMMAND, ID_SEND, 0, 0, 0);
      };
      if (w.m_recipientId) {
        c.Label("To " + ToUtf8(w.m_confirmedRecipientEdit->Text()) + "  \xC2\xB7""  " + ToUtf8(w.m_recipientLevelText->GetText().c_str()) + " " +
                ToUtf8(w.m_recipientJobText->GetText().c_str()));
      } else {
        c.Label("Recipient");
        c.BeginRow();
        c.Field("to", "", ToUtf8(w.m_recipientEdit->Text()), 23, FieldType::Text, [this](UIWindow& win) {
          auto& d = static_cast<UIRodexComposeWnd&>(win); Copy(d); d.SendMsg(nullptr, UM_COMMAND, ID_CHECK, 0, 0, 0);
        });
        c.Button("Check", [this](UIWindow& win) { auto& d = static_cast<UIRodexComposeWnd&>(win); Copy(d); d.SendMsg(nullptr, UM_COMMAND, ID_CHECK, 0, 0, 0); });
        c.EndRow();
      }
      c.Field("title", "Subject (4\xE2\x80\x93""50 bytes)", ToUtf8(w.m_titleEdit->Text()), 50);
      if (w.m_contents->links.empty()) c.Field("body", "Message", ToUtf8(w.m_contents->Text()), 1000, FieldType::Multiline);
      else c.Rich(RichText(w.m_contents->Text()));
      c.Raw("<div class='mail-parcel'>");
      c.Label("Attachments  " + std::to_string(w.m_items.size()) + "/5   \xC2\xB7  Drag items from Inventory");
      c.BeginRow();
      for (const auto& item : w.m_items) {
        c.Item(item, {}, DRAG_RODEX_COMPOSE, -1, [item](UIWindow&) { DescribeItem(item); });
      }
      for (size_t i = w.m_items.size(); i < 5; ++i) c.Raw("<div class='cui-slot mail-empty'/>");
      c.EndRow();
      c.Raw("</div>");
      c.Label("Zeny to send   \xC2\xB7  Available: " + Money(g_session.m_zeny));
      c.Field("zeny", "", std::to_string(w.GetZeny()), w.m_zeny->maximum, FieldType::Number);
      c.Raw("<div id='mail-cost'/>");
      c.BeginActions(); c.Button("Cancel", Command(ID_CLOSE)); c.Primary("Send mail", send, w.m_recipientId != 0); c.EndActions();
    }
  };

  class Notice final : public ControlsWindow {
  public:
    Notice() : ControlsWindow(WID_OPENMAILBOXWND, "mailnotice", "New mail", 160) {}
    std::uint64_t Stamp(UIWindow&) const override { return g_rodexMailStore->unreadCount; }
    void Build(Controls& c, UIWindow&) override {
      const auto unread = g_rodexMailStore->unreadCount;
      c.Button(unread ? std::to_string(unread) + " unread" : "Mail", Command(ID_STATUS), true, "?icon/sel_bell");
    }
  };
}

std::unique_ptr<cui::Window> cui::MakeMailInbox() { return std::make_unique<Inbox>(); }
std::unique_ptr<cui::Window> cui::MakeMailLetter() { return std::make_unique<Letter>(); }
std::unique_ptr<cui::Window> cui::MakeMailCompose() { return std::make_unique<Draft>(); }
std::unique_ptr<cui::Window> cui::MakeMailNotice() { return std::make_unique<Notice>(); }

// Inbox rows read like a mail client: unread dot, sender column, subject (bold while unread), tags, age at the right.
std::string cui::MailInboxSheet() {
  return R"(
.cui-mail .cc-list .cc-row { flex-wrap: nowrap; margin: 0; padding: 2dp 4dp; border-bottom: 1dp #BORDER; }
.cui-mail .cc-list .cc-row:hover { background-color: #ACCENT11; }
.cui-mail .cc-list .cc-check { margin: 0; padding: 3dp 2dp; }
.cui-mail .cc-list .cc-check-text { display: none; }
.cui-mail .cc-list .cc-label { display: flex; align-items: center; margin: 0 4dp; white-space: nowrap; }
.cui-mail .mail-dot { display: block; flex: 0 0 8dp; width: 8dp; height: 8dp; margin-right: 6dp; border-radius: 4dp; background-color: #ACCENT; }
.cui-mail .mail-dot.read { background-color: transparent; }
.cui-mail .mail-from { flex: 0 0 96dp; width: 96dp; overflow: hidden; text-overflow: ellipsis; color: #MUTED; }
.cui-mail .mail-subject { flex: 1 1 0dp; min-width: 0; overflow: hidden; text-overflow: ellipsis; }
.cui-mail .mail-subject.unread { font-weight: bold; color: #TEXT; }
.cui-mail .mail-tag { flex: 0 0 auto; margin-left: 4dp; padding: 0 5dp; font-size: 11dp; line-height: 16dp; border-radius: 8dp; background-color: #ACCENT33; }
.cui-mail .mail-date { flex: 0 0 52dp; width: 52dp; text-align: right; font-size: 11dp; color: #MUTED; }
.cui-mail .cc-list .cc-button { min-height: 26dp; padding: 3dp 8dp; margin: 0; }
.cui-mailletter .mail-head { border-bottom: 1dp #BORDER; padding-bottom: 6dp; }
.cui-mail .cc-row .cc-field, .cui-mailcompose .cc-row .cc-field { flex:1 1 0dp; width:auto; min-width:0; margin-right:6dp; }
.cui-mailcompose textarea.cc-field { height:130dp; line-height:19dp; white-space:pre-wrap; overflow-y:auto; }
.mail-parcel { background-color:#ACCENT11; border-radius:6dp; padding:6dp 10dp; margin:6dp 0 10dp; }
.mail-parcel .cui-slot { margin-right:8dp; }
.mail-empty { background-color:#TRACK; border:1dp #BORDER; box-sizing:border-box; }
#mail-cost { font-weight:bold; text-align:right; line-height:20dp; }
#mail-cost.insufficient { color:#EA7467; }
)";
}
