#include "ActionArgs.h"

#include "Contents/Tables/ForbiddenWords.h"
#include "Contents/Tables/TipBoxTitles.h"
#include "UI/Window/WindowId.h"
#include "UI/Window/UIEnums.h"
#include "UI/Buttons/UIBitmapButton.h"
#include "UI/Buttons/UIBmpRadioBtn.h"
#include "UI/Buttons/UICheckBox.h"
#include "UI/Buttons/UIRadioBtn.h"
#include "UI/Buttons/UIRadioButton.h"
#include "UI/Edit/UIEditCtrl_Currency.h"
#include "UI/Edit/UIItemTagCtrl.h"
#include "UI/GameSettings/GameSettingsUI.h"
#include "UI/Navigation/NavigationLink.h"
#include "UI/Rodex/UIRodexComposeWnd.h"
#include "UI/Rodex/UIRodexContentsWnd.h"
#include "UI/Rodex/UIRodexInboxWnd.h"
#include "UI/Text/UIStaticText.h"
#include "UI/Window/UIWindowMgr.h"

namespace gamecontrol {
namespace {
  constexpr int kPageSize = 6;

  void NoModal() {
    if (g_windowMgr.Top()) throw runtime_error("Dismiss the modal dialog first.");
  }

  void Confirm(const Json& args) {
    if (!Bool(args, "confirm", false)) throw invalid_argument("Explicit confirmation is required.");
  }

  RodexMailStore& Store() {
    if (!g_rodexMailStore || !g_rodexMailStore->m_isValid) throw runtime_error("RODEX is unavailable.");
    return *g_rodexMailStore;
  }

  bool Ready(const UIRodexInboxWnd& box) {
    return Store().isPageComplete && !box.refreshButton->Disabled();
  }

  UIRodexInboxWnd& Inbox(bool closing = false) {
    NoModal();
    auto* box = g_windowMgr.rodexInboxWnd;
    if (!box) throw runtime_error("Open RODEX first.");
    if (g_windowMgr.rodexComposeWnd || g_windowMgr.rodexContentsWnd) throw runtime_error("Close the draft or letter first.");
    if (!closing && !Ready(*box)) throw runtime_error("Wait for RODEX to finish loading.");
    return *box;
  }

  UIRodexComposeWnd& Draft() {
    NoModal();
    if (!g_windowMgr.rodexComposeWnd) throw runtime_error("No open RODEX draft.");
    return *g_windowMgr.rodexComposeWnd;
  }

  UIRodexContentsWnd& Reader() {
    NoModal();
    if (!g_windowMgr.rodexContentsWnd || g_windowMgr.rodexComposeWnd) throw runtime_error("Open a letter and close any draft first.");
    return *g_windowMgr.rodexContentsWnd;
  }

  const std::vector<RodexMailEntry>& Rows(const UIRodexInboxWnd& box) {
    if (box.searchActive) return box.searchResults;
    switch (Store().inboxType) {
    case MAIL_INBOX_NORMAL: return box.mails0;
    case MAIL_INBOX_ACCOUNT: return box.mails1;
    case MAIL_INBOX_RETURNED: return box.mails2;
    default: throw runtime_error("Unknown RODEX inbox.");
    }
  }

  const RodexMail* Lookup(int type, long long id) {
    const auto* mails = RodexMailsOfType(type);
    if (!mails) return nullptr;
    const auto it = mails->find(id);
    return it == mails->end() ? nullptr : &it->second;
  }

  bool Live(const RodexMail* mail) {
    return mail && !mail->isReturned && mail->expiresAt > _time32(nullptr);
  }

  int VisibleRow(const UIRodexInboxWnd& box, int type, int id) {
    const auto& rows = Rows(box);
    for (int i = 0; i < kPageSize; ++i) {
      const auto pos = static_cast<std::size_t>(box.page * kPageSize + i);
      if (pos >= rows.size()) break;
      if (rows[pos].first == type && rows[pos].second == id && Live(Lookup(type, id))) return i;
    }
    throw runtime_error("Letter is not available on the current RODEX page.");
  }

