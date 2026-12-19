#include "Control.h"
#include "GameControlApi.h"
#include "RoPlugin.h"

#include <winsock2.h>
#include <ws2tcpip.h>
#include <charconv>
#include <stdexcept>

namespace gamecontrol {
namespace {
  SOCKET g_listener = INVALID_SOCKET;
  int g_port;
  constexpr char kVersion[] = "2.1.0";

  struct ToolInfo {
    Tool tool;
    const char* name;
    const char* description;
    Parameter parameters[12];
  };

  constexpr ToolInfo kTools[] = {
    {Tool::Chat, "game_chat", "Submit a chat line, slash command, or @ command to the client without typing. Covers /organize, /invite, /leave, /expel, /deal, /sit, /stand, emotion words (/no1, /hmm...), %party and $guild chat, /gc, /ex, /in; whispers go to the name in the whisper box (see game_whisper).",
     {{"text", "string", "Text to submit using the client's chat settings."}}},
    {Tool::State, "game_state", "Report mode (string), instance (object: pid and port integers; character string or null), and clock_frozen (boolean). "
     "In game, also report map (string); x, y (cell integers); hp, max_hp, sp, max_sp, actors (integers); "
     "ap, max_ap (integers, or null when unavailable for this job); dead, modal_open, options_open (booleans).", {}},
    {Tool::CloseDialogs, "game_close_dialogs", "Dismiss a modal dialog using the negative answer, the death menu, or Game Options.", {}},
    {Tool::Respawn, "game_respawn", "When dead, send the game's request to return to the save point.", {}},
    {Tool::Logout, "game_logout", "Leave the world and return to character selection without closing the client.", {}},
    {Tool::Quit, "game_exit", "Close this client normally, saving settings and releasing renderer resources.", {}},
    {Tool::SwitchCharacter, "game_switch_character", "Return to character selection and enter the world with another character.",
     {{"character_slot", "integer", "Character slot, starting at 0."}}},
    {Tool::RenameCharacter, "game_rename_character", "Start a rename for an eligible character. Review the native confirmation before answering.",
     {{"character_slot", "integer", "Slot from game_characters."}, {"gid", "integer", "Character ID."}, {"name", "string", "New name, 4 to 23 client bytes."}}},
    {Tool::Dialog, "game_dialog", "Read the current client message box, displayed text and available answers. Protected dialogs stay manual.", {}},
    {Tool::DialogAnswer, "game_dialog_answer", "Answer an unprotected message box only if the displayed text still matches. Check the original action's state afterwards.",
     {{"text", "string", "Exact current text from game_dialog."}, {"answer", "string", "An offered answer: yes, no, ok, cancel, agree or disagree."}}},
    {Tool::MoveCharacter, "game_move_character", "Move an eligible character to an empty slot. Review the native confirmation before answering.",
     {{"character_slot", "integer", "Source slot."}, {"gid", "integer", "Source character ID."}, {"destination", "integer", "Empty destination slot."}}},
    {Tool::Characters, "game_characters", "List occupied slots at character selection, including pending deletions.", {}},
    {Tool::CreateCharacter, "game_create_character", "Submit a character from an empty slot. Check game_characters for server approval.",
     {{"character_slot", "integer", "Empty slot, starting at zero."}, {"name", "string", "Character name, 4 to 23 client bytes."},
      {"race", "string", "human (default) or doram.", true}, {"sex", "string", "male or female; defaults to the client selection.", true},
      {"hair", "integer", "Hair style, 1 to 23 (1 to 6 for Doram).", true}, {"color", "integer", "Hair color, 0 to 8.", true}}},
    {Tool::CancelCreation, "game_cancel_character_creation", "Leave the character creator without submitting.", {}},
    {Tool::ScheduleDeletion, "game_schedule_character_deletion", "Request the native deletion reservation, not final deletion. Requires matching slot, character ID and name.",
     {{"character_slot", "integer", "Slot from game_characters."}, {"gid", "integer", "Character ID."}, {"confirm_name", "string", "Exact character name to confirm."}}},
    {Tool::CancelDeletion, "game_cancel_character_deletion", "Cancel a pending character deletion.",
     {{"character_slot", "integer", "Slot from game_characters."}, {"gid", "integer", "Character ID."}}},
    {Tool::BackToLogin, "game_back_to_login", "Return from server or character selection to account login when the client supports it.", {}},
    {Tool::Servers, "game_servers", "List server or map choices on the current selection screen in index order.", {}},
    {Tool::SelectServer, "game_select_server", "Choose a server or map server on the open selection screen.", {{"index", "integer", "Zero-based row in the displayed server list."}}},
    {Tool::PublicChat, "game_public_chat", "Send a literal local chat line independently of the whisper box.", {{"text", "string", "Line to send."}}},
    {Tool::AllyChat, "game_alliance_chat", "Send a line to your guild alliance.", {{"text", "string", "Line to send."}}},
    {Tool::ClanChat, "game_clan_chat", "Send a line to your clan.", {{"text", "string", "Line to send."}}},
    {Tool::BattlefieldChat, "game_battlefield_chat", "Send a line to the battlefield channel.", {{"text", "string", "Line to send."}}},
    {Tool::GuildChat, "game_guild_chat", "Send a line to your guild.", {{"text", "string", "Line to send."}}},
    {Tool::PartyChat, "game_party_chat", "Send a line to your party.", {{"text", "string", "Line to send."}}},
#define GC_ACTION(handler, ...) {Tool::handler, __VA_ARGS__},
#include "Dedicated.inc"
#undef GC_ACTION
    {Tool::Login, "game_login", "Enter from character selection or sign in with user and password. For multiple choices use game_servers and game_select_server. No OTP or secondary password.",
     {{"user", "string", "Login username; required at password screen.", true}, {"password", "string", "Login password; supply with user.", true},
      {"character_slot", "integer", "Character slot, starting at 0."}}},
    {Tool::WaitFrames, "game_wait_frames", "Wait for the client to draw this many frames, for up to five seconds.",
     {{"count", "integer", "Number of frames, or 0 to return immediately at the next update."}}},
    {Tool::Wait, "game_wait", "Block until the client reaches a state, checked on the game thread every frame, then report it; use instead of sleeping. "
     "ready: GameControl runs a frame (any mode). login, char_select, game: that mode (game = a world loaded with the player in it). "
     "map: the world is loaded on `map` (and the player stands on `cell` [x, y] when given). still: in the world, the player's cell and the camera "
     "have not changed for `frames` frames (default 10), e.g. after a walk, warp, zoom or rotation. settled: still, and the map's fade-in and "
     "its name banner are over (use before a screenshot after a warp). stable: two screenshots `frames` frames apart (default 30), "
     "FPS counter left out, hash the same; returns that hash (use after game_freeze_clock before comparing pixels). frames: `frames` frames drawn. "
     "window: `window` (an id from game_windows or a game_open_window name) is open; {\"id\": that, \"open\": false} waits until it is closed. Opened, "
     "it has also been drawn twice (with CustomUI, its replacement is shown). actors: `actors` {name, kind, count}: at least count (default 1) living actors in sight with "
     "that exact name and/or kind (player, monster, npc, pet, homunculus, mercenary, elemental), as game_actors lists them. "
     "On timeout the error says what was seen last.",
     {{"until", "string", "ready, login, char_select, game, map, still, settled, stable, frames, window, actors or property."},
      {"extension","string","With property: plugin id from game_extensions",true},
      {"path","string","With property: property id or status.field",true},
      {"equals",nullptr,"With property: exact value (instead of operator and value)",true},
      {"operator","string","With property: ==, !=, >, >=, < or <=",true},
      {"value",nullptr,"With property: comparison value",true},
      {"map", "string", "With map: map name, with or without .rsw.", true},
      {"cell", "array", "With map: [x, y], the cell the player must stand on.", true},
      {"frames", "integer", "With still or settled: unchanged frames needed (default 10). With stable: frames between the two shots (default 30). With frames: frames to draw.", true},
      {"window", nullptr, "With window: a window id or game_open_window name (inventory, skills...), or {\"id\": either, \"open\": false} to wait until closed.", true},
      {"actors", "object", "With actors: {\"name\": exact name, \"kind\": actor kind, \"count\": at least, default 1}.", true},
      {"timeout", "integer", "Seconds to wait, 1-60; default 30.", true}}},
    {Tool::FreezeClock, "game_freeze_clock", "Freeze or resume the clock the game and graphics plugins animate with, so the world draws the same frame again and again. Frozen, effects and actors stop stepping and effects that draw at random repeat the same draw. The picture settles about 60 frames after freezing (the renderer's temporal passes: shadows, light diffusion, antialiasing): use game_wait {\"until\": \"stable\"} before comparing screenshots. Monsters the server moves keep moving. Resuming continues from the frozen moment without a jump. Input, network and this server keep running.",
     {{"frozen", "boolean", "true to freeze from the next frame on, false to resume."}}},
    {Tool::Screenshot, "game_screenshot", "Save the last drawn frame losslessly as a BMP through the renderer, and report its size, frame counter and a 64-bit FNV-1a hash of the pixel bytes.",
     {{"path", "string", "File to write; default C:\\dumps\\gc_<frame>.bmp.", true},
      {"hide_fps", "boolean", "Leave DebugTools' FPS counter out of the shot, so two shots of the same picture hash the same.", true}}},

    {Tool::SendMsg, "game_send_msg", "Deliver any message the game itself uses and return the handler's result: a mode message (CGameMode/CLoginMode::SendMsg, MM_* ids), a window message (UIWindow::SendMsg on an open window, UM_* ids) or a player actor message (CPlayer::SendMsg, AM_* ids). Each a1..a4 is an integer, a string (passed as a pointer to text in the client's encoding) or an array of integers (pointer to int32s).",
     {{"target", "string", "mode, window or player."}, {"message", "signed", "Numeric message id."},
      {"window", "signed", "Window id (WID_*) for target window.", true},
      {"a1", nullptr, "Argument 1.", true}, {"a2", nullptr, "Argument 2.", true}, {"a3", nullptr, "Argument 3.", true}, {"a4", nullptr, "Argument 4.", true}}},
    {Tool::Key, "game_key", "Press and release a key through the game's own window procedure, as the keyboard would deliver it: key down, the typed character for a printable key, key up. Plugins hooked on the window procedure see it too. Never uses the system keyboard, so it works with the window minimized or in the background.",
     {{"key", nullptr, "Key name (enter, escape, tab, space, backspace, up, down, left, right, home, end, pageup, pagedown, insert, delete, f1-f24, a-z, 0-9) or a virtual-key code 1-254."},
      {"shift", "boolean", "Hold Shift.", true}, {"ctrl", "boolean", "Hold Ctrl.", true}, {"alt", "boolean", "Hold Alt.", true}}},
    {Tool::Hover, "game_hover", "Put the game's pointer at a point of the game screen, in its pixels (0,0 top-left), as moving the mouse there. Takes effect at the next frame. The Windows cursor does not move.",
     {{"x", "integer", "Horizontal pixel."}, {"y", "integer", "Vertical pixel."}}},
    {Tool::Click, "game_click", "Click at a point of the game screen through the game's own mouse state: pointer there, button pressed for a frame, then released, as a real click. Returns once the release was seen. The Windows cursor does not move.",
     {{"x", "integer", "Horizontal pixel."}, {"y", "integer", "Vertical pixel."}, {"button", "string", "left (default) or right.", true},
      {"double", "boolean", "Double click.", true}}},

    {Tool::Actors, "game_actors", "List actors in sight: players, monsters, NPCs, ground items and skill units with id, name, kind, job, cell, distance and HP when the game shows it.",
     {{"range", "integer", "Only actors within this many cells.", true}}},
    {Tool::Inventory, "game_inventory", "List inventory and equipped items: index (the id other item tools take), item id, name, amount, type, equipped slot, identified, refine, cards; zeny and weight.", {}},
    {Tool::Character, "game_character", "Report your character's session status without opening a window. "
     "name is a string; id (account ID), gid (character ID), job, base_level, job_level, exp, next_exp, job_exp, next_job_exp, "
     "hp, max_hp, sp, max_sp, zeny, weight, max_weight, stat_points and skill_points are integers; sitting is a boolean. "
     "ap, max_ap and trait_points are integers or null when unavailable for this job. "
     "stats is an object: str, agi, vit, int, dex, luk, pow, sta, wis, spl, con and crt each have base, bonus and cost "
     "(integers; cost is the points needed to raise the stat), with the six trait entries null when not applicable. "
     "combat_stats is an object: atk, matk, def, mdef and flee each have integer base and bonus as displayed "
     "(the session stores the displayed MATK pair, not a separate damage min/max); hit, crit, aspd (displayed attack speed), "
     "attack_range (cells) and move_speed (milliseconds per cell) are integers; patk, smatk, res, mres, hplus and crate are integers "
     "or null when not applicable. status_effects is an array of objects with integer id (EFST icon/status ID) and "
     "remaining_ms (integer or null for untimed effects). monster_immunity is a boolean from the latest recognized "
     "@monsterignore server reply for this login, or null before confirmation or on servers with different replies. "
     "skills is an array of objects: id, level, max_level, type, sp_cost and range (integers); name and id_name (strings); "
     "upgradable and available (booleans).", {}},
    {Tool::NpcDialog, "game_npc_dialog", "Report the open NPC dialog: npc id, text lines, menu choices, and what it waits for (next, close, choice, number, text).", {}},
    {Tool::Windows, "game_windows", "List the client's open windows with id, class and geometry.", {}},
    {Tool::FormCheck, "game_form_check", "Set a native checkbox without toggling an already correct value.", {{"window", "signed", "Window ID."}, {"control", "string", "Checkbox path from game_form."}, {"checked", "boolean", "Desired state."}}},
    {Tool::FormSelect, "game_form_select", "Select a row in a native list without activating it.", {{"window", "signed", "Window ID."}, {"control", "string", "List path from game_form."}, {"index", "integer", "Zero-based row."}}},
    {Tool::Form, "game_form", "Inspect visible native controls in a window from game_windows. Masked fields stay private.", {{"window", "signed", "Window ID."}}},
    {Tool::FormSet, "game_form_set", "Set a visible unmasked native edit field without focus or typing.", {{"window", "signed", "Window ID."}, {"control", "string", "Field path from game_form."}, {"text", "string", "Replacement text."}}},
    {Tool::FormSubmit, "game_form_submit", "Activate a visible native command button by path and expected ID. Use game_dialog_answer for prompts.", {{"window", "signed", "Window ID."}, {"control", "string", "Button path from game_form."}, {"id", "signed", "Expected button ID."}}},
    {Tool::Social, "game_social", "Report the party (name, leader, members), the friend list and pending party or friend requests.", {}},
    {Tool::Trade, "game_trade", "Report the trade state: pending request, partner, both sides' items and zeny.", {}},

    {Tool::Move, "game_move", "Walk to a cell, as a ground click does.", {{"x", "integer", "Cell x."}, {"y", "integer", "Cell y."}}},
    {Tool::Attack, "game_attack", "Attack an actor, as a click on it does.",
     {{"target", "integer", "Actor id from game_actors."}, {"keep", "boolean", "Keep attacking (Ctrl+click) instead of once.", true}}},
    {Tool::Stop, "game_stop", "Stop attacking, following, a pending skill target and walking.", {}},
    {Tool::PickUp, "game_pick_up", "Walk to a ground item and pick it up, as a click on it does.", {{"item", "integer", "Ground item id from game_actors."}}},
    {Tool::Talk, "game_talk", "Talk to an NPC, as a click on it does.", {{"npc", "integer", "NPC id from game_actors."}}},
    {Tool::NpcNext, "game_npc_next", "Press Next in the NPC dialog.", {}},
    {Tool::NpcChoose, "game_npc_choose", "Choose a menu entry of the NPC dialog.", {{"index", "integer", "Entry index from game_npc_dialog choices, from 0."}}},
    {Tool::NpcInput, "game_npc_input", "Answer the NPC's number or text input box.", {{"value", nullptr, "Integer for a number box, string for a text box."}}},
    {Tool::NpcClose, "game_npc_close", "Close the NPC dialog (Close button, or cancel a menu or input box).", {}},
    {Tool::UseItem, "game_use_item", "Use an inventory item, as a double click does.", {{"index", "integer", "Inventory index from game_inventory."}}},
    {Tool::Equip, "game_equip", "Equip an inventory item (ammunition too).", {{"index", "integer", "Inventory index from game_inventory."}}},
    {Tool::Unequip, "game_unequip", "Take off an equipped item.", {{"index", "integer", "Index of the equipped item from game_inventory."}}},
    {Tool::DropItem, "game_drop_item", "Drop an item on the ground.",
     {{"index", "integer", "Inventory index from game_inventory."}, {"amount", "integer", "How many; default all.", true}}},
    {Tool::ItemInfo, "game_item_info", "Open the game's item description window for an item and return its text.", {{"index", "integer", "Inventory index from game_inventory."}}},
    {Tool::RaiseStat, "game_raise_stat", "Spend status points on one point of a stat, as the status window's + does.", {{"stat", "string", "str, agi, vit, int, dex or luk."}}},
    {Tool::RaiseSkill, "game_raise_skill", "Spend a skill point on a skill, as the skill window does.", {{"skill", "integer", "Skill id from game_character."}}},
    {Tool::UseSkill, "game_use_skill", "Use a skill on an actor (target), a cell (x, y) or the character itself (neither).",
     {{"skill", "integer", "Skill id from game_character."}, {"level", "integer", "Level; default the learned level.", true},
      {"target", "integer", "Actor id.", true}, {"x", "integer", "Cell x.", true}, {"y", "integer", "Cell y.", true}}},
    {Tool::SetShortcut, "game_set_shortcut",
     "Put a skill or an item on a shortcut bar slot, as dragging it there does. Slots 0-8 are F1-F9 on the first row; "
     "9-17, 18-26 and 27-35 are the next rows. Give skill (with optional level) or item (an item id), or neither to clear.",
     {{"slot", "integer", "Slot 0-35."}, {"skill", "integer", "Skill id from game_character.", true},
      {"level", "integer", "Skill level; default the learned level.", true}, {"item", "integer", "Item id.", true},
      {"bank", "integer", "0 the main bar (default), 1 the second bar.", true}}},
    {Tool::TradeRequest, "game_trade_request", "Ask a player to trade.", {{"target", "integer", "Player actor id."}}},
    {Tool::TradeRespond, "game_trade_respond", "Accept or decline a trade request.", {{"accept", "boolean", "true to accept.", true}}},
    {Tool::TradeAddItem, "game_trade_add_item", "Put an item into the open trade.",
     {{"index", "integer", "Inventory index."}, {"amount", "integer", "How many; default all.", true}}},
    {Tool::TradeAddZeny, "game_trade_add_zeny", "Add zeny to the open trade.", {{"amount", "integer", "Zeny to add."}}},
    {Tool::TradeLock, "game_trade_ok", "Press OK (lock this side) in the open trade.", {}},
    {Tool::TradeExecute, "game_trade_execute", "Press Trade once both sides pressed OK.", {}},
    {Tool::TradeCancel, "game_trade_cancel", "Cancel the open trade.", {}},
    {Tool::Follow, "game_follow", "Follow a player, as Shift+right click does; without target, stop following.", {{"target", "integer", "Player actor id.", true}}},
    {Tool::PartyCreate, "game_party_create", "Create a party, as /organize and the party settings window do.",
     {{"name", "string", "Party name, under 24 bytes, without #."}, {"shared_pickup", "boolean", "Party members share item pickup.", true},
      {"even_share", "boolean", "Distribute items evenly.", true}}},
    {Tool::PartyInvite, "game_party_invite", "Invite a character to the party.", {{"name", "string", "Character name."}}},
    {Tool::PartyLeave, "game_party_leave", "Leave the party (a leader with online members far away gets a confirmation dialog).", {}},
    {Tool::PartyRespond, "game_party_respond", "Accept or decline a party invitation.", {{"accept", "boolean", "true to accept.", true}}},
    {Tool::FriendAdd, "game_friend_add", "Ask a character to become a friend.", {{"name", "string", "Character name."}}},
    {Tool::FriendRespond, "game_friend_respond", "Accept or decline a friend request.", {{"accept", "boolean", "true to accept.", true}}},
    {Tool::Sit, "game_sit", "Sit down or stand up, as Insert or /sit does.", {{"sit", "boolean", "true to sit, false to stand; default true.", true}}},
    {Tool::Emote, "game_emote", "Show an emote, as Alt+number or the emotion window does.", {{"emotion", nullptr, "Emotion id (ET_* number) or name such as ET_SURPRISE."}}},
    {Tool::OpenWindow, "game_open_window", "Open or close a game window, as its hotkey does.",
     {{"window", "string", "status, options, inventory, equipment, skills, quests, map, friends, guild, party or emotions."},
      {"open", "boolean", "true to open (default), false to close.", true}}},
    {Tool::Whisper, "game_whisper", "Whisper a line to a character.", {{"name", "string", "Character name."}, {"text", "string", "Line to send."}}},

    {Tool::PluginList, "plugin_list", "List every installed plugin from plugins\\status.txt with its manifest: version, category, state, reason, dependencies and each setting with type, label, current value, default and limits.", {}},
    {Tool::PluginSet, "plugin_set", "Set a plugin setting in plugins\\<Name>.toml (validated like the plugin manager). Settings are read at start: restart the client to apply.",
     {{"plugin", "string", "Plugin name."}, {"key", "string", "Setting key."}, {"value", nullptr, "New value of the setting's type."}}},
    {Tool::PluginEnable, "plugin_enable", "Turn a plugin on (remove it from plugins\\disabled.txt). Takes effect at the next start.", {{"plugin", "string", "Plugin name."}}},
    {Tool::PluginDisable, "plugin_disable", "Turn a plugin off (add it to plugins\\disabled.txt) and report the plugins that depend on it. Takes effect at the next start.", {{"plugin", "string", "Plugin name."}}},
    {Tool::ClientRestart, "client_restart", "Quit this client cleanly and start it again with the same exe, arguments, folder and environment. Under a debugger it only quits.",
     {{"login", "boolean", "Log the new client in with the last game_login credentials and return its game_state.", true}}},
    {Tool::ClientLaunch, "client_launch", "Start an additional client (needs AllowMultipleInstances) and return once its GameControl answers.",
     {{"login", "boolean", "Log it in and return its game_state.", true}, {"user", "string", "Login user; default the last game_login's.", true},
      {"password", "string", "Login password; default the last game_login's.", true}, {"slot", "integer", "Character slot; default the last game_login's.", true}}},
    {Tool::Instances, "game_instances", "List the running clients from the instances registry (<client>\\instances\\<pid>.json), marking this one with self.", {}},
    {Tool::Extensions,"game_extensions","Discover live extensions and their capabilities. Use game_describe for schema.",{}},
    {Tool::Describe,"game_describe","Describe an extension's properties, actions, datasets and parameters.",{{"extension","string","Plugin id"}}},
    {Tool::Get,"game_get","Read current properties and structured status, or a single path.",
     {{"extension","string","Plugin id"},{"path","string","Property id, status.field or dataset/index[/field]",true}}},
    {Tool::Set,"game_set","Validate then apply a batch of properties. Use save:true to persist on supported extensions.",
     {{"extension","string","Plugin id"},{"values","object","Property IDs to new values"},{"save","boolean","Save current settings",true}}},
    {Tool::Invoke,"game_invoke","Run an action from game_describe and return its result.",
     {{"extension","string","Plugin id"},{"action","string","Action id"},{"arguments","object","Named action parameters",true}}},
    {Tool::Query,"game_query","Filter, sort and page a dataset. Filters combine with AND.",
     {{"extension","string","Plugin id"},{"dataset","string","Dataset id"},{"arguments","object","Dataset parameters",true},
      {"filter","object","Field to exact value or {contains: text}, {gt: n}, {gte: n}, {lt: n}, {lte: n}, {ne: value}",true},
      {"search","string","Substring across fields",true},{"fields","array","Columns to return",true},{"sort","string","Column name",true},
      {"descending","boolean","Reverse sort",true},{"offset","integer","Zero-based start",true},{"limit","integer","Rows 1-256, default 50",true}}},
  };

