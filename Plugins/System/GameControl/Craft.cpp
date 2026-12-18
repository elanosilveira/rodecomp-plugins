#include "ActionArgs.h"
#include "Contents/Actors/Pc.h"
#include "Contents/Items/EnchantMgr.h"
#include "Contents/Items/ItemType.h"
#include "Contents/RuneSystem/RuneSystem.h"
#include "Contents/World/World.h"
#include "Network/Connection/Connection.h"
#include "Network/Packets/PacketId.h"
#include "UI/Buttons/UIBasicButton.h"
#include "UI/Buttons/UICheckBox.h"
#include "UI/Edit/ItemFilterEnums.h"
#include "UI/Enchant/EnchantUI.h"
#include "UI/Items/MergeItemWnd.h"
#include "UI/Items/UIChangeMaterialWnd.h"
#include "UI/Items/UIEquipWnd.h"
#include "UI/Items/UIGradeEnchantWnd.h"
#include "UI/Items/UIItemIdentifyWnd.h"
#include "UI/Items/UIItemReformWnd.h"
#include "UI/Items/UIItemRepairWnd.h"
#include "UI/Items/UIItemSellWnd2.h"
#include "UI/Items/UIItemShopWnd2.h"
#include "UI/Items/UIItemWnd.h"
#include "UI/Items/UILapineScrollBar.h"
#include "UI/Items/UILapineUpgradeBoxWnd.h"
#include "UI/Items/UIMakeTargetListWnd.h"
#include "UI/Items/UIMakeTargetProcessWnd.h"
#include "UI/Items/UIMakeTargetResultWnd.h"
#include "UI/Items/UIRefiningWnd.h"
#include "UI/Items/UISwapEquipmentWnd.h"
#include "UI/Items/UIWeaponRefineWnd.h"
#include "UI/Lists/UIListBox.h"
#include "UI/SelectPackageItemBox/SelectPackageItemBox.h"
#include "UI/Window/UIEnums.h"
#include "UI/Window/UIWindowMgr.h"
#include "UI/Window/WindowId.h"
#include "UI/RuneSystem/UIRuneSystemWnd.h"
#include <timeapi.h>

namespace gamecontrol {
namespace {
  void LiveAction() {
    auto& connection = GetRagConnection();
    if (connection.m_replayMode || connection.NativeSocket() == INVALID_SOCKET || g_windowMgr.Top()) {
      throw runtime_error("Enter a live world and dismiss modal dialogs first.");
    }
  }

  template<class T> T& Require(T* window) {
    if (!window) throw runtime_error("The required window is not open; check game_craft_state.");
    LiveAction();
    return *window;
  }

  template<class T> T* Find(WindowId id) {
    return static_cast<T*>(g_windowMgr.LookupWindow(id));
  }

  Json Command(UIWindow& window, int button) {
    window.SendMsg(nullptr, UM_COMMAND, button, 0, 0, 0);
    return Ok();
  }

  unsigned Index(const Json& args, const char* key = "index") {
    return Int(args, key, 1, 0xFFFE);
  }

  const ITEM_INFO& Owned(unsigned index) {
    for (const auto& item : g_session.m_inventoryItems) {
      if (item.itemIndex == index && item.quantity > 0) return item;
    }
    throw runtime_error("Item no longer in inventory; check game_inventory.");
  }

  const ITEM_INFO& Current(const ITEM_INFO& target) {
    const auto& item = Owned(target.itemIndex);
    if (item.itemId != target.itemId || item.refiningLevel != target.refiningLevel || item.grade != target.grade ||
        !std::equal(std::begin(item.cards), std::end(item.cards), std::begin(target.cards))) {
      throw runtime_error("The listed item changed. Reopen this window.");
    }
    return item;
  }

  void Confirm(const Json& args) {
    if (!Bool(args, "confirm", false)) throw invalid_argument("Set confirm to true to proceed.");
  }

  Json Items(const auto& entries) {
    Json result(jsoncons::json_array_arg);
    for (const auto& item : entries) if (item.itemIndex) result.push_back(ItemJson(item));
    return result;
  }

  template<class T> int Row(const T& entries, const auto& key) {
    const auto it = std::find(entries.begin(), entries.end(), key);
    if (it == entries.end()) throw invalid_argument("Not in the open list; check game_craft_state.");
    return static_cast<int>(it - entries.begin());
  }

  Json ChooseRow(UIWindow& window, UIListBox* list, int row) {
    if (row >= list->LineCount()) throw runtime_error("Selection no longer available.");
    list->selected = row;
    return Command(window, ID_OK);
  }

  Json ChooseTarget(UIItemIdentifyWnd& window, unsigned index) {
    int row = 0;
    for (const auto& item : window.m_items) {
      if (item.itemIndex == index) {
        Current(item);
        window.m_selected = row;
        return Command(window, ID_OK);
      }
      ++row;
    }
    throw invalid_argument("Not a listed target; check game_craft_state.");
  }

  Json Production(const Json& args, bool arrows) {
    auto& w = Require(g_windowMgr.makingArrowListWnd);
    if ((w.listType == MAKING_ITEM_LIST_ARROW) != arrows) throw runtime_error("Wrong production list type.");
    const int id = Int(args, "item", 1);
    int row = 0;
    for (const auto& entry : w.m_items) {
      if (entry.GetItemId() == id) {
        w.m_selected = row;
        return Command(w, ID_OK);
      }
      ++row;
    }
    throw invalid_argument("Not in the open production list.");
  }

  Json IndexedChoices(const auto& w) {
    Json choices(jsoncons::json_array_arg);
    for (size_t i = 0; i < w.indices.size(); ++i) {
      choices.push_back(Json(jsoncons::json_object_arg, {{"index", w.indices[i]}, {"id", w.itemIds.at(i)}}));
    }
    return choices;
  }

  Json Requirements(const auto& materials) {
    Json list(jsoncons::json_array_arg);
    for (const auto& item : materials) {
      const int id = item.GetItemId();
      list.push_back(Json(jsoncons::json_object_arg, {{"id", id}, {"amount", item.quantity}, {"owned", g_session.GetInventoryItemCount(id)}}));
    }
    return list;
  }

  Json Ingredients(const auto& list) {
    Json items(jsoncons::json_array_arg);
    for (const auto* entry : list.items) {
      if (entry->item.itemIndex && entry->item.quantity > 0 && entry->geometry.visible) items.push_back(ItemJson(entry->item));
    }
    return items;
  }

