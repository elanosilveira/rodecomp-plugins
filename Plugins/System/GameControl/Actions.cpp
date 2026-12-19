// Game-thread tools: the generic message tool, the state readers and the named game actions. Each named action ends
// in the same call a click or key of the player ends in (see the header of Plugin.cpp and GameActions-survey.md).
#include "ActionArgs.h"
#include "RoPlugin.h"

#include "Client/Input/InputCharset.h"
#include "Client/Mode/CGameMode.h"
#include "Client/Mode/GameModeEnums.h"
#include "Client/Mode/ModeMessage.h"
#include "Client/Mode/ModeMgr.h"
#include "Client/Replay/Replay.h"
#include "Client/Session/Session.h"
#include "Contents/Actors/ActorEnums.h"
#include "Contents/Actors/GameActor.h"
#include "Contents/Actors/Item.h"
#include "Contents/Actors/Npc.h"
#include "Contents/Actors/Pc.h"
#include "Contents/Actors/Skill.h"
#include "Contents/CashEmotion/CashEmotionMgr.h"
#include "Contents/CombatTypes.h"
#include "Contents/Configuration/ServiceConfiguration.h"
#include "Contents/Configuration/ServiceEnums.h"
#include "Contents/Effects/Core/EffectTypes.h"
#include "Contents/Guild/GuildInfo.h"
#include "Contents/Items/ItemInfo.h"
#include "Contents/Items/ItemType.h"
#include "Contents/Messenger/MessengerMember.h"
#include "Contents/Skills/ClientSkills.h"
#include "Contents/Skills/SkillInfo.h"
#include "Contents/World/World.h"
#include "Network/Packets/NoticeEnums.h"
#include "Network/TextEncoding.h"
#include "UI/Acceptance/UIJoinPartyAcceptWnd.h"
#include "UI/Dialogs/UIChooseWnd.h"
#include "UI/Dialogs/UINpcEditDialogWnd.h"
#include "UI/Dialogs/UISayDialogWnd.h"
#include "UI/Edit/UIEditCtrl.h"
#include "UI/Buttons/UIBitmapButton.h"
#include "UI/Buttons/UICheckBox.h"
#include "UI/Login/UILoginWnd.h"
#include "UI/Dialogs/UIMessageBox.h"
#include "UI/Dialogs/UINormalMB.h"
#include "UI/Gauges/UIPcGage.h"
#include "UI/Items/UIItemCollectionWnd.h"
#include "UI/Lists/UIListBox.h"
#include "UI/Party/UIPartySettingWnd.h"
#include "UI/Status/UIBasicInfoWnd.h"
#include "UI/Text/UITagTextViewer.h"
#include "UI/Text/UITextViewer.h"
#include "UI/Window/UIEnums.h"
#include "UI/Window/UIWindowMgr.h"
#include "UI/Window/WindowId.h"

#include <stdexcept>
#include <timeapi.h>
#include <typeinfo>

namespace gamecontrol {
namespace {
  Json TraitValue(_sp type) {
    // GetTraitStat inserts a default into the session; status readers should not change it.
    const auto value = g_session.m_traitStats.find(type);
    if (value == g_session.m_traitStats.end()) return Json::null();
    // The status window displays negative RES and MRES as zero.
    return (type == SP_RES || type == SP_MRES) && value->second < 0 ? 0 : value->second;
  }
}

bool AddCharacterVitals(Json& result) {
  const bool hasTraits = g_session.IsTreeGroupThree(g_session.GetDisplayJob());
  result.insert_or_assign("hp", g_session.hp);
  result.insert_or_assign("max_hp", g_session.maxHp);
  result.insert_or_assign("sp", g_session.m_sp);
  result.insert_or_assign("max_sp", g_session.m_maxSp);
  result.insert_or_assign("ap", hasTraits ? TraitValue(SP_AP) : Json::null());
  result.insert_or_assign("max_ap", hasTraits ? TraitValue(SP_MAXAP) : Json::null());
  return hasTraits;
}

namespace {

  // ---- shared lookups --------------------------------------------------------------------------------------------
  CPlayer& Player(CGameMode& game) {
    return *game.scene->player;
  }

  void Cell(CGameMode& game, const CRenderObject& object, int& x, int& y) {
    game.WorldCell(object.placement.position.x, object.placement.position.z, x, y);
  }

  const char* ActorKind(CGameActor& actor) {
    switch (actor.objectType) {
    case PC_TYPE: return "player";
    case NPC_MOB_TYPE: return "monster";
    case NPC_TYPE:
    case NPC_EVT_TYPE: return "npc";
    case NPC_PET_TYPE: return "pet";
    case NPC_HO_TYPE: return "homunculus";
    case NPC_MERSOL_TYPE: return "mercenary";
    case NPC_ELEMENTAL_TYPE: return "elemental";
    default: return g_session.IsMonsterClass(actor.job) ? "monster" : "npc";
    }
  }

  CGameActor& Actor(CGameMode& game, const Json& arguments, const char* name) {
    const auto aid = static_cast<std::uint32_t>(Integer(arguments, name, 1, UINT_MAX));
    CGameActor* actor = game.scene->GetGameActorByAID(aid);
    if (!actor) throw runtime_error("No actor with that id is in sight; check game_actors.");
    return *actor;
  }

  CGameActor& LivingActor(CGameMode& game, const Json& arguments, const char* name) {
    CGameActor& actor = Actor(game, arguments, name);
    if (actor.render.state == ST_DEAD) throw runtime_error("That actor is dead.");
    return actor;
  }

  // An inventory item by its index (the `index` of game_inventory), equipped or not.
  ITEM_INFO InventoryItem(const Json& arguments) {
    const auto index = static_cast<std::uint32_t>(Integer(arguments, "index", 1, UINT_MAX));
    ITEM_INFO item = g_session.LookupClientItemByIdentity(index);
    if (item.itemIndex == 0) {
      for (const auto* slots : {&g_session.equippedItems, &g_session.costumeItems}) {
        for (const ITEM_INFO& equipped : *slots) {
          if (equipped.itemIndex == index && equipped.quantity > 0) return equipped;
        }
      }
      throw runtime_error("No inventory item has that index; check game_inventory.");
    }
    return item;
  }

  void Throttled(bool busy, const char* what) {
    if (busy) throw runtime_error(std::string("The client is still waiting for the server's answer to the previous ") + what + "; retry shortly.");
  }

  bool IsOpen(WindowId id) {
    const UIWindow* window = g_windowMgr.LookupWindow(id);
    return window && window->geometry.visible != WINDOW_HIDDEN;
  }

  void CancelHangingSkill(CGameMode& game) {
    // A left click cancels a skill waiting for its target before acting (GameMode.cpp:9716).
    if (game.skillUseType != SUT_NOSKILL) game.SendMsg(MM_CANCEL_USE_SKILL, 0, 0, 0, 0);
  }

  // ---- readers ---------------------------------------------------------------------------------------------------
}