  const RodexMail& Letter(int type, int id) {
    if (g_windowMgr.rodexContentsWnd) {
      Reader();
      if (Store().currentMailId != id || Store().inboxType != type || !Live(Lookup(type, id)))
        throw runtime_error("Not the open RODEX letter.");
    } else {
      VisibleRow(Inbox(), type, id);
    }
    return *Lookup(type, id);
  }

  Json Attachments(const std::list<ITEM_INFO>& items) {
    Json list(jsoncons::json_array_arg);
    for (const auto& item : items) {
      Json options(jsoncons::json_array_arg);
      for (int i = 0; i < item.optionCount && i < 5; ++i) {
        const auto& opt = item.options[i];
        options.push_back(Json(jsoncons::json_object_arg, {{"id", opt.id}, {"value", opt.value}, {"parameter", opt.parameter}}));
      }
      Json entry = ItemJson(item);
      entry.insert_or_assign("slot", list.size());
      entry.insert_or_assign("grade", item.grade);
      entry.insert_or_assign("options", std::move(options));
      list.push_back(std::move(entry));
    }
    return list;
  }

  Json Header(int type, long long id, const RodexMail& mail) {
    return Json(jsoncons::json_object_arg, {{"type", type}, {"id", id}, {"sender", Utf8(mail.sender.c_str())},
      {"title", Utf8(mail.title.c_str())}, {"read", mail.isRead != 0}, {"has_items", (mail.type & MAIL_TYPE_ITEM) != 0},
      {"has_zeny", (mail.type & MAIL_TYPE_ZENY) != 0}, {"npc", (mail.type & MAIL_TYPE_NPC) != 0},
      {"known_sender", mail.isKnownSender > 0}, {"expires_at", mail.expiresAt}, {"available", Live(&mail)}});
  }

  long long Fee(long long zeny) {
    // UIRodexComposeWnd::Paint caches this only when redrawn.
    return g_session.CountSelectionItems() * 2500 + zeny * 2 / 100;
  }

  const ITEM_INFO& Inventory(int index) {
    for (const auto& item : g_session.m_inventoryItems) {
      if (item.itemIndex == index && item.quantity > 0) return item;
    }
    throw runtime_error("No inventory item at this index.");
  }

  void CanTransfer(CGameMode& game) {
    if (game.IsMenuWindowOpen()) throw runtime_error("Close the item modification window first.");
  }

  Json Claim(CGameMode& game, bool items) {
    auto& wnd = Reader();
    CanTransfer(game);
    const auto& store = Store();
    const auto* mail = Lookup(store.inboxType, store.currentMailId);
    auto* button = items ? wnd.m_itemButton : wnd.m_zenyButton;
    if (!Live(mail) || !(mail->type & (items ? MAIL_TYPE_ITEM : MAIL_TYPE_ZENY)) || !button || button->Disabled() ||
        (items ? wnd.m_items.empty() : wnd.m_zeny <= 0)) throw runtime_error("Attachment unavailable or already requested.");
    wnd.SendMsg(button, UM_COMMAND, items ? ID_BUTTON1 : ID_BUTTON2, 0, 0, 0);
    return Ok();
  }

