#ifndef RAGEXE_PLUGIN_GAMECONTROL_CONTROL_H
#define RAGEXE_PLUGIN_GAMECONTROL_CONTROL_H

#include <jsoncons/json.hpp>
#include <optional>

struct RoHostApi;
class CMode;
class CGameMode;

namespace gamecontrol {
  inline constexpr char kName[] = "GameControl";
  using Json = jsoncons::ojson;

  enum class Tool {
    Chat, State, CloseDialogs, Respawn, Login, WaitFrames, Wait, FreezeClock, Screenshot,
    Logout, SwitchCharacter, Characters, Servers, SelectServer,
    CreateCharacter, CancelCreation, ScheduleDeletion, CancelDeletion, BackToLogin,
    RenameCharacter, MoveCharacter, Dialog, DialogAnswer,
    Form, FormSet, FormSubmit, FormCheck, FormSelect,
    AllyChat, ClanChat, PublicChat, BattlefieldChat,
    // Actions.cpp: generic message, state readers and named game actions.
    SendMsg,
    // Input.cpp: keyboard and mouse through the game's own input system.
    Key, Hover, Click,
    Actors, Inventory, Character, NpcDialog, Windows, Social, Trade,
    Move, Attack, Stop, PickUp, Talk, NpcNext, NpcChoose, NpcInput, NpcClose,
    UseItem, Equip, Unequip, DropItem, ItemInfo, RaiseStat, RaiseSkill, UseSkill, SetShortcut,
    TradeRequest, TradeRespond, TradeAddItem, TradeAddZeny, TradeLock, TradeExecute, TradeCancel,
    Follow, PartyCreate, PartyInvite, PartyLeave, PartyRespond, FriendAdd, FriendRespond,
    Sit, Emote, OpenWindow, Whisper, GuildChat, PartyChat,
#define GC_ACTION(handler, ...) handler,
#include "Dedicated.inc"
#undef GC_ACTION
    // Host.cpp: off the game thread.
    PluginList, PluginSet, PluginEnable, PluginDisable, ClientRestart, ClientLaunch, Instances,
    // Internal: the game's own quit (MM_QUIT), used by client_restart.
    Quit,
    Extensions, Describe, Get, Set, Invoke, Query,
  };

  // What the instance registry records about the game (written by the game thread on change).
  struct RegistryState {
    std::string mode, account, character, map;
    int perfMonitorPort = 0;
    bool operator==(const RegistryState&) const = default;
  };

  Json Call(Tool tool, const Json& arguments);
  // Input.cpp (game thread). game_click steps over frames: nullopt until it has pressed and released.
  bool InstallInput(const RoHostApi* host);
  Json GameKey(const Json& arguments);
  Json GameHover(const Json& arguments);
  std::optional<Json> GameClick(const Json& arguments, bool started);
  void AbandonClick();
  bool StartServer(int port, const RoHostApi* host);
  int ServerPort();
  // Actions.cpp (game thread), for game_wait.
  bool WindowShown(const Json& window);
  unsigned CountActors(CGameMode& game, const std::string& name, const std::string& kind);
  bool InstallPanel(const RoHostApi* host);
  void UpdatePanel(CGameMode* game, ULONGLONG now);
  void LogAction(const char* tool, bool failed, ULONGLONG elapsed);
  // Validate every key against plugins\<plugin>.toml, then replace the file once.
  void SaveSettings(const std::string& plugin, const Json& values);
  // The installed manifest's category (plugins\<plugin>.toml), or "" when unreadable.
  std::string PluginCategory(const std::string& plugin);
  // A tool call on another client's GameControl (127.0.0.1:port); its result, or throws its error text.
  Json RemoteTool(int port, const char* tool, const Json& arguments, DWORD timeoutMs);

  // Host.cpp
  void InitHost();
  Json CallHost(Tool tool, const Json& arguments);
  void RememberLogin(const std::string& user, const std::string& password, unsigned slot);
  void RememberSlot(unsigned slot);
  std::string LoginUser();
  void WriteRegistry(const RegistryState& state);
  int CurrentPerfMonitorPort();

  // Game thread only, with the world ready: add HP, SP and AP; return whether this job has traits.
  bool AddCharacterVitals(Json& result);
  Json MonsterImmunity();

  // Game thread only. mode is the running mode; game is set once the world is ready.
  Json SendGameMessage(const Json& arguments, CMode& mode, CGameMode* game);
  // Game thread only, with the world ready: every tool after SendMsg in Tool.
  Json RunAction(Tool tool, const Json& arguments, CGameMode& game);
  Json RunGeneric(Tool tool, const Json& arguments, CGameMode& game);
  bool Matches(const Json& actual, const std::string& op, const Json& expected);
  Json RunForm(Tool tool, const Json& arguments);
}

#endif