  Json ItemJson(const ITEM_INFO& item) {
    Json cards(jsoncons::json_array_arg);
    for (const std::uint32_t card : item.cards) cards.push_back(card);
    Json result(jsoncons::json_object_arg);
    result.insert_or_assign("index", item.itemIndex);
    result.insert_or_assign("id", item.GetItemId());
    result.insert_or_assign("name", Utf8(item.DisplayName(0)));
    result.insert_or_assign("amount", item.quantity);
    result.insert_or_assign("type", item.itemType);
    result.insert_or_assign("location", item.location);
    result.insert_or_assign("identified", item.identified != 0);
    result.insert_or_assign("personal", item.placeEtcTab != 0);
    result.insert_or_assign("damaged", item.damaged != 0);
    result.insert_or_assign("refine", item.refiningLevel);
    result.insert_or_assign("cards", std::move(cards));
    return result;
  }

namespace {
  Json Actors(CGameMode& game, const Json& arguments) {
    const int range = Has(arguments, "range") ? Int(arguments, "range", 0, 1000) : INT_MAX;
    int px, py;
    game.PlayerCell(&px, &py);
    Json list(jsoncons::json_array_arg);
    const auto add = [&](Json entry, int x, int y) {
      const int distance = std::max(std::abs(x - px), std::abs(y - py));
      if (distance > range) return;
      entry.insert_or_assign("x", x);
      entry.insert_or_assign("y", y);
      entry.insert_or_assign("distance", distance);
      list.push_back(std::move(entry));
    };
    for (CGameActor* actor : game.scene->actors) {
      int x, y;
      Cell(game, *actor, x, y);
      Json entry(jsoncons::json_object_arg);
      entry.insert_or_assign("id", actor->render.accountId);
      entry.insert_or_assign("name", Utf8(game.ActorName(actor->render.accountId)));
      entry.insert_or_assign("kind", ActorKind(*actor));
      entry.insert_or_assign("job", actor->job);
      entry.insert_or_assign("dead", actor->render.state == ST_DEAD);
      const UIPcGage* gauge = nullptr;
      if (const auto* pc = dynamic_cast<const CPc*>(actor)) {
        gauge = pc->gaugeWindow;
        if (actor->objectType == PC_TYPE) entry.insert_or_assign("gid", const_cast<CPc*>(pc)->GetPkState());
      } else if (const auto* npc = dynamic_cast<const CNpc*>(actor)) {
        gauge = npc->pcGaugeWindow;
      }
      if (gauge && gauge->maximum > 0) {
        entry.insert_or_assign("hp", gauge->current);
        entry.insert_or_assign("max_hp", gauge->maximum);
      }
      add(std::move(entry), x, y);
    }
    for (CItem* item : game.scene->items) {
      int x, y;
      Cell(game, *item, x, y);
      Json entry(jsoncons::json_object_arg);
      entry.insert_or_assign("id", item->itemAid);
      entry.insert_or_assign("name", Utf8(item->name));
      entry.insert_or_assign("kind", "item");
      entry.insert_or_assign("item_id", item->itemId);
      entry.insert_or_assign("identified", item->identified != 0);
      add(std::move(entry), x, y);
    }
    for (CSkill* skill : game.scene->skills) {
      int x, y;
      Cell(game, *skill, x, y);
      Json entry(jsoncons::json_object_arg);
      entry.insert_or_assign("id", skill->skillAid);
      entry.insert_or_assign("kind", "skill");
      entry.insert_or_assign("job", skill->job);
      entry.insert_or_assign("owner", skill->sourceActorId);
      add(std::move(entry), x, y);
    }
    return Json(jsoncons::json_object_arg, {{"x", px}, {"y", py}, {"actors", std::move(list)}});
  }

  Json Inventory() {
    Json items(jsoncons::json_array_arg);
    for (const ITEM_INFO& item : g_session.m_inventoryItems) {
      Json entry = ItemJson(item);
      if (item.itemIndex == g_session.equippedArrowIndex) entry.insert_or_assign("equipped_slot", static_cast<int>(EQUIP_SLOT_AMMO));
      items.push_back(std::move(entry));
    }
    // Worn items leave the inventory list (GameModeItemLists.cpp:134-145); a two-handed item fills several slots.
    std::set<std::uint32_t> seen;
    const auto addEquipped = [&](const auto& slots, bool costume) {
      for (int slot = 0; slot < static_cast<int>(slots.size()); ++slot) {
        const ITEM_INFO& item = slots[slot];
        if (item.itemIndex == 0 || item.quantity <= 0 || !seen.insert(item.itemIndex).second) continue;
        Json entry = ItemJson(item);
        entry.insert_or_assign("equipped_slot", slot);
        entry.insert_or_assign("wear_location", item.wearLocation);
        entry.insert_or_assign("costume", costume);
        items.push_back(std::move(entry));
      }
    };
    addEquipped(g_session.equippedItems, false);
    addEquipped(g_session.costumeItems, true);
    return Json(jsoncons::json_object_arg, {{"items", std::move(items)}, {"zeny", g_session.m_zeny},
                                            {"weight", g_session.m_weight}, {"max_weight", g_session.m_maxWeight}});
  }

  constexpr const char* kStats[6] = {"str", "agi", "vit", "int", "dex", "luk"};
  constexpr const char* kTraits[6] = {"pow", "sta", "wis", "spl", "con", "crt"};

  Json StatPair(int base, int bonus) {
    return Json(jsoncons::json_object_arg, {{"base", base}, {"bonus", bonus}});
  }

  Json CombatStats(bool hasTraits) {
    // Match UIStatusWnd, including its ASPD conversion and MATK's displayed component order.
    return Json(jsoncons::json_object_arg, {
      {"atk", StatPair(g_session.m_atk1, g_session.m_atk2)},
      {"matk", StatPair(g_session.m_matk2, g_session.m_matk1)},
      {"def", StatPair(g_session.m_def1, g_session.m_def2)},
      {"mdef", StatPair(g_session.m_mdef1, g_session.m_mdef2)},
      {"hit", g_session.m_hit}, {"flee", StatPair(g_session.m_flee1, g_session.m_flee2)},
      {"crit", g_session.m_critical}, {"aspd", (2000 - g_session.m_aspd) / 10},
      {"attack_range", g_session.storeItemLimit}, // ZC_ATTACK_RANGE; used by CPlayer's attack logic.
      {"move_speed", g_session.m_moveSpeed},
      {"patk", hasTraits ? TraitValue(SP_PATK) : Json::null()},
      {"smatk", hasTraits ? TraitValue(SP_SMATK) : Json::null()},
      {"res", hasTraits ? TraitValue(SP_RES) : Json::null()},
      {"mres", hasTraits ? TraitValue(SP_MRES) : Json::null()},
      {"hplus", hasTraits ? TraitValue(SP_HPLUS) : Json::null()},
      {"crate", hasTraits ? TraitValue(SP_CRATE) : Json::null()},
    });
  }

  Json StatusEffects() {
    Json effects(jsoncons::json_array_arg);
    if (g_activeSkillEffects.empty()) return effects;
    const std::uint32_t now = g_replayAnimationScaling ? Replay::Instance().elapsed : timeGetTime();
    for (const ActiveSkillEffect& effect : g_activeSkillEffects) {
      Json remaining = Json::null();
      // The client-only arrow entry has no initialized expiration; the game uses 0 and 999999 for untimed icons.
      if (effect.id != EFST_CLIENT_ONLY_EQUIP_ARROW && effect.expiration != 0 && effect.expiration != 999999) {
        const auto ms = static_cast<std::int32_t>(effect.expiration - now);
        remaining = ms > 0 ? ms : 0;
      }
      effects.push_back(Json(jsoncons::json_object_arg, {{"id", effect.id}, {"remaining_ms", std::move(remaining)}}));
    }
    return effects;
  }

  Json Character(CGameMode& game) {
    const int bonuses[6] = {g_session.strengthBonus, g_session.agilityBonus, g_session.vitalityBonus,
                            g_session.intelligenceBonus, g_session.dexterityBonus, g_session.luckBonus};
    Json stats(jsoncons::json_object_arg);
    for (int i = 0; i < 6; ++i) {
      stats.insert_or_assign(kStats[i], Json(jsoncons::json_object_arg, {{"base", g_session.m_standardStats[i]},
                                                                         {"bonus", bonuses[i]}, {"cost", g_session.m_statusPointCost[i]}}));
    }
    Json skills(jsoncons::json_array_arg);
    for (CSkillInfo& skill : g_session.m_skillBundle.skills) {
      Json entry(jsoncons::json_object_arg);
      entry.insert_or_assign("id", skill.id);
      entry.insert_or_assign("name", Utf8(skill.DisplayName()));
      entry.insert_or_assign("id_name", Utf8(skill.IdName()));
      entry.insert_or_assign("level", skill.level);
      entry.insert_or_assign("max_level", skill.maxLevel);
      entry.insert_or_assign("upgradable", skill.upgradable != 0);
      entry.insert_or_assign("available", skill.available != 0);
      entry.insert_or_assign("type", skill.type);
      entry.insert_or_assign("sp_cost", skill.spCost);
      entry.insert_or_assign("range", skill.range);
      skills.push_back(std::move(entry));
    }
    Json result(jsoncons::json_object_arg);
    result.insert_or_assign("name", Utf8(g_session.DecodePlayerName()));
    result.insert_or_assign("id", g_session.m_aid);
    result.insert_or_assign("gid", g_session.m_gid);
    result.insert_or_assign("job", g_session.m_job);
    result.insert_or_assign("base_level", g_session.m_level);
    result.insert_or_assign("job_level", g_session.m_jobLevel);
    result.insert_or_assign("exp", g_session.m_exp);
    result.insert_or_assign("next_exp", g_session.m_nextExp);
    result.insert_or_assign("job_exp", g_session.m_jobExp);
    result.insert_or_assign("next_job_exp", g_session.m_nextJobExp);
    const bool hasTraits = AddCharacterVitals(result);
    for (int i = 0; i < 6; ++i) {
      stats.insert_or_assign(kTraits[i], hasTraits ? Json(jsoncons::json_object_arg, {
        {"base", TraitValue(static_cast<_sp>(SP_POW + i))}, {"bonus", g_session.m_traitBonus[i]},
        {"cost", g_session.m_traitPoints[i]},
      }) : Json::null());
    }
    result.insert_or_assign("zeny", g_session.m_zeny);
    result.insert_or_assign("weight", g_session.m_weight);
    result.insert_or_assign("max_weight", g_session.m_maxWeight);
    result.insert_or_assign("stat_points", g_session.m_statusPoint);
    result.insert_or_assign("skill_points", g_session.m_skillPoint);
    result.insert_or_assign("trait_points", hasTraits ? TraitValue(SP_TRAITPOINT) : Json::null());
    result.insert_or_assign("stats", std::move(stats));
    result.insert_or_assign("combat_stats", CombatStats(hasTraits));
    result.insert_or_assign("status_effects", StatusEffects());
    result.insert_or_assign("monster_immunity", MonsterImmunity());
    result.insert_or_assign("skills", std::move(skills));
    result.insert_or_assign("sitting", Player(game).render.state == ST_SIT);
    return result;
  }