  Json Preview(const UIItemReformWnd& w) {
    return Json(jsoncons::json_object_arg, {{"index", w.selectedItem->itemIndex}, {"result", w.resultItem.GetItemId()},
      {"refine", w.resultItem.refiningLevel}, {"materials", Requirements(w.materials)}, {"information", Utf8(w.information)},
      {"warning", Utf8(w.warning)}, {"available", !w.reformButton->Disabled()}});
  }
}

Json CraftState(CGameMode&, const Json&) {
  Json result(jsoncons::json_object_arg);
  if (auto* w = g_windowMgr.itemIdentifyWnd) result.insert_or_assign("identify", Items(w->m_items));
  if (auto* w = g_windowMgr.itemCompositionWnd) {
    result.insert_or_assign("card", Json(jsoncons::json_object_arg, {{"card", w->m_compositionState}, {"targets", Items(w->m_items)}}));
  }
  if (auto* w = g_windowMgr.itemRepairWnd) result.insert_or_assign("repair", IndexedChoices(*w));
  if (auto* w = g_windowMgr.weaponRefineWnd) result.insert_or_assign("weapon_refine", IndexedChoices(*w));
  if (auto* w = g_windowMgr.makingArrowListWnd) {
    Json choices(jsoncons::json_array_arg);
    for (const auto& item : w->m_items) choices.push_back(item.GetItemId());
    result.insert_or_assign(w->listType == MAKING_ITEM_LIST_ARROW ? "arrow_materials" : "production", std::move(choices));
  }
  if (auto* w = g_windowMgr.makeTargetListWnd) {
    Json ids(jsoncons::json_array_arg);
    for (int id : w->itemIds) ids.push_back(id);
    result.insert_or_assign("craft_targets", std::move(ids));
  }
  if (auto* w = g_windowMgr.makeTargetProcessWnd) {
    result.insert_or_assign("forge", Json(jsoncons::json_object_arg, {{"item", w->makeType}, {"materials", Items(w->materials)}}));
  }
  if (auto* w = g_windowMgr.makeTargetResultWnd) {
    result.insert_or_assign("craft_result", Json(jsoncons::json_object_arg, {{"item", w->makeType}, {"success", w->succeeded}}));
  }
  if (auto* w = Find<UIRefiningWnd>(WID_REFININGWND)) {
    Json options(jsoncons::json_array_arg);
    for (const auto& m : w->materials) {
      options.push_back(Json(jsoncons::json_object_arg, {{"id", m.itemId}, {"chance", int(m.successRate)}, {"zeny", m.cost}}));
    }
    result.insert_or_assign("refine", Json(jsoncons::json_object_arg, {{"state", w->state}, {"pending", !!w->requestPending},
      {"index", w->item.itemIndex}, {"materials", std::move(options)}, {"catalyst", w->catalystItemId}, {"amount", w->catalystCount},
      {"use_catalyst", !!w->catalystEnabled}, {"selected_row", w->selectedMaterial}, {"again", w->state >= REFINING_STATE_SUCCESS && !w->againButton->Disabled()}}));
  }
  if (auto* w = Find<UIGradeEnchantWnd>(WID_GRADEENCHANTWND)) {
    Json options(jsoncons::json_array_arg);
    for (const auto& m : w->materials) {
      options.push_back(Json(jsoncons::json_object_arg, {{"row", options.size()}, {"id", m.itemId}, {"amount", m.amount}, {"zeny", m.zeny},
        {"downgrade", m.downgradeAmount}, {"break_on_failure", !!m.breakOnFailure}}));
    }
    Json grade(jsoncons::json_object_arg, {{"state", w->state}, {"pending", !!w->requestPending}, {"index", w->item.itemIndex},
      {"materials", std::move(options)}, {"base_chance", w->baseSuccessRate}});
    if (w->item.itemIndex) grade.insert_or_assign("blessing", Json(jsoncons::json_object_arg, {{"id", w->info.blessingItemId},
      {"per_step", w->info.blessingStepAmount}, {"max_steps", w->info.maxBlessingSteps}, {"bonus", w->info.bonusPerStep}}));
    result.insert_or_assign("grade", std::move(grade));
  }
  if (auto* w = Find<CMergeItemWnd>(WID_MERGEITEMWND)) {
    Json entries(jsoncons::json_array_arg);
    for (auto* box : w->m_items) {
      if (box && !box->m_disabled) entries.push_back(Json(jsoncons::json_object_arg, {{"index", box->m_message}, {"id", w->ItemIdOf(box->m_message)}}));
    }
    result.insert_or_assign("merge", Json(jsoncons::json_object_arg, {{"minimum", w->m_minSelection}, {"items", std::move(entries)}}));
  }
  if (g_windowMgr.itemShopWnd2 && g_windowMgr.itemSellWnd2) {
    result.insert_or_assign("mix", Json(jsoncons::json_object_arg, {{"type", g_windowMgr.itemSellWnd2->shopId},
      {"available", Items(g_windowMgr.itemShopWnd2->items)}, {"staged", Items(g_windowMgr.itemSellWnd2->items)}}));
  }
  if (Find<UIChangeMaterialWnd>(WID_CHANGEMATERIALWND)) result.insert_or_assign("change_material", true);
  if (auto* w = Find<UIItemReformWnd>(WID_ITEMREFORMWND)) {
    result.insert_or_assign("reform", Items(w->list->items));
    if (w->selectedItem) result.insert_or_assign("preview", Preview(*w));
  }
  if (auto* w = Find<UILapineBoxWnd>(WID_LAPINEBOXWND)) {
    result.insert_or_assign("lapine", Json(jsoncons::json_object_arg, {{"available", Ingredients(*w->ingredientList)},
      {"requirements", Requirements(w->ingredientList->materials)}, {"slots", w->maxItems}, {"staged", Items(w->items)}, {"pending", !!w->waiting}}));
  }
  if (auto* w = Find<UILapineUpgradeBoxWnd>(WID_LAPINEUPGRADEBOXWND)) {
    result.insert_or_assign("lapine_upgrade", Json(jsoncons::json_object_arg, {{"available", Ingredients(*w->ingredientList)},
      {"index", w->item.itemIndex}, {"pending", !!w->waiting}}));
  }
  if (auto* w = Find<CUIEnchantUI>(WID_ENCHANTUI)) result.insert_or_assign("enchant", Items(w->targetList->data));
  if (auto* w = Find<CUISelectPackageItemBox>(WID_SELECTPACKAGEITEMBOX)) {
    Json choices(jsoncons::json_array_arg);
    for (const auto& entry : w->tabList->data) choices.push_back(Utf8(entry.name));
    result.insert_or_assign("package", Json(jsoncons::json_object_arg, {{"index", w->sourceIndex}, {"id", w->packageId}, {"choices", std::move(choices)}}));
  }
  return result;
}

Json IdentifyItem(CGameMode&, const Json& args) {
  const unsigned index = Index(args);
  if (Owned(index).identified) throw runtime_error("Item already identified.");
  return ChooseTarget(Require(g_windowMgr.itemIdentifyWnd), index);
}

Json IdentifyCancel(CGameMode&, const Json&) { return Command(Require(g_windowMgr.itemIdentifyWnd), ID_CANCEL); }

Json IdentifyMagnifier(CGameMode&, const Json& args) {
  auto& w = Require(g_windowMgr.itemWnd);
  const auto& item = Owned(Index(args));
  if (w.categoryFilter != INVENTORY_ITEM_TAB_EQUIPMENT || !item.IsEquipment() || item.identified || g_session.IsPetEgg(item.GetItemId()) ||
      std::none_of(w.items.begin(), w.items.end(), [&](const auto& shown) { return shown.itemIndex == item.itemIndex; })) {
    throw runtime_error("Show the unidentified equipment on the inventory equipment tab first.");
  }
  if (g_session.LookupClientItem(611, 0).quantity <= 0 && g_session.LookupClientItem(12325, 0).quantity <= 0) throw runtime_error("No magnifier.");
  // UIItemWnd::OnRBtnDown sends this directly, with no mode message.
  std::uint16_t packet[] = {ID_CZ_REQ_ONECLICK_ITEMIDENTIFY, static_cast<std::uint16_t>(item.itemIndex)};
  auto& connection = GetRagConnection();
  if (connection.GetPacketSize(packet[0]) != sizeof(packet) || !connection.Send(sizeof(packet), packet)) throw runtime_error("Identification request failed.");
  return Ok();
}

Json CardTargets(CGameMode& game, const Json& args) {
  LiveAction();
  const auto& card = Owned(Index(args));
  if (card.itemType != TYPE_CARD) throw invalid_argument("Select a card.");
  if (g_windowMgr.itemCompositionWnd) throw runtime_error("Finish or cancel the open card list first.");
  game.SendMsg(MM_REQ_ITEMCOMPOSITION_LIST, card.itemIndex, 0, 0, 0);
  return Ok();
}

Json CardInsert(CGameMode&, const Json& args) {
  auto& w = Require(g_windowMgr.itemCompositionWnd);
  const unsigned card = Index(args, "card");
  if (card != static_cast<unsigned>(w.m_compositionState) || Owned(card).itemType != TYPE_CARD) throw runtime_error("Wrong card for this list.");
  return ChooseTarget(w, Index(args));
}

Json CardCancel(CGameMode&, const Json&) { return Command(Require(g_windowMgr.itemCompositionWnd), ID_CANCEL); }

Json RepairItem(CGameMode&, const Json& args) {
  auto& w = Require(g_windowMgr.itemRepairWnd);
  const int index = Int(args, "index", 0, SHRT_MAX);
  if (std::none_of(w.entries.begin(), w.entries.end(), [&](const auto& entry) { return entry.index == index; })) throw invalid_argument("Not a repair target.");
  return ChooseRow(w, w.m_list, Row(w.indices, static_cast<unsigned>(index)));
}

Json RepairCancel(CGameMode&, const Json&) { return Command(Require(g_windowMgr.itemRepairWnd), ID_CANCEL); }

Json WeaponRefine(CGameMode&, const Json& args) {
  auto& w = Require(g_windowMgr.weaponRefineWnd);
  return ChooseRow(w, w.m_list, Row(w.indices, Int(args, "index")));
}

Json WeaponRefineCancel(CGameMode&, const Json&) { return Command(Require(g_windowMgr.weaponRefineWnd), ID_CANCEL); }
Json MakeArrows(CGameMode&, const Json& args) { return Production(args, true); }
Json MakeListedItem(CGameMode&, const Json& args) { return Production(args, false); }
Json MakeListCancel(CGameMode&, const Json&) { return Command(Require(g_windowMgr.makingArrowListWnd), ID_CANCEL); }

Json CraftChoose(CGameMode&, const Json& args) {
  auto& w = Require(g_windowMgr.makeTargetListWnd);
  if (g_windowMgr.makeTargetProcessWnd) throw runtime_error("Finish the current recipe first.");
  ChooseRow(w, w.m_list, Row(w.itemIds, Int(args, "item", 1)));
  return Json(jsoncons::json_object_arg, {{"ok", true}, {"awaiting_materials", g_windowMgr.makeTargetProcessWnd != nullptr}});
}

Json CraftAdd(CGameMode& game, const Json& args) {
  auto& w = Require(g_windowMgr.makeTargetProcessWnd);
  const unsigned index = Index(args);
  const auto& item = Owned(index);
  if (game.drag.source != DRAG_NONE || !item.IsForgeMaterial()) throw runtime_error("Finish dragging and choose a forging material.");
  for (auto& slot : w.materials) {
    if (!slot.itemIndex) {
      game.BeginDragItem(DRAG_ITEM_INVENTORY, item, 1, -1);
      w.DragAndDrop(0, 0, reinterpret_cast<std::intptr_t>(&game.drag));
      if (slot.itemIndex != index) throw runtime_error("This recipe rejected the material.");
      return Ok();
    }
  }
  throw runtime_error("All material slots are full.");
}

Json CraftRemove(CGameMode&, const Json& args) {
  auto& w = Require(g_windowMgr.makeTargetProcessWnd);
  const int id = Int(args, "item", 1);
  for (const auto& item : w.materials) {
    if (item.itemIndex && item.GetItemId() == id) {
      w.SendMsg(nullptr, UM_CLEAR_ITEM, reinterpret_cast<std::intptr_t>(item.itemId.c_str()), 0, 0, 0);
      return Ok();
    }
  }
  throw invalid_argument("This material is not staged.");
}

Json CraftSubmit(CGameMode&, const Json& args) {
  auto& w = Require(g_windowMgr.makeTargetProcessWnd);
  if (w.makeType != Int(args, "item", 1)) throw invalid_argument("Wrong recipe.");
  return Command(w, ID_OK);
}

Json CraftCancel(CGameMode&, const Json&) {
  if (auto* w = g_windowMgr.makeTargetProcessWnd) return Command(Require(w), ID_CANCEL);
  return Command(Require(g_windowMgr.makeTargetListWnd), ID_CANCEL);
}

Json CraftResultClose(CGameMode&, const Json&) { return Command(Require(g_windowMgr.makeTargetResultWnd), ID_OK); }

namespace {
  Json SelectGear(UIWindow& w, bool ready, const Json& args) {
    const auto& item = Owned(Index(args));
    if (!ready || !item.identified || !item.IsEquipment() || item.wearLocation || item.damaged || g_session.HasSwapEquipmentItem(item.itemIndex)) {
      throw runtime_error("Window busy or item is not available for enhancement.");
    }
    w.SendMsg(nullptr, UM_REFRESHITEM, item.itemIndex, 0, 0, 0);
    return Ok();
  }