  Json ToolList() {
    Json tools(jsoncons::json_array_arg);
    const auto append = [&](const auto& tool) {
      Json properties(jsoncons::json_object_arg);
      Json required(jsoncons::json_array_arg);
      for (const Parameter& parameter : tool.parameters) {
        if (!parameter.name) break;
        Json property(jsoncons::json_object_arg, {{"description", parameter.description}});
        if (parameter.type) {
          const std::string_view type = parameter.type;
          property.insert_or_assign("type", type == "signed" ? "integer" : type);
          if (type == "integer") property.insert_or_assign("minimum", 0);
        }
        properties.insert_or_assign(parameter.name, std::move(property));
        if (!parameter.optional) required.push_back(parameter.name);
      }
      Json schema(jsoncons::json_object_arg, {{"type", "object"}, {"properties", std::move(properties)},
                                             {"required", std::move(required)}, {"additionalProperties", false}});
      Json entry(jsoncons::json_object_arg, {{"name", tool.name}, {"description", tool.description}, {"inputSchema", std::move(schema)}});
      tools.push_back(std::move(entry));
    };
    for (const auto& tool : kTools) append(tool);
    return tools;
  }

  Json CallTool(const Json& parameters) {
    std::string text;
    bool failed = false;
    const auto started = GetTickCount64();
    const char* action = "Unknown tool";
    try {
      const auto name = parameters.get_value_or<std::string>("name", "");
      const auto* tool = std::find_if(std::begin(kTools), std::end(kTools), [&](const ToolInfo& info) { return name == info.name; });
      if (tool == std::end(kTools)) throw std::invalid_argument("Unknown game tool.");
      const Parameter* params = tool->parameters;
      action = tool->name;
      const Json empty(jsoncons::json_object_arg);
      const Json& arguments = parameters.contains("arguments") ? parameters.at("arguments") : empty;
      if (!arguments.is_object()) throw std::invalid_argument("Tool arguments must be an object.");
      for (const auto& argument : arguments.object_range()) {
        if (std::none_of(params, params + std::size(ToolInfo{}.parameters), [&](const Parameter& parameter) {
              return parameter.name && argument.key() == parameter.name;
            })) {
          throw std::invalid_argument("Unexpected tool argument.");
        }
      }
      for (unsigned i = 0; i < std::size(ToolInfo{}.parameters); ++i) {
        const auto& parameter = params[i];
        if (!parameter.name) break;
        if (!arguments.contains(parameter.name)) {
          if (!parameter.optional) throw std::invalid_argument(std::string("Missing argument: ") + parameter.name);
          continue;
        }
        if (!parameter.type) continue;
        const auto& value = arguments.at(parameter.name);
        const std::string_view type = parameter.type;
        if ((type == "integer" && !value.is_uint64()) || (type == "signed" && !value.is_int64()) ||
            (type == "string" && (!value.is_string() || value.as_string_view().find('\0') != std::string_view::npos)) ||
            (type == "boolean" && !value.is_bool()) || (type == "array" && !value.is_array()) ||
            (type == "object" && !value.is_object())) throw std::invalid_argument(std::string("Invalid argument: ") + parameter.name);
      }
      Call(tool->tool, arguments).dump(text);
    } catch (const std::exception& error) {
      text = error.what();
      failed = true;
    }
    LogAction(action, failed, GetTickCount64() - started);
    Json content(jsoncons::json_array_arg);
    content.push_back(Json(jsoncons::json_object_arg, {{"type", "text"}, {"text", std::move(text)}}));
    Json result(jsoncons::json_object_arg, {{"content", std::move(content)}});
    if (failed) result.insert_or_assign("isError", true);
    return result;
  }