  UISayDialogWnd* SayWindow() {
    return g_windowMgr.sayDialogWnd ? g_windowMgr.sayDialogWnd : g_windowMgr.sayDialogOverlayWnd;
  }

  // What the open say window's button does (UISayDialogWnd UM_ENABLENEXTBUTTON/UM_ENABLECLOSEBUTTON).
  const char* SayButton(const UISayDialogWnd& window) {
    if (window.m_buttons.empty()) return nullptr;
    if (window.m_responseMessage == MM_REQ_NEXT_SCRIPT) return "next";
    if (window.m_responseMessage == MM_CLOSE_DIALOG) return "close";
    return nullptr;
  }

  Json NpcDialog(CGameMode& game) {
    Json result(jsoncons::json_object_arg);
    result.insert_or_assign("in_dialog", game.isOnQuest != 0);
    result.insert_or_assign("npc", game.lastNaid);
    const char* waiting = nullptr;
    if (UISayDialogWnd* say = SayWindow()) {
      Json lines(jsoncons::json_array_arg);
      for (const std::string& line : say->m_viewer->m_texts) lines.push_back(Utf8(line));
      result.insert_or_assign("npc", say->m_responseId);
      result.insert_or_assign("lines", std::move(lines));
      waiting = SayButton(*say);
    }
    if (UIChoose3Wnd* choose = g_windowMgr.choose3Wnd) {
      Json choices(jsoncons::json_array_arg);
      for (const std::string& line : choose->m_list->lines) choices.push_back(Utf8(line));
      result.insert_or_assign("npc", choose->m_npcAid);
      result.insert_or_assign("choices", std::move(choices));
      waiting = "choice";
    }
    if (g_windowMgr.npcEditDialogWnd) waiting = "number";
    if (g_windowMgr.npcTextEditDialogWnd) waiting = "text";
    result.insert_or_assign("waiting", waiting ? Json(waiting) : Json::null());
    return result;
  }

  Json Windows() {
    Json list(jsoncons::json_array_arg);
    for (UIWindow* window : g_windowMgr.rendered) {
      Json entry(jsoncons::json_object_arg);
      entry.insert_or_assign("id", window->geometry.id);
      entry.insert_or_assign("class", typeid(*window).name());
      entry.insert_or_assign("visible", window->geometry.visible != WINDOW_HIDDEN);
      entry.insert_or_assign("x", window->geometry.x);
      entry.insert_or_assign("y", window->geometry.y);
      entry.insert_or_assign("width", window->geometry.width);
      entry.insert_or_assign("height", window->geometry.height);
      list.push_back(std::move(entry));
    }
    return Json(jsoncons::json_object_arg, {{"modal", g_windowMgr.Top() != nullptr}, {"windows", std::move(list)}});
  }

  Json Member(const MessengerMember& member) {
    return Json(jsoncons::json_object_arg, {{"name", Utf8(member.name)}, {"account_id", member.accountId},
                                            {"character_id", member.characterId}, {"map", Utf8(member.map)},
                                            {"online", member.offline == 0}, {"leader", member.leader != 0},
                                            {"job", member.job}, {"level", member.level}});
  }

  Json Social() {
    Json party(jsoncons::json_array_arg), friends(jsoncons::json_array_arg);
    for (const MessengerMember& member : g_session.m_partyMembers) party.push_back(Member(member));
    for (const MessengerMember& member : g_session.m_friends) friends.push_back(Member(member));
    Json result(jsoncons::json_object_arg);
    result.insert_or_assign("party_name", Utf8(g_session.partyName));
    result.insert_or_assign("party_leader", g_session.partyLeader != 0);
    result.insert_or_assign("party", std::move(party));
    result.insert_or_assign("friends", std::move(friends));
    result.insert_or_assign("party_invitation_pending", g_windowMgr.joinPartyAcceptWnd != nullptr);
    result.insert_or_assign("friend_request_pending", g_windowMgr.joinFriendAcceptWnd != nullptr);
    return result;
  }

  Json Trade(CGameMode& game) {
    Json mine(jsoncons::json_array_arg), theirs(jsoncons::json_array_arg);
    for (const ITEM_INFO& item : g_session.m_exchangeItems) {
      if (item.quantity != 0) mine.push_back(ItemJson(item));
    }
    for (const ITEM_INFO& item : g_session.m_itemSlots) {
      if (item.quantity != 0) theirs.push_back(ItemJson(item));
    }
    Json result(jsoncons::json_object_arg);
    result.insert_or_assign("request_pending", g_windowMgr.exchangeAcceptWnd != nullptr);
    result.insert_or_assign("open", g_windowMgr.LookupWindow(WID_EXCHANGEUI) != nullptr);
    result.insert_or_assign("partner", Utf8(game.exchangeName));
    result.insert_or_assign("my_items", std::move(mine));
    result.insert_or_assign("my_zeny", g_session.exchangeMoney);
    result.insert_or_assign("their_items", std::move(theirs));
    result.insert_or_assign("their_zeny", g_session.otherExchangeMoney);
    return result;
  }

  // ---- NPC dialog --------------------------------------------------------------------------------------------------
  void NpcThrottle() {
    // The say and choose windows drop a click within 300 ms of the previous one (m_itemSendTick).
    if (GetTickCount() - g_session.m_itemSendTick < 300) throw runtime_error("The dialog ignores clicks within 300 ms of the previous one; retry.");
  }

  Json NpcNext() {
    UISayDialogWnd* say = SayWindow();
    if (!say || !SayButton(*say) || std::string_view(SayButton(*say)) != "next") throw runtime_error("No NPC dialog is waiting for Next.");
    NpcThrottle();
    say->SendMsg(nullptr, UM_COMMAND, ID_NEXT, 0, 0, 0);
    return Ok();
  }

  Json NpcClose(CGameMode& game) {
    if (UIChoose3Wnd* choose = g_windowMgr.choose3Wnd) {
      choose->SendMsg(nullptr, UM_COMMAND, ID_CANCEL, 0, 0, 0);
      return Ok();
    }
    if (g_windowMgr.npcEditDialogWnd || g_windowMgr.npcTextEditDialogWnd) {
      g_windowMgr.CloseWindow(WID_NPCEDITDIALOGWND);
      g_windowMgr.CloseWindow(WID_NPCTEXTEDITDIALOGWND);
      game.SendMsg(MM_RELEASE_QUEST, 0, 0, 0, 0);
      return Ok();
    }
    UISayDialogWnd* say = SayWindow();
    if (!say) throw runtime_error("No NPC dialog is open.");
    const char* button = SayButton(*say);
    if (!button || std::string_view(button) != "close") throw runtime_error("The NPC dialog has no Close button yet; use game_npc_next or answer it first.");
    NpcThrottle();
    say->SendMsg(nullptr, UM_COMMAND, ID_NEXT, 0, 0, 0);  // the Close button keeps the id ID_NEXT
    return Ok();
  }