  void CheckGear(const ITEM_INFO& target, const Json& args) {
    if (target.itemIndex != Index(args) || g_session.HasSwapEquipmentItem(target.itemIndex) || Current(target).damaged) {
      throw runtime_error("Equipment changed; select it again.");
    }
  }
}

Json RefineSelect(CGameMode&, const Json& args) {
  auto& w = Require(Find<UIRefiningWnd>(WID_REFININGWND));
  return SelectGear(w, !w.requestPending && (w.state == REFINING_STATE_WAIT || w.state == REFINING_STATE_READY), args);
}

Json RefineItem(CGameMode&, const Json& args) {
  auto& w = Require(Find<UIRefiningWnd>(WID_REFININGWND));
  if (w.requestPending || w.state != REFINING_STATE_READY) throw runtime_error("Refining window not ready.");
  CheckGear(w.item, args);
  const int id = Int(args, "material", 1);
  const auto it = std::find_if(w.materials.begin(), w.materials.end(), [&](const auto& m) { return m.itemId == id; });
  if (it == w.materials.end() || it - w.materials.begin() >= 5 || g_session.LookupClientItem(id, 0).quantity < 1 ||
      g_session.m_zeny < static_cast<long long>(it->cost)) throw runtime_error("Material not offered or insufficient materials or zeny.");
  const bool catalyst = Bool(args, "catalyst", false);
  if (catalyst && (w.materials.size() > 4 || w.catalystCount <= 0 || g_session.LookupClientItem(w.catalystItemId, 0).quantity < w.catalystCount)) {
    throw runtime_error("Protection catalyst unavailable.");
  }
  // UIRefiningWnd::SlotAt: four material slots followed by the catalyst.
  if (catalyst != !!w.catalystEnabled) w.OnLBtnUp(11 + 4 * 49, 55);
  const int slot = static_cast<int>(it - w.materials.begin());
  w.OnLBtnUp(11 + slot * 49, 55);
  if (w.selectedMaterial != slot || catalyst != !!w.catalystEnabled) throw runtime_error("Refining selection rejected.");
  Command(w, ID_OK);
  if (!w.requestPending) throw runtime_error("Refining request rejected.");
  return Ok();
}

Json RefineAgain(CGameMode&, const Json& args) {
  auto& w = Require(Find<UIRefiningWnd>(WID_REFININGWND));
  if (w.requestPending || w.state < REFINING_STATE_SUCCESS || w.againButton->Disabled() ||
      static_cast<size_t>(w.selectedMaterial) >= w.materials.size()) throw runtime_error("Repeat refining unavailable.");
  CheckGear(w.item, args);
  const auto& m = w.materials[w.selectedMaterial];
  if (m.itemId != Int(args, "material", 1) || !Has(args, "catalyst") || !!w.catalystEnabled != Bool(args, "catalyst", false)) {
    throw invalid_argument("Retained material or protection changed.");
  }
  if (g_session.m_zeny < static_cast<long long>(m.cost) || g_session.LookupClientItem(m.itemId, 0).quantity < 1 ||
      (w.catalystEnabled && g_session.LookupClientItem(w.catalystItemId, 0).quantity < w.catalystCount)) throw runtime_error("Insufficient zeny or materials.");
  Command(w, REFINING_BUTTON_AGAIN);
  if (!w.requestPending) throw runtime_error("Repeat refining rejected.");
  return Ok();
}

Json RefineReturn(CGameMode&, const Json&) {
  auto& w = Require(Find<UIRefiningWnd>(WID_REFININGWND));
  if (w.requestPending || w.state < REFINING_STATE_SUCCESS || w.returnButton->Disabled()) throw runtime_error("No completed refining result.");
  return Command(w, REFINING_BUTTON_RETURN);
}

Json RefineClose(CGameMode&, const Json&) {
  auto& w = Require(Find<UIRefiningWnd>(WID_REFININGWND));
  if (w.requestPending || w.state == REFINING_STATE_PROCESS) throw runtime_error("Refining in progress.");
  return Command(w, ID_CANCEL);
}

Json GradeSelect(CGameMode&, const Json& args) {
  auto& w = Require(Find<UIGradeEnchantWnd>(WID_GRADEENCHANTWND));
  return SelectGear(w, !w.requestPending && (w.state == GRADEENCHANT_STATE_EMPTY || w.state == GRADEENCHANT_STATE_READY), args);
}

Json GradeEnchant(CGameMode&, const Json& args) {
  Confirm(args);
  auto& w = Require(Find<UIGradeEnchantWnd>(WID_GRADEENCHANTWND));
  if (w.state != GRADEENCHANT_STATE_READY || w.requestPending || !w.baseSuccessRate) throw runtime_error("Grade enchantment not ready.");
  CheckGear(w.item, args);
  const int row = Int(args, "row", 0, 2);
  if (static_cast<size_t>(row) >= w.materials.size()) throw invalid_argument("No such material row.");
  const auto& m = w.materials[row];
  const int steps = Int(args, "steps", 0, w.info.maxBlessingSteps);
  const long long amount = static_cast<long long>(steps) * w.info.blessingStepAmount;
  if (g_session.m_zeny < m.zeny || g_session.LookupClientItem(m.itemId, 0).quantity < m.amount ||
      (steps && (amount <= 0 || w.info.blessingItemId <= 0 || g_session.LookupClientItem(w.info.blessingItemId, 0).quantity < amount))) {
    throw runtime_error("Insufficient grade materials, blessings or zeny.");
  }
  // The client divides by blessingStepAmount even when sending an unassisted request.
  if (w.info.blessingStepAmount <= 0) throw runtime_error("Invalid grade material data; select the item again.");
  w.selectedMaterial = row;
  w.blessingAmount = static_cast<int>(amount);
  w.protect = 0;
  w.Invalidate();
  Command(w, ID_OK);
  if (!w.requestPending) throw runtime_error("Grade enchantment cancelled or rejected.");
  return Ok();
}

Json GradeClose(CGameMode&, const Json&) {
  auto& w = Require(Find<UIGradeEnchantWnd>(WID_GRADEENCHANTWND));
  if (w.requestPending) throw runtime_error("Grade request pending.");
  return Command(w, ID_CANCEL);
}

Json MergeItems(CGameMode&, const Json& args) {
  auto& w = Require(Find<CMergeItemWnd>(WID_MERGEITEMWND));
  if (!Has(args, "indices") || !args.at("indices").is_array()) throw invalid_argument("Provide inventory indices.");
  const auto& ids = args.at("indices");
  if (ids.size() < w.m_minSelection || ids.size() > w.m_items.size()) throw invalid_argument("Invalid merge count.");
  std::vector<UICheckBox*> selected;
  selected.reserve(ids.size());
  int type = 0;
  for (const auto& value : ids.array_range()) {
    if (!value.is_uint64() || value.as<std::uint64_t>() > SHRT_MAX) throw invalid_argument("Invalid merge index.");
    const int index = value.as<int>();
    const auto it = std::find_if(w.m_items.begin(), w.m_items.end(), [&](auto* box) { return box && box->m_message == index && !box->m_disabled; });
    if (it == w.m_items.end() || std::find(selected.begin(), selected.end(), *it) != selected.end()) throw invalid_argument("Missing or duplicate merge entry.");
    const int id = Owned(index).GetItemId();
    if (type && type != id) throw invalid_argument("Only matching stacks can be merged.");
    type = id;
    selected.push_back(*it);
  }
  for (auto* box : w.m_items) {
    if (box) box->SetChecked(std::find(selected.begin(), selected.end(), box) != selected.end());
  }
  for (auto* box : w.m_items) {
    if (box && !!box->geometry.state != (std::find(selected.begin(), selected.end(), box) != selected.end())) throw runtime_error("Merge selection changed.");
  }
  if (!w.RequestMerge()) throw runtime_error("Merge rejected.");
  return Ok();
}

Json MergeCancel(CGameMode&, const Json&) { return Command(Require(Find<CMergeItemWnd>(WID_MERGEITEMWND)), ID_CANCEL); }

namespace {
  // ReceiveTradeItemFilter builds a dedicated pair of windows. Their backing lists are shared with other NPC
  // dialogs; never operate on those lists outside this specific pair.
  UIItemSellWnd2& MixWindow(CGameMode& game) {
    LiveAction();
    if (!g_windowMgr.itemShopWnd2 || !g_windowMgr.itemShopWnd2->interactionDisabled || !g_windowMgr.itemSellWnd2 ||
        g_windowMgr.LookupWindow(WID_EXCHANGEUI) || game.drag.source != DRAG_NONE) throw runtime_error("No active skill mixing list or drag in progress.");
    return *g_windowMgr.itemSellWnd2;
  }