  bool SendAll(SOCKET socket, std::string_view data) {
    while (!data.empty()) {
      const int sent = send(socket, data.data(), static_cast<int>(data.size()), 0);
      if (sent <= 0) return false;
      data.remove_prefix(sent);
    }
    return true;
  }

  void Respond(SOCKET socket, const char* status, std::string_view body = {}, const char* type = "text/plain", const char* extra = "") {
    char header[320];
    const int size = std::snprintf(header, sizeof(header),
      "HTTP/1.1 %s\r\nContent-Type: %s\r\nContent-Length: %zu\r\nCache-Control: no-store\r\n"
      "X-Content-Type-Options: nosniff\r\n%sConnection: close\r\n\r\n",
      status, type, body.size(), extra);
    if (SendAll(socket, {header, static_cast<std::size_t>(size)})) SendAll(socket, body);
  }

  void Mcp(SOCKET socket, std::string_view body) {
    Json request;
    Json reply(jsoncons::json_object_arg, {{"jsonrpc", "2.0"}, {"id", Json::null()}});
    const auto sendReply = [&] {
      std::string text;
      reply.dump(text);
      Respond(socket, "200 OK", text, "application/json");
    };
    const auto fail = [&](int code, const char* message) {
      reply.insert_or_assign("error", Json(jsoncons::json_object_arg, {{"code", code}, {"message", message}}));
      sendReply();
    };
    try {
      request = Json::parse(body);
    } catch (const std::exception&) {
      fail(-32700, "Parse error");
      return;
    }
    if (!request.is_object() || !request.contains("method") || !request.at("method").is_string() ||
        !request.contains("jsonrpc") || !request.at("jsonrpc").is_string() || request.at("jsonrpc").as_string_view() != "2.0") {
      fail(-32600, "Invalid Request");
      return;
    }
    if (!request.contains("id")) {
      Respond(socket, "202 Accepted", {}, "application/json");
      return;
    }
    reply.insert_or_assign("id", request.at("id"));

    const auto method = request.at("method").as_string_view();
    const Json empty(jsoncons::json_object_arg);
    const Json& parameters = request.contains("params") ? request.at("params") : empty;
    if (!parameters.is_object()) {
      fail(-32602, "Invalid params");
      return;
    }
    Json result(jsoncons::json_object_arg);
    if (method == "initialize") {
      auto version = parameters.get_value_or<std::string>("protocolVersion", "");
      if (version != "2024-11-05" && version != "2025-03-26" && version != "2025-06-18") version = "2025-06-18";
      result.insert_or_assign("protocolVersion", std::move(version));
      result.insert_or_assign("capabilities", Json(jsoncons::json_object_arg, {{"tools", Json(jsoncons::json_object_arg)}}));
      result.insert_or_assign("serverInfo", Json(jsoncons::json_object_arg, {{"name", kName}, {"version", kVersion}}));
    } else if (method == "tools/list") {
      result.insert_or_assign("tools", ToolList());
    } else if (method == "tools/call") {
      result = CallTool(parameters);
    } else if (method != "ping") {
      fail(-32601, "Method not found");
      return;
    }
    reply.insert_or_assign("result", std::move(result));
    sendReply();
  }