  Json NpcChoose(const Json& arguments) {
    UIChoose3Wnd* choose = g_windowMgr.choose3Wnd;
    if (!choose) throw runtime_error("No NPC menu is open.");
    const int index = Int(arguments, "index", 0, static_cast<long long>(choose->m_items.size()) - 1);
    NpcThrottle();
    choose->m_list->SendMsg(nullptr, UM_SETCURITEM, index, 0, 0, 0);
    choose->SendMsg(nullptr, UM_COMMAND, ID_OK, 0, 0, 0);
    return Ok();
  }

  Json NpcInput(const Json& arguments) {
    if (UINpcEditDialogWnd* window = g_windowMgr.npcEditDialogWnd) {
      const long long number = Integer(arguments, "value", INT_MIN, INT_MAX);
      window->edit->SetText(std::to_string(number).c_str());
      window->SendMsg(nullptr, UM_COMMAND, ID_OK, 0, 0, 0);
      return Ok();
    }
    if (UINpcTextEditDialogWnd* window = g_windowMgr.npcTextEditDialogWnd) {
      window->edit->SetText(Text(arguments, "value", 255).c_str());
      window->SendMsg(nullptr, UM_COMMAND, ID_OK, 0, 0, 0);
      if (g_windowMgr.npcTextEditDialogWnd) throw runtime_error("The client refused the text (forbidden word or link).");
      return Ok();
    }
    throw runtime_error("No NPC input box is open.");
  }

  // ---- items -------------------------------------------------------------------------------------------------------
  bool IsAmmo(const ITEM_INFO& item) {
    return item.itemType == TYPE_ARROW || item.itemType == TYPE_AMMO || item.itemType == TYPE_THROWWEAPON || item.itemType == TYPE_CANNONBALL;
  }

  Json UseItem(CGameMode& game, const Json& arguments) {
    const ITEM_INFO item = InventoryItem(arguments);
    Throttled(game.waitingUseItemAck != 0 || game.waitingItemThrowAck != 0, "item use or drop");
    game.SendMsg(MM_USEITEM, static_cast<int>(item.itemIndex), 0, 0, 0);
    if (!game.waitingUseItemAck) throw runtime_error("The client did not send the use request (dead, hidden, sitting with this item, menu or trade open).");
    return Ok();
  }

  Json Equip(CGameMode& game, const Json& arguments) {
    const ITEM_INFO item = InventoryItem(arguments);
    // Ammunition in the inventory keeps wearLocation EQP_AMMO, the slot it goes to, whether worn or not: it is worn
    // only when it is equippedArrowIndex (CSession::GetEquippedItem). Other items have a wearLocation only when worn.
    const bool worn = IsAmmo(item) ? item.itemIndex == g_session.equippedArrowIndex : item.wearLocation != 0;
    if (worn) throw runtime_error("That item is already equipped.");
    Throttled(game.waitingWearEquipAck + 2000U > timeGetTime(), "equip request");
    if (IsAmmo(item)) {
      game.SendMsg(MM_WEAR_EQUIP_ARROW, static_cast<int>(item.itemIndex), static_cast<int>(item.location), 0, 0);
    } else {
      if (!item.identified || item.location == 0) throw runtime_error("That item cannot be equipped (unidentified or not equipment).");
      game.SendMsg(MM_WEAR_EQUIP, static_cast<int>(item.itemIndex), static_cast<int>(item.location), 0, 0);
    }
    if (game.waitingWearEquipAck + 2000U <= timeGetTime()) throw runtime_error("The client did not send the equip request (dead, menu, trade or barter open).");
    return Ok();
  }

  Json Unequip(CGameMode& game, const Json& arguments) {
    const ITEM_INFO item = InventoryItem(arguments);
    int slot;
    int costume = 0;
    if (item.itemIndex == g_session.equippedArrowIndex) {
      slot = EQUIP_SLOT_AMMO;
    } else if (item.wearLocation != 0) {
      slot = std::get<0>(g_session.GetEquipSlots(static_cast<int>(item.wearLocation)));
      costume = g_session.IsCostumeLocation(static_cast<int>(item.wearLocation)) ? 1 : 0;
    } else {
      throw runtime_error("That item is not equipped.");
    }
    Throttled(game.waitingTakeoffEquipAck + 2000U > timeGetTime(), "unequip request");
    if (!game.SendMsg(MM_TAKE_OFF_EQUIP, slot, costume, 0, 0)) throw runtime_error("The client did not send the unequip request (dead, menu or trade open).");
    return Ok();
  }

  Json DropItem(CGameMode& game, const Json& arguments) {
    const ITEM_INFO item = g_session.LookupClientItemByIdentity(static_cast<std::uint32_t>(Integer(arguments, "index", 1, UINT_MAX)));
    if (item.itemIndex == 0) throw runtime_error("No unequipped inventory item has that index.");
    const int amount = Has(arguments, "amount") ? Int(arguments, "amount", 1, item.quantity) : item.quantity;
    if (g_session.m_lockItemDrop) throw runtime_error("Item dropping is locked in the client.");
    Throttled(game.waitingUseItemAck != 0 || game.waitingItemThrowAck != 0, "item use or drop");
    game.SendMsg(MM_ITEMTHROW, static_cast<int>(item.itemIndex), amount, 0, 0);
    if (!game.waitingItemThrowAck) throw runtime_error("The client did not send the drop request (dead, menu open or equip pending).");
    return Json(jsoncons::json_object_arg, {{"ok", true}, {"amount", amount}});
  }

  Json ItemInfo(const Json& arguments) {
    ITEM_INFO item = InventoryItem(arguments);
    // The right click of the inventory (UIItemWnd::OnRBtnDown). The window toggles off for the item it already shows.
    g_windowMgr.EnsureWindow(WID_ITEMCOLLECTIONWND)->SendMsg(nullptr, UM_ITEMEXPLANATION, reinterpret_cast<std::intptr_t>(&item), 0, 0, 0);
    if (!g_windowMgr.itemCollectionWnd) {
      g_windowMgr.EnsureWindow(WID_ITEMCOLLECTIONWND)->SendMsg(nullptr, UM_ITEMEXPLANATION, reinterpret_cast<std::intptr_t>(&item), 0, 0, 0);
    }
    UIItemCollectionWnd* window = g_windowMgr.itemCollectionWnd;
    if (!window) throw runtime_error("The client did not open the item description.");
    Json lines(jsoncons::json_array_arg);
    for (const std::string& line : window->m_viewer->lines) lines.push_back(Utf8(line));
    return Json(jsoncons::json_object_arg, {{"name", Utf8(item.DisplayName(1))}, {"id", item.GetItemId()}, {"lines", std::move(lines)}});
  }

  // ---- character -------------------------------------------------------------------------------------------------
  Json RaiseStat(CGameMode& game, const Json& arguments) {
    if (!Has(arguments, "stat") || !arguments.at("stat").is_string()) throw invalid_argument("stat must be str, agi, vit, int, dex or luk.");
    const auto name = arguments.at("stat").as_string_view();
    const auto found = std::find_if(std::begin(kStats), std::end(kStats), [&](const char* stat) { return name == stat; });
    if (found == std::end(kStats)) throw invalid_argument("stat must be str, agi, vit, int, dex or luk.");
    const int index = static_cast<int>(found - std::begin(kStats));
    if (g_session.m_statusPointCost[index] > g_session.m_statusPoint) throw runtime_error("Not enough status points for that stat.");
    Throttled(game.waitingReqStatusAck != 0, "status request");
    game.SendMsg(MM_STATUS_CHANGE, SP_STR + index, 1, 0, 0);
    if (UIWindow* status = g_windowMgr.LookupWindow(WID_STATUSWND)) status->SendMsg(status, UM_REFRESHBUTTON, 0, 0, 0, 0);
    return Json(jsoncons::json_object_arg, {{"ok", true}, {"cost", g_session.m_statusPointCost[index]}});
  }

  Json RaiseSkill(CGameMode& game, const Json& arguments) {
    const int id = Int(arguments, "skill", 1, 0xFFFF);
    const CSkillInfo* skill = g_session.m_skillBundle.Find(id);
    if (!skill) throw runtime_error("The character does not have that skill; check game_character.");
    if (!skill->upgradable) throw runtime_error("That skill cannot be raised now.");
    if (g_session.m_skillPoint <= 0) throw runtime_error("No skill points left.");
    game.SendMsg(MM_UPGRADE_SKILLLEVEL, id, 0, 0, 0);
    return Ok();
  }