  Json MoveIngredient(CGameMode& game, const Json& args, bool add) {
    auto& basket = MixWindow(game);
    auto& choices = *g_windowMgr.itemShopWnd2;
    const auto& source = add ? choices.items : basket.items;
    const unsigned index = Index(args);
    const auto it = std::find_if(source.begin(), source.end(), [&](const auto& entry) { return entry.itemIndex == index; });
    if (it == source.end() || it->quantity <= 0) throw invalid_argument("Ingredient not in the source list.");
    const int amount = Has(args, "amount") ? Int(args, "amount", 1, it->quantity) : add ? 1 : it->quantity;
    const int before = g_session.GetStorageItemNum(index);
    if (add) {
      const auto& item = Owned(index);
      if (item.itemId != it->itemId || item.quantity - before < amount) throw runtime_error("Ingredient changed.");
    }
    game.BeginDragItem(add ? DRAG_ITEM_NPC_SHOP : DRAG_ITEM_SELL, *it, amount, -1);
    if (add) basket.SendMsg(nullptr, UM_DROP, 0, 0, 0, 0);
    else choices.SendMsg(nullptr, UM_DROP, 1, 0, 0, 0);
    if (g_session.GetStorageItemNum(index) != before + (add ? amount : -amount)) throw runtime_error("Ingredient transfer rejected.");
    return Ok();
  }
}

Json MixAdd(CGameMode& game, const Json& args) { return MoveIngredient(game, args, true); }
Json MixRemove(CGameMode& game, const Json& args) { return MoveIngredient(game, args, false); }
Json MixCancel(CGameMode& game, const Json&) { return Command(MixWindow(game), ID_CANCEL); }

Json MixSubmit(CGameMode& game, const Json&) {
  auto& w = MixWindow(game);
  if (g_session.m_storageItems.empty() || g_session.m_storageItems.size() > (0x800 - 12) / 4) throw runtime_error("Empty or oversized ingredient list.");
  for (const auto& item : g_session.m_storageItems) {
    const auto& owned = Owned(item.itemIndex);
    if (owned.itemId != item.itemId || item.quantity <= 0 || item.quantity > SHRT_MAX || owned.quantity < item.quantity) throw runtime_error("Staged ingredient changed.");
  }
  return Command(w, ID_OK);
}

Json MaterialRecipes(CGameMode&, const Json&) {
  auto& list = *Require(Find<UIChangeMaterialWnd>(WID_CHANGEMATERIALWND)).itemList;
  Json recipes(jsoncons::json_array_arg);
  for (const int index : list.m_items) {
    const auto& recipe = list.m_entries.at(index);
    Json materials(jsoncons::json_array_arg), products(jsoncons::json_array_arg);
    for (const auto& m : recipe.materials) materials.push_back(Json(jsoncons::json_object_arg, {{"id", m.itemId}, {"amount", m.count}}));
    for (const auto& p : recipe.results) products.push_back(Json(jsoncons::json_object_arg, {{"id", p.itemId}, {"amount", p.count}, {"rate", p.rate}}));
    recipes.push_back(Json(jsoncons::json_object_arg, {{"row", recipes.size()}, {"available", !!recipe.state},
      {"materials", std::move(materials)}, {"products", std::move(products)}}));
  }
  return recipes;
}

Json ChangeMaterial(CGameMode&, const Json& args) {
  auto& w = Require(Find<UIChangeMaterialWnd>(WID_CHANGEMATERIALWND));
  auto& list = *w.itemList;
  const int row = Int(args, "row");
  if (static_cast<size_t>(row) >= list.m_items.size()) throw invalid_argument("Unknown recipe row.");
  const auto& recipe = list.m_entries.at(list.m_items[row]);
  if (!recipe.state || recipe.results.front().itemId != Int(args, "item", 1)) throw runtime_error("Recipe unavailable or result changed.");
  for (const auto& m : recipe.materials) {
    if (g_session.LookupClientItem(m.itemId, 1).quantity < m.count) throw runtime_error("Not enough materials.");
  }
  list.SetSelectedIndex(row);
  if (w.m_button->Disabled()) throw runtime_error("Recipe disabled.");
  Command(w, ID_OK);
  if (!w.m_button->Disabled()) throw runtime_error("Change Material request rejected.");
  return Ok();
}

Json MaterialClose(CGameMode&, const Json&) { return Command(Require(Find<UIChangeMaterialWnd>(WID_CHANGEMATERIALWND)), ID_CLOSE); }

Json ReformSelect(CGameMode&, const Json& args) {
  auto& w = Require(Find<UIItemReformWnd>(WID_ITEMREFORMWND));
  const unsigned index = Index(args);
  for (auto& target : w.list->items) {
    if (target.itemIndex == index) {
      Current(target);
      w.list->selectedIndex = static_cast<unsigned>(&target - w.list->items.data());
      w.SendMsg(nullptr, UM_COMMAND, ID_SELECT_ITEM, reinterpret_cast<std::intptr_t>(&target), 0, 0);
      w.list->Invalidate();
      if (!w.resultIcon->item) throw runtime_error("Reform preview unavailable.");
      return Preview(w);
    }
  }
  throw invalid_argument("Not a reform target.");
}

Json ReformItem(CGameMode&, const Json& args) {
  auto& w = Require(Find<UIItemReformWnd>(WID_ITEMREFORMWND));
  if (!w.selectedItem || !w.resultIcon->item || !w.reformItem.GetItemId() || w.reformButton->Disabled() ||
      w.selectedItem->itemIndex != Index(args) || w.resultItem.GetItemId() != Int(args, "item", 1)) throw runtime_error("Reform selection unavailable or changed.");
  Current(*w.selectedItem);
  for (const auto& m : w.materials) if (g_session.GetInventoryItemCount(m.GetItemId()) < m.quantity) throw runtime_error("Missing reform materials.");
  return Command(w, ID_OK);
}

Json ReformClose(CGameMode&, const Json&) { return Command(Require(Find<UIItemReformWnd>(WID_ITEMREFORMWND)), ID_CLOSE); }

namespace {
  template<class T> T& IdleBox(WindowId id) {
    auto& w = Require(Find<T>(id));
    if (w.waiting) throw runtime_error("Lapine request pending.");
    return w;
  }