  bool LocalAuthority(std::string_view value) {
    char loopback[32], localhost[32];
    std::snprintf(loopback, sizeof(loopback), "127.0.0.1:%d", g_port);
    std::snprintf(localhost, sizeof(localhost), "localhost:%d", g_port);
    return value == loopback || value == localhost;
  }

  bool ReadMore(SOCKET socket, std::string& data) {
    char buffer[4096];
    const int received = recv(socket, buffer, sizeof(buffer), 0);
    if (received <= 0) return false;
    data.append(buffer, received);
    return true;
  }

  void Serve(SOCKET socket) {
    constexpr std::size_t kLimit = 8192;
    std::string request;
    std::size_t headEnd;
    while ((headEnd = request.find("\r\n\r\n")) == std::string::npos) {
      if (request.size() >= kLimit) {
        Respond(socket, "431 Request Header Fields Too Large");
        return;
      }
      if (!ReadMore(socket, request)) return;
    }
    if (headEnd > kLimit) {
      Respond(socket, "431 Request Header Fields Too Large");
      return;
    }
    const std::string_view head(request.data(), headEnd);
    const auto lineEnd = head.find("\r\n");
    const auto firstLine = head.substr(0, lineEnd);
    std::optional<std::string_view> host, origin, length;
    for (auto start = lineEnd; start != std::string_view::npos;) {
      start += 2;
      const auto end = head.find("\r\n", start);
      const auto line = head.substr(start, end - start);
      const auto colon = line.find(':');
      if (colon == std::string_view::npos) {
        Respond(socket, "400 Bad Request");
        return;
      }
      const auto name = line.substr(0, colon);
      auto value = line.substr(colon + 1);
      while (!value.empty() && (value.front() == ' ' || value.front() == '\t')) value.remove_prefix(1);
      while (!value.empty() && (value.back() == ' ' || value.back() == '\t')) value.remove_suffix(1);
      const auto is = [&](std::string_view key) {
        return name.size() == key.size() && _strnicmp(name.data(), key.data(), key.size()) == 0;
      };
      if (is("transfer-encoding")) {
        Respond(socket, "400 Bad Request");
        return;
      }
      auto* field = is("host") ? &host : is("origin") ? &origin : is("content-length") ? &length : nullptr;
      if (field) {
        if (*field) {
          Respond(socket, "400 Bad Request");
          return;
        }
        *field = value;
      }
      start = end;
    }
    if (!host || !LocalAuthority(*host) || (origin && (!origin->starts_with("http://") || !LocalAuthority(origin->substr(7))))) {
      Respond(socket, "403 Forbidden", "GameControl answers this computer only.");
      return;
    }
    const auto pathStart = firstLine.find(' ');
    const auto pathEnd = firstLine.find(' ', pathStart + 1);
    if (pathStart == std::string_view::npos || pathEnd == std::string_view::npos) {
      Respond(socket, "400 Bad Request");
      return;
    }
    if (firstLine.substr(pathStart + 1, pathEnd - pathStart - 1) != "/mcp") {
      Respond(socket, "404 Not Found");
      return;
    }
    if (firstLine.substr(0, pathStart) != "POST") {
      Respond(socket, "405 Method Not Allowed", {}, "text/plain", "Allow: POST\r\n");
      return;
    }
    if (!length) {
      Respond(socket, "411 Length Required");
      return;
    }
    std::size_t bodySize;
    const auto limit = length->data() + length->size();
    const auto parsed = std::from_chars(length->data(), limit, bodySize);
    if (parsed.ec == std::errc::result_out_of_range || (parsed.ec == std::errc() && bodySize > kLimit)) {
      Respond(socket, "413 Payload Too Large");
      return;
    }
    if (parsed.ec != std::errc() || parsed.ptr != limit) {
      Respond(socket, "400 Bad Request");
      return;
    }
    const auto bodyStart = headEnd + 4;
    while (request.size() < bodyStart + bodySize) {
      if (!ReadMore(socket, request)) return;
    }
    Mcp(socket, std::string_view(request).substr(bodyStart, bodySize));
  }