  Json UseSkill(CGameMode& game, const Json& arguments) {
    const int id = Int(arguments, "skill", 1, 0xFFFF);
    const CSkillInfo* skill = g_session.m_skillBundle.Find(id);
    if (!skill || !skill->available || skill->level <= 0) throw runtime_error("The character cannot use that skill; check game_character.");
    const int level = Has(arguments, "level") ? Int(arguments, "level", 1, skill->level) : skill->level;
    CPlayer& player = Player(game);
    CancelHangingSkill(game);
    if (Has(arguments, "x") || Has(arguments, "y")) {
      const int x = Int(arguments, "x"), y = Int(arguments, "y");
      // A ground click while a ground skill hangs (GameMode.cpp:9303).
      player.SendMsg(nullptr, AM_PROCEEDGROUNDSKILL, id, x, y, 0, 0, 0);
      player.SendMsg(nullptr, AM_SET_SKILL_USE_LEVEL, level, 0, 0, 0, 0, 0);
      return Json(jsoncons::json_object_arg, {{"ok", true}, {"target", "cell"}});
    }
    if (Has(arguments, "target")) {
      CGameActor& target = LivingActor(game, arguments, "target");
      // An actor click while a targeted skill hangs (CGameMode::RequestPlayerAction).
      player.SendMsg(nullptr, AM_PROCEEDSKILL, target.render.accountId, id, 0, 0, 0, 0);
      player.SendMsg(nullptr, AM_SET_SKILL_USE_LEVEL, level, 0, 0, 0, 0, 0);
      return Json(jsoncons::json_object_arg, {{"ok", true}, {"target", "actor"}});
    }
    // A self skill (SKILLTYPE_TOME) goes straight to MM_USE_SKILL with the player's own id.
    game.SendMsg(MM_USE_SKILL, id, static_cast<int>(g_session.m_aid), level, 0);
    return Json(jsoncons::json_object_arg, {{"ok", true}, {"target", "self"}});
  }

  Json SetShortcut(const Json& arguments) {
    const int slot = Int(arguments, "slot", 0, 35);
    const int bank = Has(arguments, "bank") ? Int(arguments, "bank", 0, 1) : 0;
    if (Has(arguments, "skill") && Has(arguments, "item")) throw runtime_error("Give skill or item, not both.");
    if (Has(arguments, "skill")) {
      const int id = Int(arguments, "skill", 1, 0xFFFF);
      const CSkillInfo* skill = g_session.m_skillBundle.Find(id);
      // The shortcut window refuses a skill the character has neither learned nor been granted (ShortcutDrop.cpp:80).
      if (!skill || (skill->level <= 0 && !skill->available)) throw runtime_error("The character does not have that skill; check game_character.");
      const int level = Has(arguments, "level") ? Int(arguments, "level", 1, std::max(skill->level, 1)) : std::max(skill->level, 1);
      g_session.AssignShortcut(1, static_cast<std::uint32_t>(id), level, slot, bank);
      return Json(jsoncons::json_object_arg, {{"ok", true}, {"slot", slot}, {"skill", id}, {"level", level}});
    }
    if (Has(arguments, "item")) {
      const int id = Int(arguments, "item", 1, 0x7FFFFFFF);
      g_session.AssignShortcut(0, static_cast<std::uint32_t>(id), 0, slot, bank);
      return Json(jsoncons::json_object_arg, {{"ok", true}, {"slot", slot}, {"item", id}});
    }
    g_session.AssignShortcut(1, 0, 0, slot, bank);
    return Json(jsoncons::json_object_arg, {{"ok", true}, {"slot", slot}, {"cleared", true}});
  }

  // ---- movement and combat ----------------------------------------------------------------------------------------
  Json Move(CGameMode& game, const Json& arguments) {
    int x = Int(arguments, "x"), y = Int(arguments, "y");
    if (!game.IsValidCell(x, y)) throw runtime_error("That cell is not walkable.");
    if (g_windowMgr.menuWnd) g_windowMgr.CloseWindow(WID_MENUWND);
    CancelHangingSkill(game);
    Player(game).SendMsg(nullptr, AM_REQ_MOVE, x, y, 0, 0, 0, 0);
    return Ok();
  }

  Json Attack(CGameMode& game, const Json& arguments) {
    CGameActor& target = LivingActor(game, arguments, "target");
    if (target.render.accountId == g_session.m_aid) throw invalid_argument("The player cannot attack itself.");
    if (game.IsOverWeight(false)) throw runtime_error("The character is overweight (90%) and cannot attack.");
    if (Player(game).render.state == ST_SIT) throw runtime_error("The character is sitting; use game_sit first.");
    CancelHangingSkill(game);
    // The left click on a monster (GameModeActorPick.cpp:1270): attack mode 0 repeats (Ctrl/forced), 2 attacks once.
    game.SendMsg(MM_SETLOCKONMOUSE, 1, 0, 0, 0);
    game.RequestPlayerAction(static_cast<int>(target.render.accountId), Bool(arguments, "keep", false) ? 0 : 2);
    return Ok();
  }

  Json Stop(CGameMode& game) {
    CPlayer& player = Player(game);
    g_hoverActorGid = 0;
    player.SendMsg(nullptr, AM_CANCELATTACK, 0, 0, 0, 0, 0, 0);
    game.SendMsg(MM_CANCEL_LOCKON, 0, 0, 0, 0);
    CancelHangingSkill(game);
    if (player.render.state == ST_MOVE) {
      int x, y;
      game.PlayerCell(&x, &y);
      player.SendMsg(nullptr, AM_REQ_MOVE, x, y, 0, 0, 0, 0);
    }
    return Ok();
  }

  Json PickUp(CGameMode& game, const Json& arguments) {
    const auto aid = static_cast<std::uint32_t>(Integer(arguments, "item", 1, UINT_MAX));
    if (!game.scene->GetItemByAID(aid)) throw runtime_error("No item with that id lies in sight; check game_actors.");
    CancelHangingSkill(game);
    Player(game).SendMsg(nullptr, AM_PROCEEDPICKUPITEM, aid, 0, 0, 0, 0, 0);
    return Ok();
  }

  Json Talk(CGameMode& game, const Json& arguments) {
    CGameActor& npc = Actor(game, arguments, "npc");
    if (g_windowMgr.HasPendingDialog()) throw runtime_error("Another dialog is in progress; finish or close it first.");
    int x, y;
    Cell(game, npc, x, y);
    Player(game).SendMsg(nullptr, AM_REQ_CHANGE_DIR, x, y, 0, 0, 0, 0);
    // The NPC click (GameModeActorPick.cpp:760) builds CZ_CONTACTNPC itself; MM_CONTACTNPC sends the same packet.
    const int request[3] = {static_cast<int>(npc.render.accountId), 0, 1};
    game.SendMsg(MM_CONTACTNPC, reinterpret_cast<int>(request), 0, 0, 0);
    return Ok();
  }

  Json Follow(CGameMode& game, const Json& arguments) {
    if (!Has(arguments, "target")) {
      g_hoverActorGid = 0;
      return Json(jsoncons::json_object_arg, {{"ok", true}, {"following", false}});
    }
    CGameActor& target = LivingActor(game, arguments, "target");
    if (target.objectType != PC_TYPE) throw runtime_error("Only players can be followed.");
    // Shift + right click on a player (GameModeActorPick.cpp:1282): CGameMode::Update walks after that GID.
    g_hoverActorGid = target.GetPkState();
    game.isAutoMoveClickOn = 0;
    return Json(jsoncons::json_object_arg, {{"ok", true}, {"following", true}});
  }

  Json Sit(CGameMode& game, const Json& arguments) {
    const bool sit = Bool(arguments, "sit", true);
    CPlayer& player = Player(game);
    const int state = player.render.state;
    if (state != ST_SIT && state != ST_STAND) throw runtime_error("The character must be standing still or sitting.");
    // Insert and /sit end in RequestPlayerAction31 -> AM_REQ_SIT, a toggle.
    if ((state == ST_SIT) != sit) player.SendMsg(nullptr, AM_REQ_SIT, 0, 0, 0, 0, 0, 0);
    return Json(jsoncons::json_object_arg, {{"ok", true}, {"changed", (state == ST_SIT) != sit}});
  }