  // Use the entry points after the inbox's blocking confirmation. Its button constants are reversed:
  // RODEX_BUTTON_RECEIVE_ALL deletes mail, while RODEX_BUTTON_DELETE_ALL claims attachments.
  Json Batch(CGameMode& game, const Json& args, bool claim, bool selected) {
    Confirm(args);
    auto& box = Inbox();
    if (claim) CanTransfer(game);
    const auto& rows = Rows(box);
    int requested = 0, skipped = 0;
    auto request = [&](int type, long long id) {
      const auto* mail = Lookup(type, id);
      if (!Live(mail) || claim != ((mail->type & (MAIL_TYPE_ITEM | MAIL_TYPE_ZENY)) != 0) ||
          (claim && !selected && mail->isKnownSender <= 0 && (!box.searchActive || type == MAIL_INBOX_NORMAL)) ||
          (!claim && (id <= 0 || id > INT_MAX))) {
        ++skipped;
        return;
      }
      if (claim) box.RequestMailAttachments(type, id);
      else if (!box.RequestMailAction(type, id)) {
        ++skipped;
        return;
      }
      ++requested;
    };
    if (selected) {
      for (int i = 0; i < kPageSize; ++i) {
        const auto* check = box.checks[i];
        if (!check->geometry.visible || !check->geometry.state) continue;
        const auto pos = static_cast<std::size_t>(box.page * kPageSize + i);
        if (pos >= rows.size() || check->m_message != rows[pos].second) throw runtime_error("Selection changed; refresh the inbox.");
      }
      for (int i = 0; i < kPageSize; ++i) {
        auto* check = box.checks[i];
        if (!check->geometry.visible || !check->geometry.state) continue;
        const auto& row = rows[box.page * kPageSize + i];
        request(row.first, row.second);
        check->SetChecked(CHECKBOX_UNCHECKED);
      }
    } else if (box.searchActive) {
      for (const auto& row : rows) request(row.first, row.second);
    } else {
      const auto type = Store().inboxType;
      for (const auto& row : *RodexMailsOfType(type)) request(type, row.first);
    }
    return Json(jsoncons::json_object_arg, {{"requested", requested}, {"skipped", skipped}});
  }
}

Json MailState(CGameMode&, const Json&) {
  const auto& store = Store();
  auto* box = g_windowMgr.rodexInboxWnd;
  Json result(jsoncons::json_object_arg, {{"open", box != nullptr}, {"ready", box && Ready(*box)},
    {"spam_filter", !g_session.m_gameOptionFlag}, {"unread", store.unreadCount}, {"daily_send_count", store.dailySendCount},
    {"personal", store.m_mails0.size()}, {"account", store.m_mails1.size()}, {"returned", store.m_mails2.size()},
    {"letter", Json::null()}, {"draft", Json::null()}});
  if (box) {
    const auto& rows = Rows(*box);
    result.insert_or_assign("tab", box->searchActive ? 3 : store.inboxType);
    result.insert_or_assign("page", box->page);
    result.insert_or_assign("pages", (rows.size() + kPageSize - 1) / kPageSize);
    result.insert_or_assign("query", Utf8(box->searchEdit->text));
    result.insert_or_assign("by_sender", box->searchModeButtons[1]->geometry.state == 1);
    Json page(jsoncons::json_array_arg);
    for (int i = 0; i < kPageSize; ++i) {
      const auto pos = static_cast<std::size_t>(box->page * kPageSize + i);
      if (pos >= rows.size()) break;
      const auto& row = rows[pos];
      if (const auto* mail = Lookup(row.first, row.second)) {
        Json entry = Header(row.first, row.second, *mail);
        entry.insert_or_assign("selected", box->checks[i]->m_message == row.second && box->checks[i]->geometry.state != 0);
        page.push_back(std::move(entry));
      }
    }
    result.insert_or_assign("rows", std::move(page));
  }
  if (auto* wnd = g_windowMgr.rodexContentsWnd) {
    if (const auto* mail = Lookup(store.inboxType, store.currentMailId)) {
      Json letter = Header(store.inboxType, store.currentMailId, *mail);
      letter.insert_or_assign("body", Utf8(mail->body.c_str()));
      letter.insert_or_assign("zeny", wnd->m_zeny);
      letter.insert_or_assign("items", Attachments(wnd->m_items));
      letter.insert_or_assign("can_claim_items", wnd->m_itemButton && !wnd->m_itemButton->Disabled() && !wnd->m_items.empty());
      letter.insert_or_assign("can_claim_zeny", wnd->m_zenyButton && !wnd->m_zenyButton->Disabled() && wnd->m_zeny > 0);
      result.insert_or_assign("letter", std::move(letter));
    }
  }
  if (auto* wnd = g_windowMgr.rodexComposeWnd) {
    const auto zeny = wnd->GetZeny();
    result.insert_or_assign("draft", Json(jsoncons::json_object_arg, {{"recipient", Utf8(wnd->m_recipientEdit->text)},
      {"recipient_id", wnd->m_recipientId}, {"confirmed_recipient", Utf8(wnd->m_confirmedRecipientEdit->text)},
      {"job", Utf8(wnd->m_recipientJobText->GetText())}, {"level", Utf8(wnd->m_recipientLevelText->GetText())},
      {"title", Utf8(wnd->m_titleEdit->text)}, {"body", Utf8(wnd->m_contents->text)}, {"zeny", zeny}, {"fee", Fee(zeny)},
      {"items", Attachments(wnd->m_items)}}));
  }
  return result;
}

Json MailOpen(CGameMode&, const Json&) {
  NoModal();
  Store();
  if (g_windowMgr.rodexInboxWnd) throw runtime_error("RODEX is already open.");
  if (g_windowMgr.LookupWindow(WID_REFININGWND) || g_windowMgr.LookupWindow(WID_GRADEENCHANTWND) ||
      g_windowMgr.LookupWindow(WID_ENCHANTUI) || g_windowMgr.LookupWindow(WID_RUNESYSTEMWND))
    throw runtime_error("Cannot open mail while refining or enchanting.");
  if (!g_windowMgr.EnsureWindow(WID_RODEXINBOXWND)) throw runtime_error("The client refused to open RODEX.");
  return Ok();
}

Json MailClose(CGameMode&, const Json&) {
  Inbox(true).SendMsg(nullptr, UM_COMMAND, ID_CLOSE, 0, 0, 0);
  if (g_windowMgr.rodexInboxWnd) throw runtime_error("Could not close the inbox.");
  return Ok();
}

Json MailRefresh(CGameMode&, const Json&) {
  Inbox().SendMsg(nullptr, UM_COMMAND, ID_REFRESH, 0, 0, 0);
  return Ok();
}

Json MailTab(CGameMode&, const Json& args) {
  auto& box = Inbox();
  UIBmpRadioBtn* tabs[] = {box.mailTab, box.accountTab, box.returnTab, box.searchTab};
  box.SendMsg(tabs[Int(args, "tab", 0, 3)], UM_COMMAND, ID_RADIOBTN, 0, 0, 0);
  return Ok();
}

Json MailNextPage(CGameMode&, const Json&) {
  auto& box = Inbox();
  const int page = box.page;
  box.SendMsg(nullptr, UM_COMMAND, ID_NEXT_PAGE, 0, 0, 0);
  if (box.page == page) throw runtime_error("Already at the last page.");
  return Ok();
}

Json MailPreviousPage(CGameMode&, const Json&) {
  auto& box = Inbox();
  if (!box.page) throw runtime_error("Already at the first page.");
  box.SendMsg(nullptr, UM_COMMAND, ID_PREV_PAGE, 0, 0, 0);
  return Ok();
}

Json MailSearch(CGameMode&, const Json& args) {
  auto& box = Inbox();
  const auto query = Text(args, "query", 16);
  const bool sender = Bool(args, "by_sender", false);
  box.searchEdit->SetText(query.c_str());
  box.SendMsg(box.searchModeButtons[sender], UM_COMMAND, ID_RADIOBTN, ID_SEARCH, 0, 0);
  box.SendMsg(box.searchButton, UM_COMMAND, ID_SEARCH, 0, 0, 0);
  return Json(jsoncons::json_object_arg, {{"matches", box.searchResults.size()}});
}

Json MailSelect(CGameMode&, const Json& args) {
  auto& box = Inbox();
  const int id = Int(args, "id", 1);
  auto* check = box.checks[VisibleRow(box, Int(args, "type", 0, 2), id)];
  if (!check->geometry.visible || check->m_message != id || check->m_disabled) throw runtime_error("Wait for the row to be drawn.");
  if (!Has(args, "selected")) throw invalid_argument("Specify selected.");
  check->SetChecked(Bool(args, "selected", false) ? CHECKBOX_CHECKED : CHECKBOX_UNCHECKED);
  return Ok();
}

Json MailRead(CGameMode& game, const Json& args) {
  auto& box = Inbox();
  const int id = Int(args, "id", 1), type = Int(args, "type", 0, 2);
  VisibleRow(box, type, id);
  if (type == MAIL_INBOX_NORMAL && Lookup(type, id)->isKnownSender == 0 && !Bool(args, "accept_unknown", false))
    throw invalid_argument("This sender is unknown. Set accept_unknown to true to read this letter.");
  // Use the search entry's real inbox, not the tab that was active before searching.
  game.SendMsg(MM_OPEN_MAIL, id, type, 0, 0);
  return Ok();
}

Json MailCloseLetter(CGameMode&, const Json&) {
  Reader().SendMsg(nullptr, UM_COMMAND, ID_CLOSE, 0, 0, 0);
  if (g_windowMgr.rodexContentsWnd) throw runtime_error("Could not close the letter.");
  return Ok();
}

Json MailReturn(CGameMode&, const Json& args) {
  Confirm(args);
  const int id = Int(args, "id", 1);
  const auto& mail = Letter(MAIL_INBOX_NORMAL, id);
  if (mail.isKnownSender != 0 || (mail.type & MAIL_TYPE_NPC)) throw runtime_error("This letter cannot be returned.");
  if (auto* wnd = g_windowMgr.rodexContentsWnd) wnd->SendMsg(nullptr, UM_COMMAND, ID_REPORT_RODEX, 0, 0, 0);
  else {
    if (Store().inboxType != MAIL_INBOX_NORMAL) throw runtime_error("Switch to personal mail first.");
    Inbox().SendMsg(nullptr, UM_COMMAND, ID_REPORT_RODEX, id, 0, 0);
  }
  return Ok();
}

Json MailClaimItems(CGameMode& game, const Json&) { return Claim(game, true); }
Json MailClaimZeny(CGameMode& game, const Json&) { return Claim(game, false); }
Json MailClaimSelected(CGameMode& game, const Json& args) { return Batch(game, args, true, true); }
Json MailClaimAll(CGameMode& game, const Json& args) { return Batch(game, args, true, false); }
Json MailDeleteSelected(CGameMode& game, const Json& args) { return Batch(game, args, false, true); }
Json MailDeleteAll(CGameMode& game, const Json& args) { return Batch(game, args, false, false); }

Json MailInspectItem(CGameMode&, const Json& args) {
  auto& items = g_windowMgr.rodexComposeWnd ? Draft().m_items : Reader().m_items;
  const int slot = Int(args, "slot", 0, 4);
  if (static_cast<std::size_t>(slot) >= items.size()) throw invalid_argument("No attachment at that slot.");
  auto it = items.begin();
  std::advance(it, slot);
  // An item already displayed toggles the description off, as on inventory right-click.
  for (int i = 0; i < 2; ++i) {
    auto* window = g_windowMgr.EnsureWindow(WID_ITEMCOLLECTIONWND);
    if (!window) break;
    window->SendMsg(nullptr, UM_ITEMEXPLANATION, reinterpret_cast<std::intptr_t>(&*it), 0, 0, 0);
    if (g_windowMgr.itemCollectionWnd) return Ok();
  }
  throw runtime_error("The client did not open the item description.");
}

Json MailDelete(CGameMode&, const Json& args) {
  Confirm(args);
  const int id = Int(args, "id", 1), type = Int(args, "type", 0, 2);
  Letter(type, id);
  if (!g_windowMgr.rodexInboxWnd || !g_windowMgr.rodexInboxWnd->RequestMailAction(type, id))
    throw runtime_error("Cannot delete this letter; claim attachments first.");
  return Ok();
}

Json MailCompose(CGameMode&, const Json&) {
  auto& box = Inbox();
  if (g_windowMgr.HasNavigationBlocker()) throw runtime_error("Close the conflicting window before composing mail.");
  box.SendMsg(box.writeButton, UM_COMMAND, ID_SEND_MAIL, 0, 0, 0);
  return Ok();
}

Json MailReply(CGameMode& game, const Json& args) {
  const auto& mail = Letter(MAIL_INBOX_NORMAL, Int(args, "id", 1));
  if ((mail.type & MAIL_TYPE_NPC) || mail.sender.empty() || mail.sender.size() >= 24 ||
      GetNavigationLinkParser()->RemoveLineBreakTag(mail.title).first) throw runtime_error("Cannot reply to this letter.");
  game.SendMsg(MM_OPEN_WRITE_RODEX, reinterpret_cast<int>(mail.sender.c_str()), 0, 0, 0);
  return Ok();
}

Json MailRecipient(CGameMode&, const Json& args) {
  auto& wnd = Draft();
  if (wnd.m_recipientId) throw runtime_error("Recipient is already confirmed; cancel to change it.");
  const auto name = Text(args, "name", 23);
  if (GetNavigationLinkParser()->HasLink(name) || name.find_first_of("\r\n") != name.npos) throw invalid_argument("Invalid recipient name.");
  wnd.m_recipientEdit->SetText(name.c_str());
  wnd.SendMsg(nullptr, UM_COMMAND, ID_CHECK, 0, 0, 0);
  return Ok();
}

Json MailEdit(CGameMode&, const Json& args) {
  auto& wnd = Draft();
  const bool title = Has(args, "title"), body = Has(args, "body"), zeny = Has(args, "zeny");
  if (!title && !body && !zeny) throw invalid_argument("Specify title, body or zeny.");
  std::string subject, text;
  if (title) {
    subject = Text(args, "title", 50);
    if (subject.size() < 4 || subject.find_first_of("\r\n") != subject.npos) throw invalid_argument("Use a single-line title of 4 to 50 bytes.");
  }
  if (body) {
    if (!args.at("body").is_string() || !args.at("body").as_string_view().empty()) text = Text(args, "body", 1000);
    if (GetNavigationLinkParser()->HasLink(text))
      throw invalid_argument("Use plain text and add links separately.");
    if (!wnd.m_contents->links.empty() || (wnd.m_tagCtrl && !wnd.m_tagCtrl->tags.empty()))
      throw runtime_error("Cannot replace linked text; edit plain text before adding links.");
  }
  const int amount = zeny ? Int(args, "zeny", 0, g_session.m_zeny) : 0;
  if (zeny && amount && amount + Fee(amount) > g_session.m_zeny) throw invalid_argument("Not enough zeny including postage.");
  if (title) wnd.m_titleEdit->SetText(subject.c_str());
  if (body) wnd.m_contents->SetText(text.c_str());
  if (zeny) wnd.m_zeny->SetText(std::to_string(amount).c_str());
  wnd.Invalidate();
  return Ok();
}

Json MailLinkItem(CGameMode&, const Json& args) {
  auto& wnd = Draft();
  const auto& item = Inventory(Int(args, "index", 1, USHRT_MAX));
  if (!item.identified) throw runtime_error("Identify the item before linking it.");
  const auto count = wnd.m_tagCtrl ? wnd.m_tagCtrl->tags.size() : 0;
  wnd.InsertItemTag(item);
  if (!wnd.m_tagCtrl || wnd.m_tagCtrl->tags.size() <= count) throw runtime_error("The client refused the item link.");
  return Ok();
}

Json MailLinkTip(CGameMode&, const Json&) {
  auto& wnd = Draft();
  if (!g_windowMgr.tipboxWnd || !g_itemTagOwner || !g_itemTagOwner->m_entries.count(g_itemTagOwner->currentTipId))
    throw runtime_error("Open the tip to link first.");
  const auto count = wnd.m_tagCtrl ? wnd.m_tagCtrl->tags.size() : 0;
  wnd.InsertSkillTag(g_itemTagOwner->currentTipId);
  if (!wnd.m_tagCtrl || wnd.m_tagCtrl->tags.size() <= count) throw runtime_error("The client refused the tip link.");
  return Ok();
}

Json MailAttach(CGameMode& game, const Json& args) {
  auto& wnd = Draft();
  CanTransfer(game);
  const int index = Int(args, "index", 1, USHRT_MAX);
  const auto& item = Inventory(index);
  if (item.wearLocation || item.flagged || item.selected || item.itemIndex == g_session.equippedArrowIndex)
    throw runtime_error("Unequip or release the item first.");
  const int quantity = Int(args, "quantity", 1, (std::min)(item.quantity, SHRT_MAX));
  if (wnd.m_items.size() >= 5) {
    bool stacked = false;
    for (const auto& attached : wnd.m_items) if (attached.itemIndex == item.itemIndex) stacked = true;
    if (!stacked) throw runtime_error("All five attachment slots are occupied.");
  }
  game.SendMsg(MM_ADD_MAIL_ITEM, index, quantity, 0, 0);
  return Ok();
}

Json MailDetach(CGameMode& game, const Json& args) {
  auto& wnd = Draft();
  CanTransfer(game);
  const int index = Int(args, "index", 1, USHRT_MAX);
  for (const auto& item : wnd.m_items) {
    if (item.itemIndex == index) {
      game.SendMsg(MM_REMOVE_RODEX_ITEM, index, Int(args, "quantity", 1, (std::min)(item.quantity, USHRT_MAX)), 0, 0);
      return Ok();
    }
  }
  throw runtime_error("That item is not attached to the draft.");
}

Json MailSend(CGameMode&, const Json& args) {
  Confirm(args);
  auto& wnd = Draft();
  if (!wnd.m_recipientId || wnd.m_recipientIdText->GetText().empty() || Text(args, "name", 23) != wnd.m_confirmedRecipientEdit->Text())
    throw runtime_error("Wait for confirmation and supply the exact confirmed recipient.");
  const auto amount = wnd.GetZeny();
  const auto fee = Fee(amount);
  if (amount < 0 || amount + fee > g_session.m_zeny) throw runtime_error("Insufficient zeny for attachments and postage.");
  const char* title = wnd.m_titleEdit->Text();
  const char* text = wnd.m_contents->Text();
  if (wnd.m_titleEdit->Length() < 4 || wnd.m_titleEdit->Length() > 50 || wnd.m_contents->Length() > 1000 ||
      GetNavigationLinkParser()->HasLink(text)) throw runtime_error("Invalid mail title or body.");
  std::string pending;
  if (wnd.m_tagCtrl && !wnd.m_tagCtrl->tags.empty()) {
    if (wnd.m_tagCtrl->taggedText != text || wnd.m_tagCtrl->linkedText.empty()) throw runtime_error("Wait for mail links to update.");
    text = wnd.m_tagCtrl->linkedText.c_str();
  } else if (!wnd.m_contents->links.empty()) {
    for (const auto& part : wnd.m_contents->pendingText) pending += part;
    text = pending.c_str();
  }
  if (std::strlen(text) > 1000 || g_forbiddenWords.Contains(title) || g_forbiddenWords.Contains(text))
    throw runtime_error("Mail exceeds the body limit or contains forbidden words.");
  // ID_SEND reads the Paint cache. Replaced windows and background clients may never paint.
  wnd.m_tax = fee;
  wnd.SendMsg(nullptr, UM_COMMAND, ID_SEND, 0, 0, 0);
  if (g_windowMgr.rodexComposeWnd) throw runtime_error("The client did not submit the draft.");
  return Ok();
}

Json MailCancel(CGameMode&, const Json&) {
  Draft().SendMsg(nullptr, UM_COMMAND, ID_CLOSE, 0, 0, 0);
  if (g_windowMgr.rodexComposeWnd) throw runtime_error("Could not discard the draft.");
  return Ok();
}

Json MailSpamFilter(CGameMode&, const Json& args) {
  NoModal();
  if (!Has(args, "enabled")) throw invalid_argument("Specify enabled.");
  const bool enabled = Bool(args, "enabled", false);
  if (enabled == !g_session.m_gameOptionFlag) throw runtime_error("That mail filter setting is already active.");
  auto* window = g_windowMgr.LookupWindow(WID_GAMESETTINGSUI);
  if (!window) window = g_windowMgr.EnsureWindow(WID_GAMESETTINGSUI);
  auto* settings = static_cast<CUIGameSettingsUI*>(window);
  if (!settings || !settings->m_currentPage) throw runtime_error("Game settings are unavailable.");
  // m_currentPage is the basic page created by CUIGameSettingsUI::OnCreate. Its On button accepts all senders.
  auto* group = static_cast<GameSettingsUI::CUIBasicPage*>(settings->m_currentPage)->m_rodexSpam;
  if (!group) throw runtime_error("The mail setting is unavailable.");
  auto* button = enabled ? group->m_offButton : group->m_onButton;
  if (!button || button->disabled || !button->onSelect) throw runtime_error("The mail setting is disabled.");
  button->onSelect(button);
  return Ok();
}
}