  UILapineBoxWnd& CombineBox() { return IdleBox<UILapineBoxWnd>(WID_LAPINEBOXWND); }
  UILapineUpgradeBoxWnd& UpgradeBox() { return IdleBox<UILapineUpgradeBoxWnd>(WID_LAPINEUPGRADEBOXWND); }
}

Json LapineAdd(CGameMode&, const Json& args) {
  auto& w = CombineBox();
  const unsigned index = Index(args);
  const auto count = w.items.size();
  if (static_cast<int>(count) >= w.maxItems || std::any_of(w.items.begin(), w.items.end(), [&](const auto& item) { return item.itemIndex == index; })) {
    throw runtime_error("Combination full or ingredient already staged.");
  }
  for (auto* entry : w.ingredientList->items) {
    if (entry->item.itemIndex == index && !entry->insufficient && entry->geometry.visible && Current(entry->item).quantity >= entry->quantity) {
      entry->OnLBtnDblClk(0, 0);
      if (w.items.size() == count || w.items.back().itemIndex != index) throw runtime_error("Ingredient rejected.");
      return Ok();
    }
  }
  throw invalid_argument("Not an available ingredient.");
}

Json LapineRemove(CGameMode&, const Json& args) {
  auto& w = CombineBox();
  const unsigned index = Index(args);
  if (std::none_of(w.items.begin(), w.items.end(), [&](const auto& item) { return item.itemIndex == index; }) ||
      !w.ingredientList->AddIngredient(index)) throw runtime_error("Cannot return this ingredient.");
  w.SendMsg(&w, UM_DECITEM, index, 0, 0, 0);
  return Ok();
}

Json LapineCombine(CGameMode&, const Json&) {
  auto& w = CombineBox();
  if (w.items.empty() || static_cast<int>(w.items.size()) != w.maxItems) throw runtime_error("Fill all combination slots first.");
  for (const auto& item : w.items) if (Current(item).quantity < item.quantity) throw runtime_error("Missing staged ingredient.");
  return Command(w, ID_LAPINE_COMBINE_ITEMS);
}

Json LapineClose(CGameMode&, const Json&) { return Command(CombineBox(), ID_CLOSE); }

Json LapineUpgradeSelect(CGameMode&, const Json& args) {
  auto& w = UpgradeBox();
  if (w.item.itemIndex) throw runtime_error("Remove the current target first.");
  const unsigned index = Index(args);
  Owned(index);
  w.SendMsg(&w, UM_ADDITEM, index, 0, 0, 0);
  if (w.item.itemIndex != index) throw runtime_error("Not an eligible upgrade target.");
  return Ok();
}

Json LapineUpgradeRemove(CGameMode&, const Json&) {
  auto& w = UpgradeBox();
  if (!w.item.itemIndex) throw runtime_error("No selected target.");
  w.SendMsg(&w, UM_DECITEM, w.item.itemIndex, 0, 0, 0);
  return Ok();
}

Json LapineUpgrade(CGameMode&, const Json& args) {
  auto& w = UpgradeBox();
  if (w.item.itemIndex != Index(args)) throw runtime_error("Wrong upgrade target.");
  Current(w.item);
  return Command(w, ID_LAPINE_START_UPGRADE);
}

Json LapineUpgradeClose(CGameMode&, const Json&) { return Command(UpgradeBox(), ID_CLOSE); }

namespace {
  CUIEnchantUI& EnchantWindow() {
    auto& w = Require(Find<CUIEnchantUI>(WID_ENCHANTUI));
    if (!w.enchantInfo || !w.CanHitTest()) throw runtime_error("Enchantment window busy.");
    return w;
  }

  const ITEM_INFO& EnchantTarget(CUIEnchantUI& w, const Json& args) {
    const unsigned index = Int(args, "index", 1, SHRT_MAX);
    for (const auto& target : w.targetList->data) {
      if (target.itemIndex == index && !g_session.HasSwapEquipmentItem(index)) return Current(target);
    }
    throw invalid_argument("Not an available enchantment target.");
  }

  int EmptySlot(const EnchantInfo& info, const ITEM_INFO& item) {
    for (int slot : info.slots) if (slot >= 0 && slot < 4 && !item.cards[slot]) return slot;
    return -1;
  }

  bool Affordable(const EnchantPerfectInfo& cost) {
    if (static_cast<std::uint64_t>(g_session.m_zeny) < cost.cost) return false;
    for (const auto& [id, count] : cost.materials) if (g_session.GetInventoryItemCount(id) < count) return false;
    return true;
  }

  Json Price(const EnchantPerfectInfo& cost) {
    Json materials(jsoncons::json_array_arg);
    for (const auto& [id, count] : cost.materials) materials.push_back(Json(jsoncons::json_object_arg, {{"id", id}, {"amount", count}}));
    return Json(jsoncons::json_object_arg, {{"zeny", cost.cost}, {"materials", std::move(materials)}, {"affordable", Affordable(cost)}});
  }

  Json PerfectOptions(const auto& options) {
    Json results(jsoncons::json_array_arg);
    for (const auto& [id, cost] : options) {
      Json entry = Price(cost);
      entry.insert_or_assign("item", id);
      results.push_back(std::move(entry));
    }
    return results;
  }

  bool CanReset(const EnchantInfo& info, const ITEM_INFO& item) {
    return info.resetEnabled && std::any_of(info.slots.begin(), info.slots.end(), [&](int slot) { return slot >= 0 && slot < 4 && item.cards[slot]; });
  }

  enum class EnchantKind { Random, Perfect, UpgradeRandom, UpgradePerfect, Reset };