  DWORD WINAPI ServerThread(void*) {
    for (;;) {
      const SOCKET socket = accept(g_listener, nullptr, nullptr);
      if (socket == INVALID_SOCKET) {
        Sleep(50);
        continue;
      }
      const DWORD timeout = 2000;
      setsockopt(socket, SOL_SOCKET, SO_RCVTIMEO, reinterpret_cast<const char*>(&timeout), sizeof(timeout));
      setsockopt(socket, SOL_SOCKET, SO_SNDTIMEO, reinterpret_cast<const char*>(&timeout), sizeof(timeout));
      try {
        Serve(socket);
      } catch (const std::exception&) {
        Respond(socket, "500 Internal Server Error");
      }
      shutdown(socket, SD_SEND);
      closesocket(socket);
    }
  }
}

int ServerPort() {
  return g_port;
}

Json RemoteTool(int port, const char* tool, const Json& arguments, DWORD timeoutMs) {
  const SOCKET socket = ::socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
  if (socket == INVALID_SOCKET) throw std::runtime_error("Could not open a socket.");
  setsockopt(socket, SOL_SOCKET, SO_RCVTIMEO, reinterpret_cast<const char*>(&timeoutMs), sizeof(timeoutMs));
  setsockopt(socket, SOL_SOCKET, SO_SNDTIMEO, reinterpret_cast<const char*>(&timeoutMs), sizeof(timeoutMs));
  sockaddr_in address{};
  address.sin_family = AF_INET;
  address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
  address.sin_port = htons(static_cast<u_short>(port));
  std::string response;
  try {
    if (connect(socket, reinterpret_cast<const sockaddr*>(&address), sizeof(address)) != 0) {
      throw std::runtime_error("GameControl on port " + std::to_string(port) + " does not answer.");
    }
    const Json request(jsoncons::json_object_arg, {{"jsonrpc", "2.0"}, {"id", 1}, {"method", "tools/call"},
                                                   {"params", Json(jsoncons::json_object_arg, {{"name", tool}, {"arguments", arguments}})}});
    std::string body;
    request.dump(body);
    char header[160];
    const int size = std::snprintf(header, sizeof(header),
      "POST /mcp HTTP/1.1\r\nHost: 127.0.0.1:%d\r\nContent-Type: application/json\r\nContent-Length: %zu\r\nConnection: close\r\n\r\n",
      port, body.size());
    if (!SendAll(socket, {header, static_cast<std::size_t>(size)}) || !SendAll(socket, body)) {
      throw std::runtime_error("Could not send the request to port " + std::to_string(port) + '.');
    }
    while (ReadMore(socket, response)) {
    }
  } catch (...) {
    closesocket(socket);
    throw;
  }
  closesocket(socket);
  const auto bodyStart = response.find("\r\n\r\n");
  if (bodyStart == response.npos) throw std::runtime_error("No answer from port " + std::to_string(port) + '.');
  const Json reply = Json::parse(std::string_view(response).substr(bodyStart + 4));
  if (reply.contains("error")) throw std::runtime_error(reply.at("error").get_value_or<std::string>("message", "error"));
  const Json& result = reply.at("result");
  const std::string text = result.at("content").at(0).at("text").as<std::string>();
  if (result.get_value_or<bool>("isError", false)) throw std::runtime_error(text);
  return Json::parse(text);
}

bool StartServer(int port, const RoHostApi* host) {
  WSADATA data;
  if (WSAStartup(MAKEWORD(2, 2), &data) != 0) {
    host->Log("%s: could not start Winsock", kName);
    return false;
  }
  for (int attempt = 0; attempt < 10; ++attempt) {
    const SOCKET listener = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (listener == INVALID_SOCKET) break;
    const BOOL exclusive = TRUE;
    sockaddr_in address{};
    address.sin_family = AF_INET;
    address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    address.sin_port = htons(static_cast<u_short>(port + attempt));
    if (setsockopt(listener, SOL_SOCKET, SO_EXCLUSIVEADDRUSE, reinterpret_cast<const char*>(&exclusive), sizeof(exclusive)) == 0 &&
        bind(listener, reinterpret_cast<const sockaddr*>(&address), sizeof(address)) == 0 && listen(listener, 16) == 0) {
      g_listener = listener;
      g_port = port + attempt;
      break;
    }
    closesocket(listener);
  }
  if (g_listener == INVALID_SOCKET) {
    host->Log("%s: no free local port from %d to %d", kName, port, port + 9);
    WSACleanup();
    return false;
  }
  const HANDLE thread = CreateThread(nullptr, 0, &ServerThread, nullptr, 0, nullptr);
  if (!thread) {
    host->Log("%s: could not start MCP server thread", kName);
    closesocket(g_listener);
    g_listener = INVALID_SOCKET;
    WSACleanup();
    return false;
  }
  CloseHandle(thread);
  host->Log("%s: MCP server at http://127.0.0.1:%d/mcp", kName, g_port);
  return true;
}
}