  Json Emote(CGameMode& game, const Json& arguments) {
    if (game.isEmotionRequested || timeGetTime() <= game.emotionRequestTick + 2500U) throw runtime_error("Emotes are limited to one per 2.5 seconds; retry.");
    if (Has(arguments, "emotion") && arguments.at("emotion").is_string()) {
      const std::string name = Text(arguments, "emotion", 64);
      if (g_cashEmotionMgr->FindEmotionId(name.c_str()) < 0) throw invalid_argument("Unknown emotion name (use ET_ names, e.g. ET_SURPRISE).");
      game.SendMsg(MM_CASH_EMOTION, reinterpret_cast<int>(name.c_str()), 0, 0, 0);
    } else {
      game.SendMsg(MM_REQ_EMOTION, Int(arguments, "emotion", 0, 0xFFFF), g_cashEmotionMgr->BasePackId(), 0, 0);
    }
    if (!game.isEmotionRequested) throw runtime_error("The client refused the emote (unknown emote or Basic Skill level too low).");
    return Ok();
  }

  // ---- trade -------------------------------------------------------------------------------------------------------
  bool TradeOpen() {
    return g_windowMgr.LookupWindow(WID_EXCHANGEUI) != nullptr;
  }

  Json TradeRequest(CGameMode& game, const Json& arguments) {
    CGameActor& target = LivingActor(game, arguments, "target");
    if (target.objectType != PC_TYPE) throw runtime_error("Trades are only possible with players.");
    game.SendMsg(MM_REQ_EXCHANGE_ITEM, static_cast<int>(target.render.accountId), 0, 0, 0);
    return Ok();
  }

  Json Respond(UIWindow* window, const Json& arguments, const char* missing) {
    if (!window) throw runtime_error(missing);
    window->SendMsg(nullptr, UM_COMMAND, Bool(arguments, "accept", true) ? ID_OK : ID_CANCEL, 0, 0, 0);
    return Ok();
  }

  Json TradeAddItem(CGameMode& game, const Json& arguments) {
    if (!TradeOpen()) throw runtime_error("No trade window is open.");
    const ITEM_INFO item = g_session.LookupClientItemByIdentity(static_cast<std::uint32_t>(Integer(arguments, "index", 1, UINT_MAX)));
    if (item.itemIndex == 0) throw runtime_error("No unequipped inventory item has that index.");
    const int amount = Has(arguments, "amount") ? Int(arguments, "amount", 1, item.quantity) : item.quantity;
    if (g_session.HasExchangeItem(item.itemIndex)) throw runtime_error("That item is already in the trade.");
    Throttled(game.isWaitingAddExchangeItem != 0, "trade item");
    game.SendMsg(MM_ADD_EXCHANGE_ITEM, static_cast<int>(item.itemIndex), amount, 0, 0);
    if (!game.isWaitingAddExchangeItem) throw runtime_error("The client refused to add the item (10 kinds at most).");
    return Ok();
  }

  Json TradeAddZeny(CGameMode& game, const Json& arguments) {
    if (!TradeOpen()) throw runtime_error("No trade window is open.");
    const int amount = Int(arguments, "amount", 0, g_session.m_zeny);
    Throttled(game.isWaitingAddExchangeItem != 0, "trade item");
    game.SendMsg(MM_ADD_EXCHANGE_ITEM, 0, g_session.exchangeMoney + amount, 0, 0);
    return Ok();
  }

  Json TradeMessage(CGameMode& game, int message) {
    if (!TradeOpen()) throw runtime_error("No trade window is open.");
    game.SendMsg(message, 0, 0, 0, 0);
    return Ok();
  }

  // ---- party and friends ------------------------------------------------------------------------------------------
  Json PartyCreate(CGameMode& game, const Json& arguments) {
    if (g_session.partyBlocked) throw runtime_error("Parties are blocked for this character.");
    if (g_session.PartyCount() != 0) throw runtime_error("The character is already in a party.");
    const std::string name = Text(arguments, "name", 23);
    if (name.find('#') != name.npos) throw invalid_argument("Party names cannot contain #.");
    // /organize <name> (MM_MAKE_GROUP) opens the party settings window; its OK sends MM_CONFORM_MAKEGROUP.
    game.SendMsg(MM_MAKE_GROUP, reinterpret_cast<int>(name.c_str()), 0, 0, 0);
    if (g_session.partyRequestName != name) throw runtime_error("The client refused the party name.");
    game.SendMsg(MM_CONFORM_MAKEGROUP, 0, Bool(arguments, "shared_pickup", false) ? PARTY_ITEM_PICKUP_SHARED : PARTY_ITEM_PICKUP_INDIVIDUAL,
                 Bool(arguments, "even_share", false) ? PARTY_ITEM_SHARE_EVEN : PARTY_ITEM_SHARE_INDIVIDUAL, 0);
    g_windowMgr.CloseWindow(WID_PARTYSETTINGWND_PARTYCOUNT);
    return Ok();
  }

  Json PartyInvite(CGameMode& game, const Json& arguments) {
    const std::string name = Text(arguments, "name", 23);
    game.SendMsg(MM_REQ_JOIN_GROUP, reinterpret_cast<int>(name.c_str()), 0, 0, 0);
    return Ok();
  }

  Json PartyLeave(CGameMode& game) {
    if (g_session.PartyCount() == 0) throw runtime_error("The character is not in a party.");
    game.SendMsg(MM_REQ_LEAVE_GROUP, 0, 0, 0, 0);
    return Ok();
  }

  Json FriendAdd(const Json& arguments) {
    const std::string name = Text(arguments, "name", 23);
    if (g_windowMgr.IsFriend(name.c_str())) throw runtime_error("That character is already a friend.");
    char buffer[24] = {};  // RequestAddFriend copies a full 24-byte name field
    std::memcpy(buffer, name.data(), name.size());
    g_windowMgr.RequestAddFriend(buffer);
    return Ok();
  }

  // ---- windows and chat -------------------------------------------------------------------------------------------
  struct WindowCommand {
    const char* name;
    WindowId id;
    int command;  // UIBasicInfoWnd UM_COMMAND, or 0
  };

  constexpr WindowCommand kWindows[] = {
    {"status", WID_STATUSWND, ID_STATUS},
    {"options", WID_ESCOPTIONWND, ID_OPTION},
    {"inventory", WID_ITEMWND, ID_ITEMS},
    {"equipment", WID_EQUIPWND, ID_EQUIP},
    {"skills", WID_SKILLLISTWND, ID_SKILL},
    {"quests", WID_RENEWQUESTUI, ID_QUEST},
    {"map", WID_ROMAPWND, ID_MAP},
    {"friends", WID_MESSENGERWND, ID_FRIEND},
    {"guild", WID_GUILDWND, BASICINFO_BUTTON_GUILD},
    {"party", WID_MESSENGERWND, 0},
    {"emotions", WID_CASHEMOTIONLISTWND, 0},
  };

  Json OpenWindow(const Json& arguments) {
    if (!Has(arguments, "window") || !arguments.at("window").is_string()) throw invalid_argument("window is required.");
    const auto name = arguments.at("window").as_string_view();
    const auto* entry = std::find_if(std::begin(kWindows), std::end(kWindows), [&](const WindowCommand& w) { return name == w.name; });
    if (entry == std::end(kWindows)) {
      throw invalid_argument("window must be one of status, options, inventory, equipment, skills, quests, map, friends, guild, party, emotions.");
    }
    if (!g_windowMgr.basicInfoWnd) throw runtime_error("The basic info window is not available.");
    const bool open = Bool(arguments, "open", true);
    // The hotkeys (UIWindowMgr::ProcessShortcutKey) toggle: act only when the state differs.
    const bool party = std::string_view(entry->name) == "party", friends = std::string_view(entry->name) == "friends";
    const bool isOpen = IsOpen(entry->id) && (!(party || friends) || g_windowMgr.messengerGroupWndInfo.mode == (party ? 1 : 0));
    if (isOpen != open) {
      if (party || friends) {
        // HK_FRIENDWND_ONOFF / HK_PARTYWND_ONOFF: one messenger window, its mode picks the tab.
        g_windowMgr.CloseWindow(WID_MESSENGERWND);
        g_windowMgr.messengerGroupWndInfo.mode = party ? 1 : 0;
        if (open) g_windowMgr.EnsureWindow(WID_MESSENGERWND);
      } else if (entry->command) {
        g_windowMgr.basicInfoWnd->SendMsg(nullptr, UM_COMMAND, entry->command, 0, 0, 0);
      } else if (!g_windowMgr.CloseWindow(entry->id)) {
        g_windowMgr.EnsureWindow(entry->id);
      }
    }
    return Json(jsoncons::json_object_arg, {{"ok", true}, {"open", IsOpen(entry->id)}});
  }