  // Same option tables as CUIEnchantPage::LoadEnchantList. Resolve the requested item against the live target list,
  // not a recycled visible list-row widget. The manager owns the pending request and result processing.
  Json RequestEnchant(const Json& args, EnchantKind kind) {
    auto& w = EnchantWindow();
    const auto& item = EnchantTarget(w, args);
    const auto& info = *w.enchantInfo;
    if (g_session.m_maxWeight <= 0 || 100LL * g_session.m_weight >= 70LL * g_session.m_maxWeight) throw runtime_error("Enchanting requires less than 70% weight.");
    auto& mgr = *CEnchantMgr::GetInstance();
    const auto index = static_cast<std::int16_t>(item.itemIndex);
    if (kind == EnchantKind::Reset) {
      if (!CanReset(info, item) || !Affordable(info.reset)) throw runtime_error("Reset unavailable or too expensive.");
      mgr.RequestResetEnchant(w.group, index);
    } else {
      const bool upgrade = kind == EnchantKind::UpgradeRandom || kind == EnchantKind::UpgradePerfect;
      const auto slot = static_cast<std::int16_t>(upgrade ? Int(args, "slot", 0, 3) : EmptySlot(info, item));
      const auto option = info.options.find(slot);
      if (slot < 0 || option == info.options.end() || (upgrade && !item.cards[slot])) throw runtime_error("Slot unavailable.");
      const auto& options = option->second;
      if (kind == EnchantKind::Random) {
        if (!options.enchants.count(item.grade) || !Affordable(options.require)) throw runtime_error("Random enchantment unavailable or too expensive.");
        mgr.RequestRandomEnchant(w.group, index, slot);
      } else if (kind == EnchantKind::UpgradeRandom) {
        const auto choice = options.randomUpgrades.find(item.cards[slot]);
        if (choice == options.randomUpgrades.end() || !Affordable(choice->second.require)) throw runtime_error("Random upgrade unavailable or too expensive.");
        mgr.RequestUpgradeRandomEnchant(w.group, index, slot);
      } else {
        const int id = Int(args, "item", 1);
        const auto* choices = &options.perfectEnchants;
        if (upgrade) {
          const auto base = options.perfectUpgrades.find(item.cards[slot]);
          if (base == options.perfectUpgrades.end()) throw runtime_error("No upgrades for that slot.");
          choices = &base->second;
        }
        const auto choice = choices->find(id);
        if (choice == choices->end() || !Affordable(choice->second)) throw runtime_error("Enchantment unavailable or too expensive.");
        if (!upgrade) mgr.RequestPerfectEnchant(w.group, index, slot, id);
        else if (options.isUpgrade) mgr.RequestUpgradeEnchant(w.group, index, slot);
        else mgr.RequestUpgradePerfectEnchant(w.group, index, slot, id);
      }
    }
    if (!mgr.m_inputBlocked) throw runtime_error("Enchantment request rejected.");
    return Ok();
  }
}

Json EnchantOptions(CGameMode&, const Json& args) {
  auto& w = EnchantWindow();
  const auto& item = EnchantTarget(w, args);
  const auto& info = *w.enchantInfo;
  const int empty = EmptySlot(info, item);
  Json result(jsoncons::json_object_arg, {{"caution", Utf8(info.caution)}});
  if (CanReset(info, item)) result.insert_or_assign("reset", Price(info.reset));
  Json slots(jsoncons::json_array_arg);
  for (const auto& [slot, options] : info.options) {
    if (slot >= 4) continue;
    const int base = item.cards[slot];
    if (!base && static_cast<int>(slot) != empty) continue;
    Json row(jsoncons::json_object_arg, {{"slot", slot}, {"current", base}});
    if (base) {
      const auto random = options.randomUpgrades.find(base);
      if (random != options.randomUpgrades.end()) row.insert_or_assign("random_upgrade", Price(random->second.require));
      const auto perfect = options.perfectUpgrades.find(base);
      if (perfect != options.perfectUpgrades.end()) row.insert_or_assign("perfect_upgrades", PerfectOptions(perfect->second));
    } else {
      if (options.enchants.count(item.grade)) row.insert_or_assign("random", Price(options.require));
      row.insert_or_assign("perfect", PerfectOptions(options.perfectEnchants));
    }
    slots.push_back(std::move(row));
  }
  result.insert_or_assign("slots", std::move(slots));
  return result;
}

Json EnchantRandom(CGameMode&, const Json& args) { return RequestEnchant(args, EnchantKind::Random); }
Json EnchantPerfect(CGameMode&, const Json& args) { return RequestEnchant(args, EnchantKind::Perfect); }
Json EnchantUpgradeRandom(CGameMode&, const Json& args) { return RequestEnchant(args, EnchantKind::UpgradeRandom); }
Json EnchantUpgradePerfect(CGameMode&, const Json& args) { return RequestEnchant(args, EnchantKind::UpgradePerfect); }
Json EnchantReset(CGameMode&, const Json& args) { return RequestEnchant(args, EnchantKind::Reset); }

Json EnchantClose(CGameMode&, const Json&) {
  EnchantWindow();
  CloseEnchantWindow();
  return Ok();
}

Json PackageChoose(CGameMode& game, const Json& args) {
  auto& w = Require(Find<CUISelectPackageItemBox>(WID_SELECTPACKAGEITEMBOX));
  const unsigned index = Index(args);
  if (static_cast<unsigned>(w.sourceIndex) != index || Owned(index).GetItemId() != w.packageId || game.waitingUseItemAck) throw runtime_error("Package changed or item use pending.");
  const int choice = Int(args, "choice");
  if (static_cast<size_t>(choice) >= w.tabList->data.size()) throw invalid_argument("Unknown package choice.");
  if (w.okButton->disabled || !w.okButton->onClick) throw runtime_error("Package selection disabled.");
  w.tabList->selected = choice;
  auto selected = w.tabList->data.begin();
  std::advance(selected, choice);
  w.tabList->onSelect(nullptr, *selected);
  w.tabList->Invalidate();
  // The registered callback runs CUISelectPackageItemBox::OnOk, including its confirmation.
  w.okButton->onClick();
  if (!game.waitingUseItemAck) throw runtime_error("Package use cancelled or rejected.");
  return Ok();
}

Json PackageClose(CGameMode&, const Json&) {
  Require(Find<CUISelectPackageItemBox>(WID_SELECTPACKAGEITEMBOX));
  if (!g_windowMgr.CloseWindow(WID_SELECTPACKAGEITEMBOX)) throw runtime_error("Cannot close package window.");
  return Ok();
}

namespace {
  void CheckSwap(CGameMode& game) {
    LiveAction();
    if (game.isPlayerDead || game.IsMenuWindowOpen() || g_windowMgr.LookupWindow(WID_EXCHANGEUI) || g_windowMgr.merchantItemMyShopWnd ||
        g_windowMgr.merchantItemPurchaseWnd || g_windowMgr.merchantShopMakeWnd || game.scene->player->actorWindows[3] ||
        g_windowMgr.sayDialogWnd || g_windowMgr.choose3Wnd) throw runtime_error("Cannot change alternate equipment right now.");
  }

  unsigned SwapDelay() {
    const unsigned elapsed = timeGetTime() - g_session.m_swapEquipmentTick;
    return elapsed >= 10000 ? 0 : 10000 - elapsed;
  }

  template<class Callback> bool Alternate(Callback visit) {
    for (int slot = 0; slot < 10; ++slot) {
      const auto& a = g_session.swapCostumeItems[slot];
      const auto& b = g_session.swapEquippedItems[slot];
      if (a.itemIndex && a.quantity > 0 && visit(a, slot, 0)) return true;
      if (b.itemIndex && b.quantity > 0 && visit(b, slot, 1)) return true;
    }
    if (g_session.swapArrowIndex) {
      const auto ammo = g_session.GetSwapCostumeItem(15);
      if (ammo.itemIndex && ammo.quantity > 0) return visit(ammo, 15, 0);
    }
    return false;
  }
}

Json SwapState(CGameMode&, const Json&) {
  Json items(jsoncons::json_array_arg);
  Alternate([&](const ITEM_INFO& item, int slot, int page) {
    Json entry = ItemJson(item);
    entry.insert_or_assign("slot", slot);
    entry.insert_or_assign("page", page + 1);
    items.push_back(std::move(entry));
    return false;
  });
  return Json(jsoncons::json_object_arg, {{"items", std::move(items)}, {"cooldown_ms", SwapDelay()}, {"panel", !!g_session.m_swapEquipmentMode}});
}

Json SwapWindow(CGameMode&, const Json& args) {
  auto& w = Require(g_windowMgr.equipWnd);
  const bool open = Bool(args, "open", true);
  if (!w.swapButton || w.swapButton->Disabled()) throw runtime_error("Swap panel unavailable.");
  if (open != (w.swapWindow && w.swapWindow->geometry.state)) {
    if (open) w.SendMsg(w.swapButton, UM_COMMAND, ID_SWAP_EQUIPMENT, 0, 0, 0);
    else Command(*w.swapWindow, ID_CANCEL);
  }
  if (open != (w.swapWindow && w.swapWindow->geometry.state)) throw runtime_error("Could not change the swap panel.");
  return Ok();
}

Json SwapAdd(CGameMode& game, const Json& args) {
  CheckSwap(game);
  const auto& item = Owned(Index(args));
  const bool ammo = item.itemType == TYPE_ARROW || item.itemType == TYPE_AMMO || item.itemType == TYPE_THROWWEAPON || item.itemType == TYPE_CANNONBALL;
  if ((!ammo && (!item.IsEquipment() || item.wearLocation)) || !item.location || !item.identified || item.damaged ||
      g_session.HasSwapEquipmentItem(item.itemIndex) || item.itemIndex == g_session.swapArrowIndex) throw runtime_error("Item unavailable or already registered.");
  const auto previous = game.waitingWearEquipAck;
  if (timeGetTime() - previous < 2000U) throw runtime_error("Wait for the previous equipment request.");
  game.SendMsg(MM_WEAR_SWAP_EQUIP, item.itemIndex, item.location, 0, 0);
  if (game.waitingWearEquipAck == previous) throw runtime_error("Client rejected alternate equipment.");
  return Ok();
}

Json SwapRemove(CGameMode& game, const Json& args) {
  CheckSwap(game);
  const unsigned index = Index(args);
  if (!Alternate([&](const ITEM_INFO& item, int slot, int page) {
    if (item.itemIndex != index) return false;
    game.SendMsg(MM_TAKE_OFF_SWAP_EQUIP, slot, page, 0, 0);
    return true;
  })) throw invalid_argument("Item not in alternate set.");
  return Ok();
}

Json SwapItem(CGameMode& game, const Json& args) {
  CheckSwap(game);
  if (SwapDelay()) throw runtime_error("Equipment swap on cooldown.");
  const unsigned index = Index(args);
  const auto swap = [&](const ITEM_INFO& item, int, int) {
    if (item.itemIndex != index || item.quantity <= 0) return false;
    game.SendMsg(MM_SWAP_EQUIPMENT_BY_INDEX, reinterpret_cast<std::intptr_t>(&item), 0, 0, 0);
    return true;
  };
  if (Alternate(swap)) return Ok();
  for (const auto* slots : {&g_session.equippedItems, &g_session.costumeItems}) {
    for (const auto& item : *slots) if (swap(item, 0, 0)) return Ok();
  }
  throw invalid_argument("Not equipped or in the alternate set.");
}

Json SwapEquipment(CGameMode& game, const Json&) {
  CheckSwap(game);
  if (SwapDelay()) throw runtime_error("Equipment swap on cooldown.");
  if (!Alternate([](const ITEM_INFO&, int, int) { return true; })) throw runtime_error("Alternate equipment set is empty.");
  game.SendMsg(MM_SWAP_EQUIPMENT, 0, 0, 0, 0);
  return Ok();
}

namespace {
  UIRuneSystemWnd& Runes(bool throttle = false) {
    auto& w = Require(Find<UIRuneSystemWnd>(WID_RUNESYSTEMWND));
    if (g_runeSystemMgr->m_requestPending) throw runtime_error("Rune request pending.");
    if (throttle && w.m_nextTick >= timeGetTime()) throw runtime_error("Rune System cooldown active.");
    return w;
  }

  Json RuneCost(int list) {
    const auto it = g_runeSystemMgr->m_itemLists.find(list);
    if (it == g_runeSystemMgr->m_itemLists.end()) return Json::null();
    Json materials(jsoncons::json_array_arg);
    for (const auto& [id, amount] : it->second) materials.push_back(Json(jsoncons::json_object_arg, {{"id", id}, {"amount", amount}}));
    return materials;
  }

  Json RuneEntry(const RuneData& rune) {
    Json entry(jsoncons::json_object_arg, {{"id", rune.m_id}, {"tag", rune.m_tagId}, {"name", Utf8(rune.m_name)}, {"active", !!rune.m_active}});
    if (!rune.m_active) entry.insert_or_assign("activation", RuneCost(rune.m_activeType));
    if (rune.m_kind == 0) {
      const auto& set = static_cast<const RuneSetData&>(rune);
      Json slots(jsoncons::json_array_arg);
      for (const auto* slot : set.m_slots) if (slot) slots.push_back(slot->m_id);
      entry.insert_or_assign("runes", std::move(slots));
      entry.insert_or_assign("grade", set.m_grade);
      entry.insert_or_assign("reward_step", set.m_rewardStep);
      if (set.m_active && set.m_grade < 15) entry.insert_or_assign("upgrade", RuneCost(set.GetGradeValue()));
    }
    return entry;
  }

  RuneData& SelectRune(UIRuneSystemWnd& w, const Json& args, bool isSet) {
    auto* tag = g_runeSystemMgr->GetTag(-1);
    // m_locked means the server has supplied this tag's data (UIRuneSetList::Paint).
    if (!tag || !tag->m_locked) throw runtime_error("Wait for the selected tag to load.");
    const int id = Int(args, "id", 1);
    const auto tab = isSet ? RUNESYSTEM_TAB_RUNESET : RUNESYSTEM_TAB_RUNE;
    const auto& entries = tag->m_runes[tab];
    const auto it = std::find_if(entries.begin(), entries.end(), [&](const auto* rune) { return rune && rune->m_id == id; });
    if (it == entries.end()) throw invalid_argument("Rune or set not in this tag.");
    // UM_RUNE_SELECT_TAB takes a list index for sets but a rune id for individual runes.
    w.SendMsg(nullptr, UM_RUNE_SELECT_TAB, tab, isSet ? static_cast<int>(it - entries.begin()) : id, 0, 0);
    if ((isSet ? static_cast<RuneData*>(w.m_runeSetInfo->m_runeSet) : w.m_runeInfo->m_rune) != *it) throw runtime_error("Rune selection rejected.");
    return **it;
  }

  void SetDetailTab(UIRuneSet_Info& info, int page) {
    if (!info.m_runeSet->m_active) throw runtime_error("Activate the set first.");
    info.m_tab->geometry.state = page;
    info.m_tab->Invalidate();
    info.SendMsg(info.m_tab, UM_TAB, page, 0, 0, 0);
  }

  bool Claimable(const UIRuneSet_Info& info, int step) {
    // UIRuneSetReWard::OnLBtnUp accepts only state 2 (claimable). Read the client controls rather than
    // indexing the packed reward record: the client displays seven buttons in addition to its header field.
    const auto* reward = info.m_rewards[step];
    return reward->geometry.visible && reward->m_state == 2 && info.m_runeSet->IsRewardStep(step);
  }