  Json ChannelChat(CGameMode& game, Tool tool, const Json& arguments) {
    MODEMESSAGE message;
    switch (tool) {
    case Tool::GuildChat:
    case Tool::AllyChat:
      if (!g_guildInfo.m_guildId) throw runtime_error("The character is not in a guild.");
      message = tool == Tool::GuildChat ? MM_CHAT_GUILD : MM_CHAT_ALLY;
      break;
    case Tool::PartyChat:
      if (!g_session.PartyCount()) throw runtime_error("The character is not in a party.");
      message = MM_CHAT_PARTY;
      break;
    case Tool::ClanChat: message = MM_CHAT_CLAN; break;
    case Tool::BattlefieldChat: message = MM_CHAT_BATTLEFIELD; break;
    case Tool::PublicChat: message = MM_CHATMSG; break;
    default: throw std::logic_error("Not a chat channel.");
    }

    std::string text = Text(arguments, "text", 0x150);
    // FromUtf8 can silently substitute characters or stop at an embedded NUL.
    if (Utf8(text) != arguments.at("text").as_string_view() || text.find_first_of("\r\n") != text.npos) {
      throw invalid_argument("text must be a single line representable in the client's encoding.");
    }
    if (text.find("<ITEML>") != text.npos || text.find("</ITEML>") != text.npos ||
        text.find("<NAVIL>") != text.npos || text.find("</NAVIL>") != text.npos) {
      throw invalid_argument("Chat links require an item or destination selected in the client.");
    }
    if (g_serviceType == ServiceAmerica && !g_session.ValidateCharacterName(text.c_str())) {
      throw invalid_argument("The client rejected this text for the current service language.");
    }
    // Allow room for the name, prefix, separator and terminator in the smallest channel buffer.
    if (std::strlen(g_session.DecodePlayerName()) + 3 + std::strlen(g_serverLanguage->Prefix(false)) + text.size() >= 0x169) {
      throw invalid_argument("text is too long with the character name and language prefix.");
    }

    // Dispatch the literal line, independent of the selected chat target, whisper box and command parser.
    text.swap(g_windowMgr.chatInputText);
    game.SendMsg(message, 0, 0, 0, 0);
    text.swap(g_windowMgr.chatInputText);
    if (!text.empty()) throw runtime_error("The client refused the chat message.");
    return Ok();
  }