  Json SpendRuneItems(UIWindow& panel, UIBitmapButton& button, int id) {
    if (!button.geometry.visible || button.Disabled()) throw runtime_error("Rune operation unavailable or materials missing.");
    panel.SendMsg(&button, UM_COMMAND, id, 0, 0, 0);
    if (!g_runeSystemMgr->m_requestPending) throw runtime_error("Client rejected rune operation.");
    return Ok();
  }
}

Json RuneState(CGameMode&, const Json&) {
  if (!Find<UIRuneSystemWnd>(WID_RUNESYSTEMWND)) return Json(jsoncons::json_object_arg, {{"open", false}});
  auto& mgr = *g_runeSystemMgr;
  Json tags(jsoncons::json_array_arg), runes(jsoncons::json_array_arg), sets(jsoncons::json_array_arg), decom(jsoncons::json_array_arg);
  for (const auto* tag : mgr.m_tags) {
    tags.push_back(Json(jsoncons::json_object_arg, {{"id", tag->m_id}, {"name", Utf8(tag->m_name)}, {"loaded", tag->m_locked}}));
    if (!tag->m_locked || tag->m_id != mgr.m_selectTag) continue;
    for (const auto* set : tag->m_runes[0]) if (set) sets.push_back(RuneEntry(*set));
    for (const auto* rune : tag->m_runes[1]) if (rune) runes.push_back(RuneEntry(*rune));
  }
  for (const auto& item : g_session.m_inventoryItems) {
    const int id = item.GetItemId();
    if (!mgr.m_itemDecoms.count(id)) continue;
    Json modes(jsoncons::json_array_arg);
    for (int type = 0; type < 2; ++type) {
      auto* results = mgr.GetDecomList(id, type);
      if (!results) continue;
      Json products(jsoncons::json_array_arg);
      for (const auto& p : *results) products.push_back(Json(jsoncons::json_object_arg, {{"id", p.m_itemId}, {"min", p.m_minCount}, {"max", p.m_maxCount}, {"rate", p.m_percent}}));
      modes.push_back(Json(jsoncons::json_object_arg, {{"mode", type + 1}, {"amount", mgr.GetDecomItem(type)}, {"products", std::move(products)}}));
    }
    decom.push_back(Json(jsoncons::json_object_arg, {{"id", id}, {"amount", item.quantity}, {"modes", std::move(modes)}}));
  }
  Json state(jsoncons::json_object_arg, {{"open", true}, {"pending", mgr.m_requestPending}, {"tag", mgr.m_selectTag},
    {"tags", std::move(tags)}, {"runes", std::move(runes)}, {"sets", std::move(sets)}, {"decompose", std::move(decom)},
    {"equipped", mgr.m_curRuneSet ? RuneEntry(*mgr.m_curRuneSet) : Json::null()}});
  if (auto* result = Find<UIRuneSystem_DecomResultWnd>(WID_RUNESYSTEM_DECOMRESULTWND)) {
    Json items(jsoncons::json_array_arg);
    for (int i = 0; i < 8; ++i) if (result->m_counts[i]) items.push_back(Json(jsoncons::json_object_arg, {{"id", result->m_itemIds[i]}, {"amount", result->m_counts[i]}}));
    state.insert_or_assign("result", std::move(items));
  }
  return state;
}

Json RuneTag(CGameMode&, const Json& args) {
  auto& w = Runes();
  auto* tag = g_runeSystemMgr->GetTag(Int(args, "tag", 1, USHRT_MAX));
  if (!tag) throw invalid_argument("Unknown rune tag.");
  g_runeSystemMgr->SetSelectTag(tag->m_id);
  if (!tag->m_locked && g_runeSystemMgr->SendRequest(ID_CZ_RUNE_REQ_TAG_INFO, nullptr, -1) != 1) throw runtime_error("Rune tag request rejected.");
  w.SendMsg(w.m_tagList, UM_REFRESH, 0, 0, 0, 0);
  w.m_tagList->Invalidate();
  return Json(jsoncons::json_object_arg, {{"tag", tag->m_id}, {"loaded", tag->m_locked}});
}

Json RuneSelect(CGameMode&, const Json& args) {
  auto& w = Runes();
  const bool isSet = Bool(args, "set", false);
  auto& rune = SelectRune(w, args, isSet);
  Json entry = RuneEntry(rune);
  if (isSet && rune.m_active) {
    auto& info = *w.m_runeSetInfo;
    SetDetailTab(info, 1);
    Json rewards(jsoncons::json_array_arg);
    for (int i = 0; i < 7; ++i) {
      const auto* reward = info.m_rewards[i];
      if (reward->geometry.visible && reward->m_itemId) rewards.push_back(Json(jsoncons::json_object_arg,
        {{"step", i + 1}, {"item", reward->m_itemId}, {"claimable", Claimable(info, i)}}));
    }
    entry.insert_or_assign("rewards", std::move(rewards));
  }
  return entry;
}

Json RuneActivate(CGameMode&, const Json& args) {
  auto& w = Runes(true);
  if (SelectRune(w, args, false).m_active) throw runtime_error("Rune already active.");
  return SpendRuneItems(*w.m_runeInfo, *w.m_runeInfo->m_activateButton, RUNE_BUTTON_ACTIVATE);
}

Json RuneSetActivate(CGameMode&, const Json& args) {
  auto& w = Runes(true);
  if (SelectRune(w, args, true).m_active) throw runtime_error("Rune set already active.");
  return SpendRuneItems(*w.m_runeSetInfo, *w.m_runeSetInfo->m_activateButton, RUNE_BUTTON_ACTIVATE);
}

Json RuneSetUpgrade(CGameMode&, const Json& args) {
  auto& w = Runes(true);
  SelectRune(w, args, true);
  auto& info = *w.m_runeSetInfo;
  if (info.m_runeSet->m_grade >= 15 || info.m_runeSet == g_runeSystemMgr->m_curRuneSet) throw runtime_error("Set equipped or fully upgraded.");
  SetDetailTab(info, 2);
  return SpendRuneItems(info, *info.m_gradeButton, RUNE_BUTTON_GRADE);
}

Json RuneSetEquip(CGameMode&, const Json& args) {
  auto& w = Runes(true);
  if (g_runeSystemMgr->m_curRuneSet) throw runtime_error("Unequip the current rune set first.");
  if (!SelectRune(w, args, true).m_active) throw runtime_error("Activate the set first.");
  return Command(*w.m_runeSetInfo, ID_EQUIP);
}

Json RuneSetUnequip(CGameMode&, const Json&) {
  auto& w = Runes(true);
  if (!g_runeSystemMgr->m_curRuneSet) throw runtime_error("No rune set equipped.");
  w.SendMsg(w.m_equipRuneSet, UM_SELECT_ITEM, RUNE_BUTTON_UNEQUIP, 0, 0, 0);
  return Json(jsoncons::json_object_arg, {{"prompted", true}});
}

Json RuneReward(CGameMode&, const Json& args) {
  auto& w = Runes();
  const int step = Int(args, "step", 1, 7) - 1;
  SelectRune(w, args, true);
  auto& info = *w.m_runeSetInfo;
  SetDetailTab(info, 1);
  if (!Claimable(info, step)) throw runtime_error("This reward cannot be claimed now.");
  return Command(info, RUNE_BUTTON_REWARD_1 + step);
}

Json RuneDecompose(CGameMode&, const Json& args) {
  auto& w = Runes(true);
  const int item = Int(args, "item", 1);
  const int type = Int(args, "mode", 1, 2) - 1;
  auto& mgr = *g_runeSystemMgr;
  const int amount = mgr.GetDecomItem(type);
  if (!mgr.GetDecomList(item, type) || amount <= 0 || g_session.LookupClientItem(item, 0).quantity < amount) throw runtime_error("Missing decomposition recipe or items.");
  if (g_session.m_weight > g_session.m_maxWeight * 0.7f || g_session.GetNumInventoryItems() + g_session.CountDistinctEquippedItems() +
      g_session.CountDistinctCostumeItems() + 8 >= g_session.extraInventorySlots + 100) throw runtime_error("Reduce weight or free inventory slots first.");
  w.SendMsg(nullptr, UM_RUNE_SELECT_TAB, RUNESYSTEM_TAB_DECOMPOSE, 0, 0, 0);
  const int row = Row(mgr.m_ownedDecomItems, item);
  w.m_lists[RUNESYSTEM_TAB_DECOMPOSE]->Select(row);
  w.SendMsg(nullptr, UM_SELECT_ITEM, ID_ITEMS, row, 0, 0);
  auto& panel = *w.m_runeDecom;
  panel.SendMsg(nullptr, UM_COMMAND, ID_RADIOBTN, type, 0, 0);
  if (panel.m_itemId != item || panel.m_decomType != static_cast<unsigned>(type)) throw runtime_error("Decomposition selection rejected.");
  return SpendRuneItems(panel, *panel.m_decomButton, RUNE_BUTTON_DECOMPOSE);
}

Json RuneResultClose(CGameMode&, const Json&) { return Command(Require(Find<UIRuneSystem_DecomResultWnd>(WID_RUNESYSTEM_DECOMRESULTWND)), ID_OK); }
Json RuneClose(CGameMode&, const Json&) { return Command(Runes(), ID_CLOSE); }
}