  Json Whisper(CGameMode& game, const Json& arguments) {
    const std::string name = Text(arguments, "name", 24);
    const std::string text = Text(arguments, "text", 0x150);
    g_windowMgr.SetChatInputText(text.c_str());
    game.SendMsg(MM_WHISPERMSG, reinterpret_cast<int>(name.c_str()), 0, 0, 0);
    return Ok();
  }
}

// ---- generic message ----------------------------------------------------------------------------------------------
Json SendGameMessage(const Json& arguments, CMode& mode, CGameMode* game) {
  if (!Has(arguments, "target") || !arguments.at("target").is_string()) throw invalid_argument("target must be mode, window or player.");
  const auto target = arguments.at("target").as_string_view();
  const int message = Int(arguments, "message", INT_MIN, INT_MAX);
  // Arguments stay alive for the call: text in the client's code page, arrays of int32.
  std::string texts[4];
  std::vector<int> arrays[4];
  std::intptr_t values[4] = {};
  const char* names[4] = {"a1", "a2", "a3", "a4"};
  for (int i = 0; i < 4; ++i) {
    if (!Has(arguments, names[i])) continue;
    const Json& value = arguments.at(names[i]);
    if (value.is_int64() || value.is_uint64()) {
      values[i] = static_cast<std::intptr_t>(value.as<long long>());
    } else if (value.is_bool()) {
      values[i] = value.as<bool>();
    } else if (value.is_string()) {
      texts[i] = FromUtf8(std::string(value.as_string_view()), g_textCodePage);
      values[i] = reinterpret_cast<std::intptr_t>(texts[i].c_str());
    } else if (value.is_array()) {
      for (const Json& item : value.array_range()) {
        if (!item.is_int64() && !item.is_uint64()) throw invalid_argument(std::string(names[i]) + " arrays hold integers only.");
        arrays[i].push_back(static_cast<int>(item.as<long long>()));
      }
      arrays[i].push_back(0);
      values[i] = reinterpret_cast<std::intptr_t>(arrays[i].data());
    } else {
      throw invalid_argument(std::string(names[i]) + " must be an integer, a string or an array of integers.");
    }
  }
  if (target == "mode") {
    const int result = mode.SendMsg(message, static_cast<int>(values[0]), static_cast<int>(values[1]), static_cast<int>(values[2]), static_cast<int>(values[3]));
    return Json(jsoncons::json_object_arg, {{"result", result}});
  }
  if (target == "window") {
    UIWindow* window = g_windowMgr.LookupWindow(static_cast<WindowId>(Int(arguments, "window", INT_MIN, INT_MAX)));
    if (!window) throw runtime_error("That window is not open; check game_windows.");
    const int result = window->SendMsg(nullptr, message, values[0], values[1], values[2], values[3]);
    return Json(jsoncons::json_object_arg, {{"result", result}});
  }
  if (target == "player") {
    if (!game) throw runtime_error("No game world is running; enter the game first.");
    Player(*game).SendMsg(nullptr, message, values[0], values[1], values[2], values[3], 0, 0);
    return Json(jsoncons::json_object_arg, {{"result", Json::null()}});
  }
  throw invalid_argument("target must be mode, window or player.");
}

Json RunForm(Tool tool, const Json& args) {
  if (tool == Tool::Windows) return Windows();
  const int id = Int(args, "window", INT_MIN);
  UIWindow* root = nullptr;
  for (auto* window : g_windowMgr.rendered) {
    if (window->geometry.id != id || window->geometry.visible == WINDOW_HIDDEN) continue;
    if (root) throw runtime_error("Ambiguous window ID.");
    root = window;
  }
  if (!root) throw runtime_error("No visible window with that ID.");
  switch (id) {
  case WID_PASSWORDWND: case WID_STOREPASSWORDINPUTWND: case WID_LOGINOTPWND:
  case WID_SECONDPASSWORDINPUTWND: case WID_SECONDPASSWORDEDITWND:
  case WID_CAPTCHAREGISTERWND: case WID_MACRODETECTORWND: case WID_CAPTCHAPREVIEWWND:
    throw runtime_error("Protected form requires manual input.");
  }
  auto* login = dynamic_cast<UILoginWnd*>(root);
  const auto secret = [login](UIEditCtrl* edit) { return edit->mask || (login && edit == login->passwordEdit); };
  const bool inspect = tool == Tool::Form;
  if (!inspect && (g_windowMgr.Top() || id == WID_NOTICECONFIRMWND || id == WID_SAYDIALOGWND ||
      dynamic_cast<UIMessageBox*>(root) || dynamic_cast<UINormalMB*>(root)))
    throw runtime_error("Use game_dialog_answer or the dedicated NPC command.");
  const auto path = inspect ? std::string() : Text(args, "control", 512);
  Json controls(jsoncons::json_array_arg);
  auto visit = [&](auto&& self, UIWindow& parent, const std::string& prefix) -> UIWindow* {
    unsigned index = 0;
    for (auto* child : parent.m_children) {
      const auto slot = index++;
      if (!child || child->geometry.visible == WINDOW_HIDDEN) continue;
      const auto key = prefix + std::to_string(slot);
      if (!inspect && key == path) return child;
      if (inspect) {
        Json item(jsoncons::json_object_arg, {{"control", key}, {"id", child->geometry.id}, {"class", typeid(*child).name()}});
        if (auto* edit = dynamic_cast<UIEditCtrl*>(child)) {
          item.insert_or_assign("editable", !secret(edit) && !edit->disabled);
          item.insert_or_assign("maximum", edit->maximum);
          if (!secret(edit)) item.insert_or_assign("text", Utf8(edit->Text()));
        } else if (auto* check = dynamic_cast<UICheckBox*>(child)) {
          item.insert_or_assign("checked", check->geometry.state == CHECKBOX_CHECKED);
          item.insert_or_assign("enabled", !check->m_disabled);
        } else if (auto* list = dynamic_cast<UIListBox*>(child)) {
          item.insert_or_assign("selected", list->selected);
          item.insert_or_assign("rows", list->lines.size());
        } else if (auto* button = dynamic_cast<UIButton*>(child)) {
          item.insert_or_assign("enabled", !button->Disabled());
          if (auto* bitmap = dynamic_cast<UIBitmapButton*>(button)) item.insert_or_assign("image", Utf8(bitmap->m_normalName));
        }
        controls.push_back(std::move(item));
      }
      if (!child->m_children.empty()) if (auto* found = self(self, *child, key + "/")) return found;
    }
    return nullptr;
  };
  auto* target = visit(visit, *root, "");
  if (inspect) return Json(jsoncons::json_object_arg, {{"window", id}, {"controls", std::move(controls)}});
  if (!target) throw runtime_error("Control not found; refresh game_form.");
  if (tool == Tool::FormSet) {
    auto* edit = dynamic_cast<UIEditCtrl*>(target);
    if (!edit || secret(edit) || edit->disabled) throw runtime_error("Not an editable, unmasked field.");
    const auto text = args.at("text").as_string_view().empty() ? std::string() : Text(args, "text", edit->maximum > 0 ? edit->maximum : 4096);
    const std::string previous = edit->Text();
    edit->SetText(text.c_str());
    if (text != edit->Text()) {
      edit->SetText(previous.c_str());
      throw invalid_argument("Field refused this value.");
    }
    return Ok();
  }
  if (tool == Tool::FormSelect) {
    auto* list = dynamic_cast<UIListBox*>(target);
    if (!list || list->lines.empty()) throw runtime_error("No selectable rows.");
    const int index = Int(args, "index", 0, list->lines.size() - 1);
    list->SendMsg(nullptr, UM_SETCURITEM, index, 0, 0, 0);
    if (list->selected != index) throw runtime_error("List refused selection.");
    return Ok();
  }
  if (tool == Tool::FormCheck) {
    auto* check = dynamic_cast<UICheckBox*>(target);
    if (!check || check->m_disabled || !check->parent || g_replayAnimationScaling) throw runtime_error("No enabled checkbox.");
    const int state = Bool(args, "checked", false) ? CHECKBOX_CHECKED : CHECKBOX_UNCHECKED;
    if (check->geometry.state != state) {
      check->SetChecked(state);
      if (check->m_notify) check->parent->SendMsg(check, UM_TOGGLEPUSH, check->m_message, 0, 0, 0);
    }
    return Ok();
  }
  if (login && target->geometry.id == ID_LOGIN) throw runtime_error("Use game_login for credentials.");
  auto* button = dynamic_cast<UIButton*>(target);
  if (!button || button->Disabled() || !button->parent || button->geometry.id != Int(args, "id", INT_MIN))
    throw runtime_error("No matching enabled button; refresh game_form.");
  auto* owner = button->parent;
  if (!g_windowMgr.WindowPolicy(3, owner->geometry.id)) throw runtime_error("Window does not accept commands.");
  if (button->geometry.id == ID_OK || button->geometry.id == ID_SEARCH) owner->RecordEditTexts();
  owner->SendMsg(button, UM_COMMAND, button->geometry.id, button->m_argument, 0, 0);
  return Json(jsoncons::json_object_arg, {{"submitted", true}});
}

Json RunAction(Tool tool, const Json& arguments, CGameMode& game) {
  switch (tool) {
#define GC_ACTION(handler, ...) case Tool::handler: return handler(game, arguments);
#include "Dedicated.inc"
#undef GC_ACTION
  case Tool::Actors: return Actors(game, arguments);
  case Tool::Inventory: return Inventory();
  case Tool::Character: return Character(game);
  case Tool::NpcDialog: return NpcDialog(game);
  case Tool::Social: return Social();
  case Tool::Trade: return Trade(game);
  case Tool::Move: return Move(game, arguments);
  case Tool::Attack: return Attack(game, arguments);
  case Tool::Stop: return Stop(game);
  case Tool::PickUp: return PickUp(game, arguments);
  case Tool::Talk: return Talk(game, arguments);
  case Tool::NpcNext: return NpcNext();
  case Tool::NpcChoose: return NpcChoose(arguments);
  case Tool::NpcInput: return NpcInput(arguments);
  case Tool::NpcClose: return NpcClose(game);
  case Tool::UseItem: return UseItem(game, arguments);
  case Tool::Equip: return Equip(game, arguments);
  case Tool::Unequip: return Unequip(game, arguments);
  case Tool::DropItem: return DropItem(game, arguments);
  case Tool::ItemInfo: return ItemInfo(arguments);
  case Tool::RaiseStat: return RaiseStat(game, arguments);
  case Tool::RaiseSkill: return RaiseSkill(game, arguments);
  case Tool::UseSkill: return UseSkill(game, arguments);
  case Tool::SetShortcut: return SetShortcut(arguments);
  case Tool::TradeRequest: return TradeRequest(game, arguments);
  case Tool::TradeRespond: return Respond(g_windowMgr.exchangeAcceptWnd, arguments, "No trade request is waiting for an answer.");
  case Tool::TradeAddItem: return TradeAddItem(game, arguments);
  case Tool::TradeAddZeny: return TradeAddZeny(game, arguments);
  case Tool::TradeLock: return TradeMessage(game, MM_CONCLUDE_EXCHANGE_ITEM);
  case Tool::TradeExecute: return TradeMessage(game, MM_EXEC_EXCHANGE_ITEM);
  case Tool::TradeCancel: return TradeMessage(game, MM_CANCEL_EXCHANGE_ITEM);
  case Tool::Follow: return Follow(game, arguments);
  case Tool::PartyCreate: return PartyCreate(game, arguments);
  case Tool::PartyInvite: return PartyInvite(game, arguments);
  case Tool::PartyLeave: return PartyLeave(game);
  case Tool::PartyRespond: return Respond(g_windowMgr.joinPartyAcceptWnd, arguments, "No party invitation is waiting for an answer.");
  case Tool::FriendAdd: return FriendAdd(arguments);
  case Tool::FriendRespond: return Respond(g_windowMgr.joinFriendAcceptWnd, arguments, "No friend request is waiting for an answer.");
  case Tool::Sit: return Sit(game, arguments);
  case Tool::Emote: return Emote(game, arguments);
  case Tool::OpenWindow: return OpenWindow(arguments);
  case Tool::AllyChat:
  case Tool::ClanChat:
  case Tool::PublicChat:
  case Tool::BattlefieldChat:
  case Tool::GuildChat:
  case Tool::PartyChat: return ChannelChat(game, tool, arguments);
  case Tool::Whisper: return Whisper(game, arguments);
  default: throw std::logic_error("Not a game action.");
  }
}

// game_wait: a window id, or a name game_open_window takes, is open and visible. CustomUI keeps the game's window
// existing and visible and draws its document while it is, so this also says the replacement is shown.
bool WindowShown(const Json& window) {
  if (window.is_string()) {
    const auto name = window.as_string_view();
    const auto* entry = std::find_if(std::begin(kWindows), std::end(kWindows), [&](const WindowCommand& w) { return name == w.name; });
    if (entry == std::end(kWindows)) {
      throw std::invalid_argument("window must be a window id or one of status, options, inventory, equipment, skills, quests, map, friends, guild, party, emotions.");
    }
    return IsOpen(entry->id);
  }
  return IsOpen(static_cast<WindowId>(window.as<int>()));
}

// game_wait: actors in sight with this name (exact, as game_actors lists it) and kind, living ones only.
unsigned CountActors(CGameMode& game, const std::string& name, const std::string& kind) {
  unsigned count = 0;
  for (CGameActor* actor : game.scene->actors) {
    if (actor->render.state == ST_DEAD || (!kind.empty() && kind != ActorKind(*actor))) continue;
    if (!name.empty() && Utf8(game.ActorName(actor->render.accountId)) != name) continue;
    ++count;
  }
  return count;
}
}
