// Enabled: CGameMode::Update and CLoginMode::Update handle MCP commands before each mode's frame work.
// WindowProc toggles the developer panel with Pause/Break. The same updates service its controls.
// CGameMode::ReceiveBroadcast observes the map server's @monsterignore confirmation for game_character.
//
// Game tools run on the game thread between frames and end in the call a player's click or key ends in
// (evidence per action: GameActions-survey.md; rodecomp paths below):
//   game_logout, game_switch_character, game_login
//                      the Esc or death menu's return to character selection (MM_RESTART, 1). Wait for the server
//                      and the client to reopen selection, then switch and login use the slot and Game Start buttons.
//   game_send_msg      any game message: CMode::SendMsg (MM_*), UIWindow::SendMsg on an open window (UM_*) or
//                      CPlayer::SendMsg (AM_*). Dedicated actions use the client's domain-specific handlers.
//   game_wait          checked in RunPending each frame like game_wait_frames: ModeName/GameReady for modes, MapName and
//                      PlayerCell for map, and for still the player's cell plus CView::camera (target, pitch, yaw,
//                      distance) unchanged for N renderer frames. Its own timeout (1-60 s) replaces the 5 s default.
//   game_key/_hover/_click
//                      the game's own input path, never the system's (Input.cpp): WindowProc key messages, CMouse's
//                      pending pointer and buttons. Work with the window minimized.
//   game_actors/_inventory/_character/_npc_dialog/_windows/_social/_trade
//                      read CWorld actors/items/skills, CSession inventory/stats/skills/party/friends/trade lists, the
//                      say/choose/input windows and UIWindowMgr::rendered; nothing is changed.
//   game_move          CPlayer AM_REQ_MOVE, as a ground click (GameMode.cpp:9392), after CGameMode::IsValidCell.
//   game_attack        MM_SETLOCKONMOUSE + CGameMode::RequestPlayerAction (attack mode 2 once, 0 repeat, as Ctrl).
//   game_stop          AM_CANCELATTACK + MM_CANCEL_LOCKON, clears the follow target, AM_REQ_MOVE to the own cell.
//   game_pick_up       CPlayer AM_PROCEEDPICKUPITEM, as an item click (GameModeActorPick.cpp:1021).
//   game_talk          MM_CONTACTNPC: the NPC click builds the same CZ_CONTACTNPC packet inline, not in a function.
//   game_npc_*         UISayDialogWnd/UIChooseWnd/UINpcEditDialogWnd/UINpcTextEditDialogWnd UM_COMMAND (ID_NEXT, ID_OK,
//                      ID_CANCEL) with the list selection or edit text set first, as their buttons.
//   game_use_item, game_equip, game_unequip, game_drop_item
//                      MM_USEITEM, MM_WEAR_EQUIP(_ARROW), MM_TAKE_OFF_EQUIP, MM_ITEMTHROW: what the inventory/equip
//                      double click and the drop count window send.
//   game_item_info     WID_ITEMCOLLECTIONWND UM_ITEMEXPLANATION, as the inventory right click; returns its viewer lines.
//   game_raise_stat    MM_STATUS_CHANGE(SP_STR + stat, 1), as the status window +.  game_raise_skill: MM_UPGRADE_SKILLLEVEL.
//   game_use_skill     CPlayer AM_PROCEEDSKILL / AM_PROCEEDGROUNDSKILL + AM_SET_SKILL_USE_LEVEL (a click while the skill
//                      hangs); self skills MM_USE_SKILL with the own id, as SKILLTYPE_TOME.
//   game_set_shortcut  CSession::AssignShortcut, what a skill or item dropped on UIShortCutWnd ends in: it sets the slot and
//                      sends MM_SHORTCUT_KEY_CHANGE, so the server keeps the bar.
//   game_trade_*       MM_REQ_EXCHANGE_ITEM, UIExchangeAcceptWnd ID_OK/ID_CANCEL, MM_ADD_EXCHANGE_ITEM,
//                      MM_CONCLUDE/EXEC/CANCEL_EXCHANGE_ITEM (CUIExchangeUI's own functions are not exported).
//   game_follow        g_hoverActorGid = the player's GID, as Shift+right click; CGameMode::Update then walks after it.
//   game_party_*       MM_MAKE_GROUP + MM_CONFORM_MAKEGROUP (/organize and the settings window's OK), MM_REQ_JOIN_GROUP,
//                      MM_REQ_LEAVE_GROUP, UIJoinPartyAcceptWnd ID_OK/ID_CANCEL.
//   game_friend_*      UIWindowMgr::RequestAddFriend (the actor menu), UIJoinFriendAcceptWnd ID_OK/ID_CANCEL.
//   game_sit           CPlayer AM_REQ_SIT, what Insert and /sit end in (a toggle: sent only when the state differs).
//   game_emote         MM_REQ_EMOTION(id, base pack) as Alt+number, or MM_CASH_EMOTION(name).
//   game_open_window   UIBasicInfoWnd UM_COMMAND (ID_STATUS, ID_ITEMS...), the hotkeys' path; messenger tab mode.
//   game_whisper       MM_WHISPERMSG(name) with the line in the chat input, as the whisper name box.
//   game_chat          unchanged: the chat box's parser covers slash commands, emotion words, %party, $guild.
//
// Off the game thread (Host.cpp): plugin_list/plugin_set/plugin_enable/plugin_disable read plugins\status.txt and the
// installed plugins\<Name>.toml, and edit <Name>.toml (`value = ...` line only) and plugins\disabled.txt with the
// plugin manager's rules (scripts/plugin_toml.py), each through a temp file replaced in one step. client_restart quits
// through MM_QUIT on the game thread and relaunches with the same exe, arguments, folder and environment (beside this
// client when AllowMultipleInstances is loaded, else from a waiting PowerShell after this one exits; under a debugger it
// only quits). client_launch starts another client the same way (AllowMultipleInstances required).
//
// Instance registry, for routers that drive several clients: <client folder>\instances\<pid>.json, one JSON object
//   {pid, exe, cwd, args, started, gamecontrol_port, perfmonitor_port, mode, account, character, map, updated}
// (exe/cwd absolute UTF-8, args the command line after the exe, started/updated local ISO "YYYY-MM-DDTHH:MM:SS",
// perfmonitor_port from PerfMonitor.dll's optional PerfMonitor_Port export or null, mode login|char_select|loading|
// game, account/character/map null until known). Written through a temp file and replaced when one of the fields
// changes (checked twice a second), deleted when the plugin unloads on a clean exit. An entry whose pid is not a
// live process of that exe is stale: readers ignore it and game_instances deletes it.
//
// game_freeze_clock pins every clock the game and the graphics plugins animate with, through ro::HookSystem:
//   winmm!timeGetTime          the game's clock: GetSkipFrameCount (frame steps for effects, actors, water, camera),
//                              actor motion, SmoothSprites, RendererDX12's FPS counter;
//   kernel32!GetTickCount      map animations (SmoothMapAnimations, the game's startTick), ThirdPerson, MagicPowerGlow;
//   kernel32!GetTickCount64    GraphicsCore post effects, RealTimeShadows, EffectParticlePool;
//   kernel32!QueryPerformanceCounter
//                              std::chrono::steady_clock (CharacterParticleBundle, LitWindows, WeatherEffects,
//                              GraphicsCore FrameMeasure), EnhancedWater ripples, SmoothMapAnimations' fine clock;
//   kernel32!GetSystemTimeAsFileTime, GetSystemTimePreciseAsFileTime
//                              DayNightCycle, and _Xtime_get_ticks behind CTimeScheduler (timed schedules).
// GetLocalTime/GetSystemTime are left alone: the game reads them for chat timestamps, file names and date checks, not
// to animate.
// Only two threads see pinned values: the game's main thread (recorded by the Update detours) and RendererDX12's
// render and recording threads (their start address lies in RendererDX12.dll, NtQueryInformationThread), which run
// the world, stage and draw callbacks with the RenderThread setting. The MCP server, sound, loading and other plugins'
// threads read the real clocks. On the main thread the network keeps a running clock: CGameMode::SendSyncRequest and
// CLoginMode::SendKeepalive (and the CConnection::Send stamps inside them) see real time minus the offset, so the
// 12-second keepalives continue while frozen. Frozen, every pinned read returns the value it had when the tool ran;
// resumed, each clock reads real time minus an offset that grows by the frozen span, so it continues with no jump.
// Before the first freeze the detours only check a flag and call the original.
// Frozen, CGameMode::Update still runs a frame with no game step (GetSkipFrameCount 0) on every rendered frame: its
// CWorld::OnProcess pass steps what ignores g_updateTick (actors' effectLaunchCnt, which relaunches EF_SIGHT and
// EF_RUWACH; the aura and cast effects CRagEffect::OnProcess steps every frame). CWorld::OnProcess is skipped on the
// main thread while frozen. Effects that draw with rand() (lightning, pyramids) get the same sequence every frame:
// srand is reset to the frozen timeGetTime at each frozen game frame.
// game_screenshot hide_fps and game_wait stable leave DebugTools' FPS counter out (DebugTools_HideFps) of the frames
// they capture; stable compares the hashes of two captures `frames` apart, since the renderer's temporal passes take
// about 60 frames to settle on a frozen picture.
#include "Control.h"
#include "RoPlugin.h"

#include "Client/Mode/CGameMode.h"
#include "Client/Mode/CLoginMode.h"
#include "Client/Mode/ModeMessage.h"
#include "Client/Mode/ModeMgr.h"
#include "Client/Replay/Replay.h"
#include "Client/Session/Session.h"
#include "Contents/Camera/Camera.h"
#include "Contents/Configuration/ServiceConfiguration.h"
#include "Contents/Configuration/ServiceEnums.h"
#include "Contents/Map/MapInfoMgr.h"
#include "Client/Mode/ModeFade.h"
#include "Contents/World/World.h"
#include "Network/TextEncoding.h"
#include "Render/Renderer.h"
#include "UI/Chat/UINewChatWnd.h"
#include "UI/Edit/UIEditCtrl.h"
#include "UI/GameSettings/TalkType.h"
#include "UI/Lists/UIListBox.h"
#include "UI/Login/UILoginWnd.h"
#include "UI/Login/UINewMakeCharWnd.h"
#include "UI/Login/UIChangeNameWnd.h"
#include "UI/Dialogs/UIMessageBox.h"
#include "UI/Dialogs/UINoticeConfirmWnd.h"
#include "UI/Dialogs/UISayDialogWnd.h"
#include "UI/Text/UITagTextViewer.h"
#include "UI/Dialogs/UINormalMB.h"
#include "UI/Text/UITextViewer.h"
#include "UI/Buttons/UIBmpRadioBtn.h"
#include "Contents/Tables/ForbiddenWords.h"
#include "UI/Login/UINewSelectCharWnd.h"
#include "UI/Login/UISelectServerWnd.h"
#include "UI/Window/UIEnums.h"
#include "UI/Window/UIWindowMgr.h"
#include "UI/Window/WindowId.h"

#include <algorithm>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <memory>
#include <stdexcept>
#include <timeapi.h>

namespace gamecontrol {
namespace {
  constexpr DWORD kTimeoutMs = 5000;

  // Clocks (game_freeze_clock). Written on the main thread only; g_engaged and g_frozen publish them.
  template <class T>
  struct Pin {
    T frozen = 0;  // the value pinned threads read while frozen
    T offset = 0;  // real minus shown, grown by every frozen span
  };
  enum class View { Real, Running, Shown };

  std::atomic<bool> g_engaged{false};
  std::atomic<bool> g_frozen{false};
  unsigned g_frozenSeed;  // srand value of every frozen frame: the frozen timeGetTime
  DWORD g_mainThread;
  std::uintptr_t g_renderBegin, g_renderEnd;  // RendererDX12.dll's image, once known
  using QueryThread = LONG(NTAPI*)(HANDLE, ULONG, PVOID, ULONG, PULONG);
  QueryThread g_queryThread;
  thread_local int t_renderThread;  // 0 unknown, 1 RendererDX12's, 2 another
  thread_local int t_network;       // inside a keepalive sender

  decltype(&::timeGetTime) g_timeGetTime;
  decltype(&::GetTickCount) g_getTickCount;
  decltype(&::GetTickCount64) g_getTickCount64;
  decltype(&::QueryPerformanceCounter) g_queryPerformanceCounter;
  decltype(&::GetSystemTimeAsFileTime) g_getSystemTimeAsFileTime;
  decltype(&::GetSystemTimePreciseAsFileTime) g_getSystemTimePreciseAsFileTime;
  Pin<DWORD> g_pinTime, g_pinTick;
  Pin<ULONGLONG> g_pinTick64, g_pinFileTime;
  Pin<LONGLONG> g_pinCounter;

  bool RenderThread() {
    if (t_renderThread == 0) {
      if (!g_renderEnd) return false;  // decided once RendererDX12 is known
      std::uintptr_t start = 0;
      constexpr ULONG kThreadQuerySetWin32StartAddress = 9;
      g_queryThread(GetCurrentThread(), kThreadQuerySetWin32StartAddress, &start, sizeof(start), nullptr);
      t_renderThread = start >= g_renderBegin && start < g_renderEnd ? 1 : 2;
    }
    return t_renderThread == 1;
  }

  // A graphics driver can run synchronously on the game thread. Its timers must
  // advance even in a paused scene (nvoglv32 divides by the measured interval).
  // Resolve once at first freeze, before publishing g_engaged to the render thread.
  struct ImageRange { std::uintptr_t start, end; };
  // System timer hooks still run during CRT destruction. Keep the range table
  // trivially destructible and immutable once published.
  ImageRange g_clockImages[32]{};
  unsigned g_clockCount = 0;

  void AddClockImage(HMODULE module) {
    if (!module) return;
    const auto* base = reinterpret_cast<const std::uint8_t*>(module);
    const auto* dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(base);
    const auto* nt = reinterpret_cast<const IMAGE_NT_HEADERS*>(base + dos->e_lfanew);
    const auto start = reinterpret_cast<std::uintptr_t>(base);
    g_clockImages[g_clockCount++] = {start, start + nt->OptionalHeader.SizeOfImage};
  }

  View CurrentView(const void* caller) {
    if (!g_engaged.load(std::memory_order_acquire)) return View::Real;
    const auto pc = reinterpret_cast<std::uintptr_t>(caller);
    bool allowed = false;
    for (unsigned i = 0; i < g_clockCount; ++i) {
      const auto& range = g_clockImages[i];
      if (pc >= range.start && pc < range.end) { allowed = true; break; }
    }
    if (!allowed) return View::Real;
    if (GetCurrentThreadId() == g_mainThread) return t_network ? View::Running : View::Shown;
    return RenderThread() ? View::Shown : View::Real;
  }

  template <class T>
  T Shown(const Pin<T>& pin, T real, View view) {
    if (view == View::Real) return real;
    if (view == View::Shown && g_frozen.load(std::memory_order_acquire)) return pin.frozen;
    return real - pin.offset;
  }

  DWORD WINAPI TimeGetTimeDetour() {
    return Shown(g_pinTime, g_timeGetTime(), CurrentView(_ReturnAddress()));
  }

  DWORD WINAPI GetTickCountDetour() {
    return Shown(g_pinTick, g_getTickCount(), CurrentView(_ReturnAddress()));
  }

  ULONGLONG WINAPI GetTickCount64Detour() {
    return Shown(g_pinTick64, g_getTickCount64(), CurrentView(_ReturnAddress()));
  }

  BOOL WINAPI QueryPerformanceCounterDetour(LARGE_INTEGER* counter) {
    const BOOL result = g_queryPerformanceCounter(counter);
    if (result) counter->QuadPart = Shown(g_pinCounter, counter->QuadPart, CurrentView(_ReturnAddress()));
    return result;
  }

  ULONGLONG FileTimeValue(const FILETIME& time) {
    return (static_cast<ULONGLONG>(time.dwHighDateTime) << 32) | time.dwLowDateTime;
  }

  void ShowFileTime(FILETIME* time, const void* caller) {
    const View view = CurrentView(caller);
    if (view == View::Real) return;
    const ULONGLONG value = Shown(g_pinFileTime, FileTimeValue(*time), view);
    time->dwLowDateTime = static_cast<DWORD>(value);
    time->dwHighDateTime = static_cast<DWORD>(value >> 32);
  }

  void WINAPI GetSystemTimeAsFileTimeDetour(FILETIME* time) {
    g_getSystemTimeAsFileTime(time);
    ShowFileTime(time, _ReturnAddress());
  }

  void WINAPI GetSystemTimePreciseAsFileTimeDetour(FILETIME* time) {
    g_getSystemTimePreciseAsFileTime(time);
    ShowFileTime(time, _ReturnAddress());
  }

  ULONGLONG RealTickCount64() {
    return g_getTickCount64();
  }

  // Main thread: real clock values minus the current offsets, i.e. the running clock.
  template <class T>
  T Running(const Pin<T>& pin, T real) {
    return real - pin.offset;
  }

  void SetFrozen(bool frozen) {
    if (frozen == g_frozen.load(std::memory_order_relaxed)) return;
    LARGE_INTEGER counter;
    g_queryPerformanceCounter(&counter);
    FILETIME time;
    g_getSystemTimePreciseAsFileTime(&time);
    const DWORD now = g_timeGetTime(), tick = g_getTickCount();
    const ULONGLONG tick64 = g_getTickCount64(), fileTime = FileTimeValue(time);
    if (frozen) {
      if (!g_clockCount) {
        AddClockImage(GetModuleHandleA(nullptr));
        for (const auto* name : {"GraphicsCore.dll", "DayNightCycle.dll", "EnhancedWater.dll", "Grass.dll", "Trees.dll",
                                 "WeatherEffects.dll", "Foliage.dll", "LitWindows.dll", "TorchFire.dll", "Critters.dll",
                                 "SmoothSprites.dll", "SmoothMapAnimations.dll", "SimulationClock.dll", "BenchmarkScene.dll"})
          AddClockImage(GetModuleHandleA(name));
      }
      if (!g_renderEnd) {
        if (const auto* module = reinterpret_cast<const std::uint8_t*>(GetModuleHandleA("RendererDX12.dll"))) {
          const auto* dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(module);
          const auto* nt = reinterpret_cast<const IMAGE_NT_HEADERS*>(module + dos->e_lfanew);
          g_renderBegin = reinterpret_cast<std::uintptr_t>(module);
          g_renderEnd = g_renderBegin + nt->OptionalHeader.SizeOfImage;
        }
      }
      g_pinTime.frozen = Running(g_pinTime, now);
      g_pinTick.frozen = Running(g_pinTick, tick);
      g_pinTick64.frozen = Running(g_pinTick64, tick64);
      g_pinCounter.frozen = Running(g_pinCounter, counter.QuadPart);
      g_pinFileTime.frozen = Running(g_pinFileTime, fileTime);
      g_frozenSeed = g_pinTime.frozen;
      g_engaged.store(true, std::memory_order_release);
      g_frozen.store(true, std::memory_order_release);
    } else {
      // Shown value now == the frozen one: the clocks continue from where they stopped.
      g_pinTime.offset = now - g_pinTime.frozen;
      g_pinTick.offset = tick - g_pinTick.frozen;
      g_pinTick64.offset = tick64 - g_pinTick64.frozen;
      g_pinCounter.offset = counter.QuadPart - g_pinCounter.frozen;
      g_pinFileTime.offset = fileTime - g_pinFileTime.frozen;
      g_frozen.store(false, std::memory_order_release);
    }
  }

  // Keepalive senders run on the running clock, so the server keeps hearing from a frozen client.
  struct NetworkScope {
    NetworkScope() { ++t_network; }
    ~NetworkScope() { --t_network; }
  };
  void (CGameMode::*g_sendSyncRequest)(bool);
  void (CLoginMode::*g_sendKeepalive)();

  struct SyncHook : CGameMode {
    void SendSyncRequestDetour(bool force) {
      if (!g_engaged.load(std::memory_order_relaxed)) return (this->*g_sendSyncRequest)(force);
      const NetworkScope scope;
      (this->*g_sendSyncRequest)(force);
    }
  };

  struct KeepaliveHook : CLoginMode {
    void SendKeepaliveDetour() {
      if (!g_engaged.load(std::memory_order_relaxed)) return (this->*g_sendKeepalive)();
      const NetworkScope scope;
      (this->*g_sendKeepalive)();
    }
  };
  enum class LoginStep { Start, OpeningLogin, Authenticating, ReturningToSelection, EnteringGame };

  struct Request {
    explicit Request(Tool tool) : tool(tool) {}
    ~Request() { SecureZeroMemory(password.data(), password.size()); }

    Tool tool;
    ULONGLONG deadline = 0;
    std::string text;
    std::string password;
    unsigned number = 0;
    Json arguments;  // the action tools read their own arguments on the game thread

    // Only the main thread touches progress; completion is protected by the mailbox lock.
    bool processing = false;
    bool started = false;
    LoginStep loginStep = LoginStep::Start;
    ULONGLONG selectionReadyAt = 0;
    unsigned initialFrame = 0;
    unsigned closed = 0;
    // game_wait: what was seen on the last frame (for "still" and the timeout message) and since when.
    std::string seen;
    ULONGLONG startedAt = 0;
    unsigned stillSince = 0;
    float camera[5] = {};
    // game_wait stable: the last capture's hash, and the frame a requested capture waits to be drawn after.
    std::string lastHash;
    unsigned captureFrame = 0;
    bool capturing = false;
    bool done = false;
    Json result;
    std::exception_ptr error;
  };

  // The HTTP server handles one request at a time. The frame holds its own reference so a timeout
  // can remove a request even while native code is running a nested modal loop.
  SRWLOCK g_lock = SRWLOCK_INIT;
  CONDITION_VARIABLE g_completed = CONDITION_VARIABLE_INIT;
  std::shared_ptr<Request> g_pending;

  void (CGameMode::*g_gameUpdate)();
  void (CWorld::*g_worldOnProcess)();
  void (CLoginMode::*g_loginUpdate)();
  decltype(&CGameMode::ReceiveBroadcast) g_receiveBroadcast;
  std::optional<bool> g_monsterImmunity;

  bool GameReady(const CGameMode* mode) {
    return mode && mode->running && !mode->isInitializing && mode->scene && mode->scene->player;
  }

  bool IsOpen(WindowId id) {
    const UIWindow* window = g_windowMgr.LookupWindow(id);
    return window && window->geometry.visible != WINDOW_HIDDEN;
  }

  const char* ModeName(const CGameMode* game, const CLoginMode* login) {
    if (game) return GameReady(game) ? "game" : "loading";
    if (!login || !login->running) return "loading";
    switch (login->cursorType) {
    case LOGIN_STATE_SELECT_CHARACTER:
    case LOGIN_STATE_CREATE_CHARACTER:
    case LOGIN_STATE_REQUEST_CREATE_CHARACTER:
    case LOGIN_STATE_REQUEST_DELETE_CHARACTER:
    case LOGIN_STATE_SELECT_UNION_CHARACTER:
      return "char_select";
    case LOGIN_STATE_REQUEST_SELECT_CHARACTER:
    case LOGIN_STATE_CONNECT_ZONE_SERVER:
    case LOGIN_STATE_SELECT_MAP:
    case LOGIN_STATE_REQUEST_SELECT_MAP:
      return "loading";
    default:
      return "login";
    }
  }

  // game_wait: one check per frame on the game thread; nullopt keeps the request pending until it holds. request.seen
  // keeps a description of the last frame, which Call reports if the deadline passes first.
  void HideFps(unsigned frames);
  bool RequestReadback();
  Json Screenshot(const Request& request);

  std::optional<Json> Wait(Request& request, CGameMode* game, const CLoginMode* login) {
    const auto& args = request.arguments;
    const std::string until = args.at("until").as_string();
    const unsigned frame = g_renderer ? g_renderer->frame : 0;
    if (!request.started) {
      request.started = true;
      request.initialFrame = frame;
      request.stillSince = frame;
    }
    const std::string mode = ModeName(game, login);
    Json state(jsoncons::json_object_arg, {{"until", until}, {"mode", mode}, {"frames", frame - request.initialFrame}});
    std::string map;
    int x = 0, y = 0;
    if (GameReady(game)) {
      map = ToUtf8(game->MapName(), g_textCodePage);
      game->PlayerCell(&x, &y);
      state.insert_or_assign("map", map);
      state.insert_or_assign("x", x);
      state.insert_or_assign("y", y);
    }
    std::string seen = "mode " + mode + (map.empty() ? std::string() : ", map " + map + " at " + std::to_string(x) + "," + std::to_string(y));
    AcquireSRWLockExclusive(&g_lock);  // Call reads it on the server thread after a timeout
    request.seen = std::move(seen);
    ReleaseSRWLockExclusive(&g_lock);

    bool met = false;
    if (until == "property") {
      if (!args.contains("extension") || !args.contains("path") || args.at("path").as_string().empty() ||
          args.contains("equals") == args.contains("value") || (args.contains("equals") && args.contains("operator")))
        throw std::invalid_argument("property needs extension, path and either equals or value with an optional operator");
      if (GameReady(game)) {
        Json value = RunGeneric(Tool::Get, args, *game);
        met = Matches(value, args.get_value_or<std::string>("operator", "=="), args.at(args.contains("equals") ? "equals" : "value"));
        std::string last = args.at("path").as_string() + " = " + value.to_string().substr(0, 256);
        AcquireSRWLockExclusive(&g_lock);
        request.seen = std::move(last);
        ReleaseSRWLockExclusive(&g_lock);
        state.insert_or_assign("value", std::move(value));
      }
    } else if (until == "ready") {
      met = true;
    } else if (until == "login" || until == "char_select" || until == "game") {
      met = mode == until;
    } else if (until == "map") {
      std::string want = args.at("map").as_string();
      if (want.size() < 4 || want.compare(want.size() - 4, 4, ".rsw") != 0) want += ".rsw";
      met = !map.empty() && _stricmp(map.c_str(), want.c_str()) == 0 &&
            (!args.contains("cell") || (args.at("cell")[0].as<int>() == x && args.at("cell")[1].as<int>() == y));
    } else if (until == "still" || until == "settled") {
      if (!GameReady(game)) {
        request.stillSince = frame;
      } else {
        // The cell and the camera (its target, angles and distance) as of this frame: any change restarts the count.
        const CameraState& c = game->camera->camera;
        const float now[5] = {c.target.x + 1e4f * float(x), c.target.z + 1e4f * float(y), c.pitch, c.yaw, c.distance};
        if (std::memcmp(now, request.camera, sizeof(now)) != 0) request.stillSince = frame;
        std::memcpy(request.camera, now, sizeof(now));
      }
      // settled: also the map's fade-in over (CMode::DrawFadeIn draws for 255 ms from g_modeFadeTick, armed by
      // fadeInRequested) and its name banner gone (CMapInfoMgr::DrawMapName deletes m_display when it ends).
      if (until == "settled" && GameReady(game)) {
        const bool fading = game->fadeInRequested != 0 || timeGetTime() - g_modeFadeTick < 255;
        const bool banner = g_mapInfoMgr && g_mapInfoMgr->m_display;
        if (fading || banner) request.stillSince = frame;
        request.seen += fading ? ", fading in" : banner ? ", map name shown" : "";
      }
      const unsigned needed = args.contains("frames") ? args.at("frames").as<unsigned>() : 10;
      met = GameReady(game) && frame - request.stillSince >= std::max(needed, 1u);
    } else if (until == "stable") {
      // Two captures `frames` apart (default 30) with the same hash, FPS counter left out. Each asks a fresh frame
      // like game_screenshot, then reads it once it has been drawn.
      const unsigned gap = args.contains("frames") ? std::max(args.at("frames").as<unsigned>(), 1u) : 30;
      if (!request.capturing && (request.lastHash.empty() || frame - request.captureFrame >= gap)) {
        HideFps(3);
        RequestReadback();
        request.capturing = true;
        request.captureFrame = frame;
      } else if (request.capturing && frame != request.captureFrame) {
        request.capturing = false;
        request.captureFrame = frame;
        request.text = "C:\\dumps\\gc_stable.bmp";
        CreateDirectoryA("C:\\dumps", nullptr);
        std::string hash = Screenshot(request).at("hash").as_string();
        met = hash == request.lastHash;
        request.lastHash = std::move(hash);
        state.insert_or_assign("hash", request.lastHash);
      }
      request.seen += request.lastHash.empty() ? ", no capture yet" : ", last hash " + request.lastHash;
    } else if (until == "frames") {
      met = frame - request.initialFrame >= args.at("frames").as<unsigned>();
    } else if (until == "window") {
      const Json& window = args.at("window");
      const bool want = !window.is_object() || !window.contains("open") || window.at("open").as<bool>();
      const bool shown = (GameReady(game) || login) && WindowShown(window.is_object() ? window.at("id") : window);
      request.seen += shown ? ", window open" : ", window closed";
      // Opened, also wait two drawn frames: CustomUI builds a window's document the first time it opens and its
      // layout can settle a frame later.
      if (shown != want) request.stillSince = frame;
      met = shown == want && (!want || frame - request.stillSince >= 2);
    } else if (until == "actors") {
      const Json& actors = args.at("actors");
      const unsigned want = actors.contains("count") ? actors.at("count").as<unsigned>() : 1;
      const unsigned have = GameReady(game) ? CountActors(*game, actors.contains("name") ? actors.at("name").as_string() : std::string(),
                                                          actors.contains("kind") ? actors.at("kind").as_string() : std::string()) : 0;
      request.seen += ", " + std::to_string(have) + " matching actors";
      state.insert_or_assign("actors", have);
      met = have >= want;
    } else {
      throw std::invalid_argument("until must be ready, login, char_select, game, map, still, settled, stable, frames, window, actors or property.");
    }
    if (!met) return std::nullopt;
    state.insert_or_assign("waited_ms", RealTickCount64() - request.startedAt);
    return state;
  }

  // The logged-in character's name, once the game world exists.
  std::string CharacterName(const CGameMode* game) {
    return GameReady(game) ? ToUtf8(g_session.DecodePlayerName(), g_textCodePage) : std::string();
  }

  Json State(CGameMode* game, const CLoginMode* login) {
    Json result(jsoncons::json_object_arg, {{"mode", ModeName(game, login)}});
    const std::string character = CharacterName(game);
    result.insert_or_assign("instance", Json(jsoncons::json_object_arg, {{"pid", GetCurrentProcessId()}, {"port", ServerPort()},
                                                                         {"character", character.empty() ? Json::null() : Json(character)}}));
    result.insert_or_assign("clock_frozen", g_frozen.load(std::memory_order_relaxed));
    if (GameReady(game)) {
      int x, y;
      game->PlayerCell(&x, &y);
      result.insert_or_assign("map", ToUtf8(game->MapName(), g_textCodePage));
      result.insert_or_assign("x", x);
      result.insert_or_assign("y", y);
      AddCharacterVitals(result);
      result.insert_or_assign("dead", game->isPlayerDead != 0);
      result.insert_or_assign("actors", game->scene->actors.size());
      result.insert_or_assign("modal_open", g_windowMgr.Top() != nullptr);
      result.insert_or_assign("options_open", IsOpen(WID_ESCOPTIONWND) || IsOpen(WID_GAMESETTINGSUI));
    }
    return result;
  }

  void Chat(CGameMode& mode, const std::string& text) {
    std::string line = FromUtf8(text, g_textCodePage);
    if (line.find("<ITEML>") != std::string::npos || line.find("</ITEML>") != std::string::npos ||
        line.find("<NAVIL>") != std::string::npos || line.find("</NAVIL>") != std::string::npos) {
      throw std::invalid_argument("Chat links require an item or destination selected in the client.");
    }
    if (const auto end = line.find('\n'); end != std::string::npos) line.resize(end);
    if (line.empty() || line.size() > 361) {
      throw std::invalid_argument("Chat text must be 1 to 361 bytes in the client's encoding.");
    }
    if (g_serviceType == ServiceAmerica && !g_session.ValidateCharacterName(line.c_str())) {
      throw std::invalid_argument("The client rejected this text for the current service language.");
    }
    if (auto* chat = g_windowMgr.chatWnd; chat && line.front() != '/' && chat->m_whisperEdit->Length() != 0) {
      g_windowMgr.SetChatInputText(line.c_str());
      mode.SendMsg(MM_WHISPERMSG, reinterpret_cast<int>(chat->m_whisperEdit->Text()), 0, 0, 0);
      return;
    }
    if (g_session.ProcessEmotionShortcut(line.c_str()) != 0) return;

    // Match the chat box's parser and mode dispatch, including hooks that supply additional slash commands.
    std::string parts[3];
    int type;
    const int offset = g_session.GetTalkType(line.c_str(), &type, parts);
    if (offset != -1) g_windowMgr.SetChatInputText(line.c_str() + offset);
    mode.SendMsg(MM_PROCESS_TALK_TYPE, type, reinterpret_cast<int>(parts), 0, 0);
  }

  Json Dialog(const CLoginMode* login, const Json* reply) {
    auto* box = g_windowMgr.Top();
    const bool warning = !box && login && login->cursorType == LOGIN_STATE_WARNING;
    const bool license = !box && login && login->cursorType == LOGIN_STATE_LICENSE;
    if (warning) box = g_windowMgr.LookupWindow(WID_NOTICECONFIRMWND);
    if (license) box = g_windowMgr.LookupWindow(WID_SAYDIALOGWND);
    auto* say = license ? dynamic_cast<UISayDialogWnd*>(box) : nullptr;
    UITextViewer* viewer = nullptr;
    if (auto* message = dynamic_cast<UIMessageBox*>(box); message && !message->protectedMessage) viewer = message->viewer;
    else if (auto* normal = dynamic_cast<UINormalMB*>(box); normal && normal->m_keepOpen) viewer = normal->m_viewer;
    if (auto* notice = dynamic_cast<UINoticeConfirmWnd*>(box); warning && notice) viewer = notice->m_viewer;
    if ((!viewer && !(say && say->m_viewer && !say->m_responsePending)) ||
        (!warning && !license && (g_windowMgr.modalResponse || g_windowMgr.activeWindowId))) {
      if (reply) throw std::runtime_error("No answerable message box.");
      return Json(jsoncons::json_object_arg, {{"open", g_windowMgr.Top() != nullptr}, {"answerable", false}});
    }
    std::string text;
    auto append = [&](const auto& lines) {
      for (const auto& line : lines) {
        if (!text.empty()) text += '\n';
        text += ToUtf8(line, g_textCodePage);
      }
    };
    if (say) append(say->m_viewer->m_texts);
    else append(viewer->lines);
    if (reply && (text.empty() || !reply->contains("text") || !reply->at("text").is_string() || reply->at("text").as_string_view() != text)) {
      throw std::invalid_argument("Read the current nonempty message text before responding.");
    }
    Json answers(jsoncons::json_array_arg);
    for (UIWindow* button : box->m_children) {
      auto* choice = dynamic_cast<UIBitmapButton*>(button);
      if (!choice || choice->Disabled() || button->geometry.visible == WINDOW_HIDDEN) continue;
      const int id = button->geometry.id;
      const char* answer = id == ID_YES ? "yes" : id == ID_NO ? "no" : id == ID_OK ? "ok" : id == ID_CANCEL ? "cancel" : nullptr;
      if (license) answer = id == ID_NEXT ? "agree" : id == ID_CLOSE ? "disagree" : nullptr;
      if (!answer) continue;
      if (reply && reply->contains("answer") && reply->at("answer").is_string() && reply->at("answer").as_string_view() == answer) {
        box->SendMsg(button, UM_COMMAND, id, 0, 0, 0);
        return Json(jsoncons::json_object_arg, {{"answered", answer}});
      }
      answers.push_back(answer);
    }
    if (reply) throw std::invalid_argument("That answer is not offered.");
    return Json(jsoncons::json_object_arg, {{"open", true}, {"answerable", !text.empty() && !answers.empty()}, {"text", text}, {"answers", std::move(answers)}});
  }

  void CancelModal(UIWindow& window) {
    // Use the negative button even on confirmations configured with Yes as their default.
    for (const int id : {ID_CANCEL, ID_NO, ID_CLOSE, ID_OK}) {
      for (UIWindow* button : window.m_children) {
        if (button->geometry.id == id) {
          window.SendMsg(button, UM_COMMAND, id, 0, 0, 0);
          return;
        }
      }
    }
    // The window manager uses this response when dismissing a modal without a button.
    g_windowMgr.modalResponse = ID_NO;
  }

  std::optional<Json> CloseDialogs(Request& request) {
    if (UIWindow* modal = g_windowMgr.Top()) {
      if (auto* message = dynamic_cast<UIMessageBox*>(modal); message && message->protectedMessage) {
        throw std::runtime_error("This message requires manual input.");
      }
      if (g_windowMgr.modalResponse == 0 && g_windowMgr.activeWindowId == 0) {
        CancelModal(*modal);
        ++request.closed;
      }
      // CloseWindow refuses while a modal is stacked; let the game's modal loop unwind first.
      return std::nullopt;
    }
    for (const WindowId id : {WID_RESTARTWND, WID_REBIRTHWND, WID_ESCOPTIONWND, WID_GAMESETTINGSUI}) {
      if (IsOpen(id) && g_windowMgr.CloseWindow(id)) ++request.closed;
    }
    return Json(jsoncons::json_object_arg, {{"closed", request.closed}});
  }

  void Respawn(CGameMode& mode) {
    if (!mode.isPlayerDead) throw std::runtime_error("The player is not dead.");
    if (g_windowMgr.Top()) throw std::runtime_error("Close the modal message box before respawning.");
    // The death menu's confirmed save-point action, not the distinct MM_REBIRTH resurrection action.
    mode.SendMsg(MM_RESTART, 0, 0, 0, 0);
    for (const WindowId id : {WID_RESTARTWND, WID_REBIRTHWND, WID_ESCOPTIONWND}) {
      if (IsOpen(id)) g_windowMgr.CloseWindow(id);
    }
  }

  void ReturnToSelection(CGameMode& game) {
    if (!GameReady(&game) || g_replayAnimationScaling) throw std::runtime_error("Enter a live game world before logging out.");
    // UIEscOptionWnd also saves character data and stops party recruitment. The death menus have their own button.
    const WindowId menu = game.isPlayerDead ? (IsOpen(WID_REBIRTHWND) ? WID_REBIRTHWND : WID_RESTARTWND) : WID_ESCOPTIONWND;
    UIWindow* window = g_windowMgr.EnsureWindow(menu);
    if (!window) throw std::runtime_error("The client cannot open the logout menu right now.");
    window->SendMsg(nullptr, UM_COMMAND, game.isPlayerDead ? ID_TO_CHARACTER_SELECT : ID_RETURN_TO_CHARACTER_SELECT, 0, 0, 0);
  }

  std::string TextArgument(const Json&, const char*, unsigned);
  unsigned NumberArgument(const Json&, const char*, unsigned);

  void SelectSlot(UINewSelectCharWnd& window, unsigned slot, bool moving = false) {
    if (window.m_gameStartPending || window.m_slotsPerPage <= 0 || slot >= static_cast<unsigned>(window.m_totalSlots) ||
        g_windowMgr.LookupWindow(WID_NEWMAKECHARWND)) throw std::runtime_error("Character slot unavailable.");
    const int page = slot / window.m_slotsPerPage;
    while (window.m_page != page) {
      const int previous = window.m_page;
      window.SendMsg(nullptr, UM_COMMAND, previous < page ? ID_NEXT_PAGE : ID_PREV_PAGE, 0, 0, 0);
      if (window.m_page == previous) throw std::runtime_error("Character page unavailable.");
    }
    // The selection window's context action selects an empty slot without opening creation.
    window.SendMsg(window.m_slotButtons2[slot % window.m_slotsPerPage], UM_COMMAND, ID_SLOT, moving ? 0xE2 : 0, 0, 0);
    if (g_charInfo.slot != slot) throw std::runtime_error("The client did not select the requested character slot.");
  }

  Json ManageCharacter(Request& request, CLoginMode* login) {
    if (!login || g_windowMgr.Top() || g_frozen.load()) throw std::runtime_error("Resume the clock and open character selection without a dialog.");
    if (request.tool == Tool::BackToLogin) {
      if (login->cursorType == LOGIN_STATE_SELECT_SERVER) login->SendMsg(LMM_CANCEL, 0, 0, 0, 0);
      else if (login->cursorType == LOGIN_STATE_SELECT_CHARACTER && g_session.m_loginModeFlag == 1) login->SendMsg(LMM_GOTO_LOGIN, 0, 0, 0, 0);
      else throw std::runtime_error("Return to login is not available here.");
      return Json(jsoncons::json_object_arg, {{"ok", true}});
    }
    if (request.tool == Tool::CancelCreation) {
      auto* creator = g_windowMgr.LookupWindow(WID_NEWMAKECHARWND);
      if (!creator) throw std::runtime_error("Character creation is not open.");
      creator->SendMsg(nullptr, UM_COMMAND, ID_CANCEL, 0, 0, 0);
      return Json(jsoncons::json_object_arg, {{"ok", true}});
    }
    auto* window = g_windowMgr.newSelectCharWnd;
    const unsigned slot = request.number;
    if (login->cursorType != LOGIN_STATE_SELECT_CHARACTER || !window || slot >= static_cast<unsigned>(window->m_totalSlots)) {
      throw std::runtime_error("Open character selection and choose a valid slot.");
    }
    const auto* info = reinterpret_cast<const CharacterInfo*>(login->SendMsg(MM_QUERYCHARICTORINFO, slot, 0, 0, 0));
    const auto& args = request.arguments;
    if (request.tool == Tool::MoveCharacter) {
      const unsigned to = NumberArgument(args, "destination", 255);
      if (!info || info->gid != NumberArgument(args, "gid", UINT_MAX) || info->deleteDate || info->slotChangeCount <= 0 ||
          to >= static_cast<unsigned>(window->m_maxCharacters) || window->m_slotStatus[to] != 1 || login->SendMsg(MM_QUERYCHARICTORINFO, to, 0, 0, 0)) {
        throw std::invalid_argument("Choose a movable character and an empty destination slot.");
      }
      SelectSlot(*window, slot);
      SelectSlot(*window, to, true);
      window->m_slotMoveSource = slot;
      window->SendMsg(nullptr, UM_COMMAND, SELECTCHAR_BUTTON_SLOT_MOVE_CONFIRM, 0, 0, 0);
      return Json(jsoncons::json_object_arg, {{"prompted", true}});
    }
    const bool rename = request.tool == Tool::RenameCharacter;
    if (rename && (!info || info->gid != NumberArgument(args, "gid", UINT_MAX) || info->deleteDate || info->nameChangeCount <= 0)) {
      throw std::invalid_argument("No matching character with a rename available.");
    }
    if (!rename && request.tool != Tool::CreateCharacter) {
      if (!info || info->gid != NumberArgument(args, "gid", UINT_MAX)) throw std::invalid_argument("Slot and character ID do not match.");
      const bool cancel = request.tool == Tool::CancelDeletion;
      if (cancel != (info->deleteDate != 0)) throw std::runtime_error("The deletion status has changed.");
      if (!cancel && TextArgument(args, "confirm_name", 96) != ToUtf8(std::string(info->name, strnlen(info->name, sizeof info->name)), g_textCodePage)) {
        throw std::invalid_argument("Character name does not match.");
      }
      SelectSlot(*window, slot);
      if (cancel && (!window->m_slotMap.count(slot) || static_cast<unsigned>(window->m_slotMap.at(slot)) != info->gid)) {
        throw std::runtime_error("No matching pending deletion.");
      }
      window->SendMsg(nullptr, UM_COMMAND, cancel ? SELECTCHAR_BUTTON_CANCEL_DELETE : SELECTCHAR_BUTTON_DELETE, 0, 0, 0);
      return Json(jsoncons::json_object_arg, {{"requested", true}});
    }
    if (!rename && (info || slot >= static_cast<unsigned>(g_session.m_producibleSlotCount) || window->m_slotStatus[slot] != 1)) {
      throw std::runtime_error("Choose an empty unlocked slot.");
    }
    const auto text = TextArgument(args, "name", 92);
    const auto name = FromUtf8(text, g_textCodePage);
    if (name.size() < 4 || name.size() > 23 || ToUtf8(name, g_textCodePage) != text || name.find_first_of("<>") != name.npos ||
        g_session.HasControlCharacter(name) || g_session.IsBlankString(name.c_str()) || !g_forbiddenWords.Allows(name.c_str()) ||
        (g_serviceType == ServiceAmerica && !g_session.ValidateCharacterName(name.c_str()))) throw std::invalid_argument("Invalid character name.");
    if (rename) {
      SelectSlot(*window, slot);
      window->SendMsg(nullptr, UM_COMMAND, ID_CHANGE_NAME, 0, 0, 0);
      auto* editor = g_windowMgr.changeNameWnd;
      if (!editor || editor->m_character != info || !editor->IsNameWithinLimit(name, 24)) throw std::runtime_error("Cannot rename this character.");
      editor->m_edit->SetText(name.c_str());
      if (name != editor->m_edit->Text()) throw std::runtime_error("The client rejected the new name.");
      editor->SendMsg(nullptr, UM_COMMAND, ID_OK, 0, 0, 0);
      if (!request.done) throw std::runtime_error("The client did not request rename confirmation.");
      return Json::null();
    }
    const auto race = args.contains("race") ? TextArgument(args, "race", 5) : "human";
    const auto sex = args.contains("sex") ? TextArgument(args, "sex", 6) : "";
    if (race != "human" && (race != "doram" || !g_session.m_makeableDoram)) throw std::invalid_argument("Race unavailable.");
    if (!sex.empty() && sex != "male" && sex != "female") throw std::invalid_argument("Invalid sex.");
    const unsigned hair = args.contains("hair") ? NumberArgument(args, "hair", race == "doram" ? 6 : 23) : 1;
    const unsigned color = args.contains("color") ? NumberArgument(args, "color", 8) : 0;
    if (!hair) throw std::invalid_argument("Hair styles start at 1.");
    SelectSlot(*window, slot);
    if (!g_windowMgr.LookupWindow(WID_NEWMAKECHARWND)) window->SendMsg(nullptr, UM_COMMAND, ID_MAKE, window->m_pageSlot, 0, 0);
    auto* creator = static_cast<UINewMakeCharWnd*>(g_windowMgr.LookupWindow(WID_NEWMAKECHARWND));
    if (!creator || creator->m_character.slot != slot) throw std::runtime_error("Character creation did not open for that slot.");
    creator->SendMsg(creator->m_raceViews[race == "doram"], UM_COMMAND, ID_SLOT, 0, 0, 0);
    if (!sex.empty()) creator->SendMsg(creator->m_genderButtons[sex == "male"], UM_COMMAND, MAKECHAR_BUTTON_GENDER, 0, 0, 0);
    creator->SendMsg(creator->m_hairStyleButtons[hair - 1], UM_COMMAND, MAKECHAR_BUTTON_HAIR_STYLE, 0, 0, 0);
    creator->SendMsg(creator->m_hairColorButtons[color], UM_COMMAND, ID_RADIOBTN, 0x1EF, 0, 0);
    creator->m_nameEdit->SetText(name.c_str());
    if (name != creator->m_nameEdit->Text()) throw std::runtime_error("The name edit did not accept the requested name.");
    creator->SendMsg(creator, UM_COMMAND, ID_OK, 0, 0, 0);
    if (login->pendingCursorType != LOGIN_STATE_REQUEST_CREATE_CHARACTER) throw std::runtime_error("Character creation refused by the client.");
    return Json(jsoncons::json_object_arg, {{"requested", true}});
  }

  void EnterCharacter(CLoginMode& login, UINewSelectCharWnd& window, unsigned slot) {
    const auto* info = reinterpret_cast<const CharacterInfo*>(login.SendMsg(MM_QUERYCHARICTORINFO, slot, 0, 0, 0));
    if (!info || info->deleteDate || slot >= static_cast<unsigned>(window.m_totalSlots)) {
      throw std::runtime_error("That character slot is empty, unavailable, or pending deletion.");
    }
    // ID_OK would enter a nested blocking confirmation for a blocked character.
    for (int i = 0; i < g_session.blockedCharacterCount; ++i) {
      if (g_session.m_blockedCharacters[i].gid == info->gid) throw std::runtime_error("That character is blocked.");
    }
    SelectSlot(window, slot);
    window.SendMsg(nullptr, UM_COMMAND, ID_OK, 0, 0, 0);
    if (!window.m_gameStartPending) throw std::runtime_error("The client refused to enter with that character.");
  }

  void SelectOnlyEntry(const char* missing, const char* multiple) {
    auto* window = static_cast<UISelectServerWnd*>(g_windowMgr.LookupWindow(WID_SELECTSERVERWND));
    if (!window || window->m_serverList->lines.empty()) throw std::runtime_error(missing);
    if (window->m_serverList->lines.size() != 1) throw std::runtime_error(multiple);
    window->m_serverList->SendMsg(nullptr, UM_SETCURITEM, 0, 0, 0, 0);
    window->SendMsg(nullptr, UM_COMMAND, ID_OK, 0, 0, 0);
  }

  std::optional<Json> Login(Request& request, CGameMode* game, CLoginMode* login) {
    // CMode::FadeOutMode spins on timeGetTime between modes; a pinned clock would strand the game thread there.
    if (g_frozen.load(std::memory_order_relaxed)) throw std::runtime_error("Resume the game clock before changing characters or modes.");
    if (g_windowMgr.Top()) throw std::runtime_error("Close the client dialog before logging in, logging out or switching characters.");
    if (game) {
      if (request.loginStep == LoginStep::EnteringGame) {
        if (!GameReady(game)) return std::nullopt;
        if (g_session.selectedCharacterSlot != static_cast<int>(request.number)) {
          throw std::runtime_error("The client entered the game with a different character slot.");
        }
        RememberSlot(request.number);
        return State(game, nullptr);
      }
      if (request.tool == Tool::Login) throw std::runtime_error("Already in game; use game_switch_character instead.");
      if (request.loginStep == LoginStep::Start) {
        ReturnToSelection(*game);
        request.loginStep = LoginStep::ReturningToSelection;
      }
      // Only the server's restart acknowledgement switches modes. Never resend while waiting for it.
      return std::nullopt;
    }
    if (!login || !login->running || login->pendingCursorType != -1) return std::nullopt;
    if (request.loginStep == LoginStep::ReturningToSelection && login->cursorType == LOGIN_STATE_CONNECT_CHARACTER_SERVER) {
      return std::nullopt;
    }
    if (request.loginStep != LoginStep::EnteringGame && request.tool != Tool::Login && login->cursorType != LOGIN_STATE_SELECT_CHARACTER) {
      throw std::runtime_error("Expected a running game or the character selection screen.");
    }
    // Character-list and password-state replies can each rebuild selection and clear a pending transfer.
    if (login->cursorType == LOGIN_STATE_SELECT_CHARACTER && request.loginStep != LoginStep::EnteringGame) {
      if (!g_windowMgr.newSelectCharWnd || login->receivedCharacterCount || g_windowMgr.LookupWindow(WID_WAITWND)) {
        request.selectionReadyAt = 0;
        return std::nullopt;
      }
      const auto now = RealTickCount64();
      if (!request.selectionReadyAt) request.selectionReadyAt = now + 250;
      if (now < request.selectionReadyAt) return std::nullopt;
    }
    if (request.tool == Tool::Logout && g_windowMgr.newSelectCharWnd) return State(nullptr, login);
    if (login->cursorType == LOGIN_STATE_MOBILE_OTP || g_windowMgr.LookupWindow(WID_LOGINOTPWND) ||
        g_windowMgr.LookupWindow(WID_SECONDPASSWORDINPUTWND) || g_windowMgr.LookupWindow(WID_SECONDPASSWORDEDITWND)) {
      throw std::runtime_error("Automated login does not support OTP or secondary passwords.");
    }

    if (request.tool == Tool::Login && request.loginStep == LoginStep::Start && request.text.empty() &&
        login->cursorType != LOGIN_STATE_SELECT_CHARACTER) {
      throw std::invalid_argument("Supply user and password to log in from outside character selection.");
    }
    switch (login->cursorType) {
    case LOGIN_STATE_WARNING:
      if (request.loginStep != LoginStep::Start) throw std::runtime_error("The client returned to the startup screen.");
      if (UIWindow* notice = g_windowMgr.LookupWindow(WID_NOTICECONFIRMWND)) {
        notice->SendMsg(nullptr, UM_COMMAND, ID_OK, 0, 0, 0);
        request.loginStep = LoginStep::OpeningLogin;
        return std::nullopt;
      }
      break;
    case LOGIN_STATE_LOGIN: {
      if (request.loginStep == LoginStep::Authenticating || request.loginStep == LoginStep::EnteringGame) {
        throw std::runtime_error("Login failed; the client returned to the password screen.");
      }
      auto* window = static_cast<UILoginWnd*>(g_windowMgr.LookupWindow(WID_LOGINWND));
      if (!window) break;
      const std::string user = FromUtf8(request.text, g_textCodePage);
      std::string password = FromUtf8(request.password, g_textCodePage);
      if (user.size() < 4 || user.size() > 24 || password.size() < 6 || password.size() > 24) {
        SecureZeroMemory(password.data(), password.size());
        throw std::invalid_argument("The client requires a 4 to 24 byte user name and a 6 to 24 byte password.");
      }
      // Never replace saved credentials with unused input when resuming from character selection.
      RememberLogin(request.text, request.password, request.number);
      SecureZeroMemory(request.password.data(), request.password.size());
      request.password.clear();
      window->idEdit->SetText(user.c_str());
      window->idPlaceholder = window->passwordPlaceholder = false;
      window->passwordEdit->mask = '*';
      window->passwordEdit->SetText(password.c_str());
      SecureZeroMemory(password.data(), password.size());
      window->SendMsg(nullptr, UM_COMMAND, ID_LOGIN, 0, 0, 0);
      request.loginStep = LoginStep::Authenticating;
      return std::nullopt;
    }
    case LOGIN_STATE_SELECT_SERVER:
      if (request.loginStep == LoginStep::EnteringGame) throw std::runtime_error("The client returned to server selection.");
      SelectOnlyEntry("There is no login server to select.", "Select a server manually when more than one is offered.");
      return std::nullopt;
    case LOGIN_STATE_SELECT_CHARACTER:
      // Already past the password screen (an earlier call, or a player): enter with the requested slot.
      if (request.loginStep == LoginStep::EnteringGame) throw std::runtime_error("The client returned to character selection.");
      if (auto* window = g_windowMgr.newSelectCharWnd) {
        EnterCharacter(*login, *window, request.number);
        request.loginStep = LoginStep::EnteringGame;
        return std::nullopt;
      }
      break;
    case LOGIN_STATE_SELECT_MAP:
      if (request.loginStep != LoginStep::EnteringGame) break;
      SelectOnlyEntry("There is no entry map to select.", "Select an entry map manually when more than one is offered.");
      return std::nullopt;
    default:
      if (request.loginStep != LoginStep::Start) return std::nullopt;
      break;
    }
    throw std::runtime_error("The client is not at a supported login or character selection screen.");
  }

  // DebugTools' FPS counter (setting Fps) is drawn over the world: hide_fps leaves it out of the next frames, so two
  // screenshots of the same picture hash the same. Without DebugTools there is no counter and nothing to do.
  void HideFps(unsigned frames) {
    static const auto hide = [] {
      const HMODULE tools = GetModuleHandleA("DebugTools.dll");
      return tools ? reinterpret_cast<void (*)(unsigned)>(GetProcAddress(tools, "DebugTools_HideFps")) : nullptr;
    }();
    if (hide) hide(frames);
  }

  // Asks a retained frame from a plugin renderer whose flip-discard buffer cannot be read after Present.
  bool RequestReadback() {
    const HMODULE core = GetModuleHandleA("RendererCore.dll");
    auto prepare = core ? reinterpret_cast<bool (*)()>(GetProcAddress(core, "RendererCore_RequestReadback")) : nullptr;
    return prepare && prepare();
  }

  // The last drawn frame through the renderer's own screenshot path (format 0, BMP); RendererDX12 with RenderThread
  // waits there for the frames queued so far. The pixel bytes are hashed from the written file.
  Json Screenshot(const Request& request) {
    if (!g_renderer) throw std::runtime_error("The client has no renderer yet.");
    const unsigned frame = g_renderer->frame;
    std::string path = request.text, native;
    if (path.empty()) {
      CreateDirectoryA("C:\\dumps", nullptr);
      path = native = "C:\\dumps\\gc_" + std::to_string(frame) + ".bmp";
    } else {
      native = FromUtf8(path, CP_ACP);
      if (native.empty() || ToUtf8(native, CP_ACP) != path) {
        throw std::invalid_argument("path must be representable in the system's ANSI code page.");
      }
    }
    if (!g_renderer->SaveBitmap(native.c_str(), nullptr)) throw std::runtime_error("The renderer could not save the screenshot.");

    std::ifstream file(native, std::ios::binary);
    BITMAPFILEHEADER header;
    BITMAPINFOHEADER info;
    if (!file.read(reinterpret_cast<char*>(&header), sizeof(header)) || !file.read(reinterpret_cast<char*>(&info), sizeof(info)) ||
        header.bfType != 0x4D42 || !file.seekg(header.bfOffBits)) {
      throw std::runtime_error("The saved screenshot is not a readable BMP file.");
    }
    std::uint64_t hash = 0xCBF29CE484222325ull;
    char buffer[65536];
    while (file.read(buffer, sizeof(buffer)) || file.gcount() > 0) {
      for (std::streamsize i = 0; i < file.gcount(); ++i) {
        hash = (hash ^ static_cast<unsigned char>(buffer[i])) * 0x100000001B3ull;
      }
    }
    char hex[17];
    std::snprintf(hex, sizeof(hex), "%016llx", static_cast<unsigned long long>(hash));
    return Json(jsoncons::json_object_arg, {{"path", path}, {"width", info.biWidth}, {"height", std::abs(info.biHeight)},
                                            {"frame", frame}, {"hash", std::string(hex)}});
  }

  std::optional<Json> Dispatch(Request& request, CGameMode* game, CLoginMode* login) {
    switch (request.tool) {
    case Tool::State:
      return State(game, login);
    case Tool::Dialog: return Dialog(login, nullptr);
    case Tool::DialogAnswer: return Dialog(login, &request.arguments);
    case Tool::Windows:
    case Tool::Form:
    case Tool::FormSet:
    case Tool::FormCheck:
    case Tool::FormSelect:
    case Tool::FormSubmit: return RunForm(request.tool, request.arguments);
    case Tool::MoveCharacter:
    case Tool::RenameCharacter:
    case Tool::CreateCharacter:
    case Tool::CancelCreation:
    case Tool::BackToLogin:
    case Tool::ScheduleDeletion:
    case Tool::CancelDeletion:
      return ManageCharacter(request, login);
    case Tool::Characters: {
      if (!login || login->cursorType != LOGIN_STATE_SELECT_CHARACTER || !g_windowMgr.newSelectCharWnd) {
        throw std::runtime_error("Open character selection first.");
      }
      Json characters(jsoncons::json_array_arg);
      for (int i = 0; i < login->characterCount; ++i) {
        const auto& info = login->characters[i];
        characters.push_back(Json(jsoncons::json_object_arg, {
          {"character_slot", static_cast<int>(info.slot)}, {"gid", info.gid},
          {"name", ToUtf8(std::string(info.name, strnlen(info.name, sizeof info.name)), g_textCodePage)},
          {"map", ToUtf8(std::string(info.mapName, strnlen(info.mapName, sizeof info.mapName)), g_textCodePage)},
          {"job", info.job}, {"base_level", info.level}, {"job_level", info.jobLevel}, {"delete_date", info.deleteDate},
          {"renames", info.nameChangeCount}, {"slot_changes", info.slotChangeCount}}));
      }
      return Json(jsoncons::json_object_arg, {{"slots", g_windowMgr.newSelectCharWnd->m_totalSlots}, {"characters", std::move(characters)}});
    }
    case Tool::Servers:
    case Tool::SelectServer: {
      auto* window = static_cast<UISelectServerWnd*>(g_windowMgr.LookupWindow(WID_SELECTSERVERWND));
      if (!login || !window || !window->m_serverList ||
          (login->cursorType != LOGIN_STATE_SELECT_SERVER && login->cursorType != LOGIN_STATE_SELECT_MAP)) {
        throw std::runtime_error("No server or map selection is open.");
      }
      const auto& lines = window->m_serverList->lines;
      if (request.tool == Tool::Servers) {
        Json entries(jsoncons::json_array_arg);
        for (const auto& line : lines) entries.push_back(ToUtf8(line, g_textCodePage));
        return Json(jsoncons::json_object_arg, {{"choices", std::move(entries)}});
      }
      if (g_frozen.load() || g_windowMgr.Top()) throw std::runtime_error("Resume the clock and close dialogs first.");
      if (request.number >= lines.size()) throw std::invalid_argument("No such selection row.");
      window->m_serverList->SendMsg(nullptr, UM_SETCURITEM, request.number, 0, 0, 0);
      window->SendMsg(nullptr, UM_COMMAND, ID_OK, 0, 0, 0);
      return Json(jsoncons::json_object_arg, {{"ok", true}});
    }
    case Tool::FreezeClock:
      SetFrozen(request.number != 0);
      return Json(jsoncons::json_object_arg, {{"clock_frozen", request.number != 0}});
    case Tool::Screenshot:
      // hide_fps: the counter is left out of the next three frames and the shot waits for one of them. A
      // flip-discard buffer cannot be read after Present: request a retained frame before capturing it rather than
      // returning an old scene or blocking the game.
      if (!request.started && g_renderer) {
        if (request.number) HideFps(3);
        if (RequestReadback() | (request.number != 0)) {
          request.initialFrame = g_renderer->frame;
          request.started = true;
          return std::nullopt;
        }
      }
      if (request.started && g_renderer && request.initialFrame == g_renderer->frame) return std::nullopt;
      return Screenshot(request);
    case Tool::Wait:
      return Wait(request, game, login);
    case Tool::WaitFrames:
      if (!request.started) {
        request.initialFrame = g_renderer->frame;
        request.started = true;
      }
      // Present advances the renderer's counter; skipped updates do not count as frames.
      if (g_renderer->frame - request.initialFrame < request.number) return std::nullopt;
      return Json(jsoncons::json_object_arg, {{"frames", request.number}});
    case Tool::Login:
    case Tool::Logout:
    case Tool::SwitchCharacter:
      return Login(request, game, login);
    case Tool::Quit: {
      // The game's own quit (CMode::SendMsg MM_QUIT, ModeBaseEvents.cpp:16): saves user data, ends the mode loop, and
      // WinMain returns, so plugins and the registry entry are cleaned up as on a normal exit.
      CMode* mode = game ? static_cast<CMode*>(game) : static_cast<CMode*>(login);
      if (!mode) throw std::runtime_error("No mode is running.");
      mode->SendMsg(MM_QUIT, 0, 0, 0, 0);
      return Json(jsoncons::json_object_arg, {{"quitting", true}});
    }
    case Tool::SendMsg: {
      CMode* mode = game ? static_cast<CMode*>(game) : static_cast<CMode*>(login);
      if (!mode || !mode->running) throw std::runtime_error("No mode is running.");
      return SendGameMessage(request.arguments, *mode, GameReady(game) ? game : nullptr);
    }
    case Tool::Key:
      if (g_frozen.load()) throw std::runtime_error("Resume the clock first.");
      return GameKey(request.arguments);
    case Tool::Hover:
      return GameHover(request.arguments);
    case Tool::Click: {
      if (g_frozen.load()) throw std::runtime_error("Resume the clock first.");
      const bool started = request.started;
      request.started = true;
      try {
        return GameClick(request.arguments, started);
      } catch (...) {
        AbandonClick();
        throw;
      }
    }
    default:
      break;
    }

    if (request.tool == Tool::CloseDialogs && login) {
      if (!g_windowMgr.Top()) return Json(jsoncons::json_object_arg, {{"closed", request.closed}});
      return CloseDialogs(request);
    }
    if (!GameReady(game)) throw std::runtime_error("No game world is running; enter the game first.");
    if ((request.tool == Tool::ReplayExit || request.tool == Tool::ReplayRestart || request.tool == Tool::ExitGame) && g_frozen.load()) {
      throw std::runtime_error("Resume the clock before leaving the current mode.");
    }
    if (request.tool == Tool::CloseDialogs) return CloseDialogs(request);
    if (g_windowMgr.Top()) throw std::runtime_error("Resolve the open dialog first with game_dialog and game_dialog_answer.");
    if (request.tool >= Tool::Extensions && request.tool <= Tool::Query) return RunGeneric(request.tool, request.arguments, *game);
    if (request.tool == Tool::Chat) Chat(*game, request.text);
    else if (request.tool == Tool::Respawn) Respawn(*game);
    else return RunAction(request.tool, request.arguments, *game);
    return Json(jsoncons::json_object_arg, {{"ok", true}});
  }

  // Instance registry: rewritten when the mode, account, character, map or PerfMonitor's port changes. Compared
  // twice a second, not every frame.
  RegistryState g_registry;
  ULONGLONG g_registryCheck;

  void UpdateRegistry(CGameMode* game, const CLoginMode* login) {
    const ULONGLONG now = RealTickCount64();
    if (now < g_registryCheck) return;
    g_registryCheck = now + 500;
    RegistryState state;
    state.mode = ModeName(game, login);
    state.account = LoginUser();
    state.character = CharacterName(game);
    if (GameReady(game)) state.map = ToUtf8(game->MapName(), g_textCodePage);
    state.perfMonitorPort = CurrentPerfMonitorPort();
    if (state == g_registry) return;
    g_registry = std::move(state);
    WriteRegistry(g_registry);
  }

  void RunPending(CGameMode* game, CLoginMode* login) {
    UpdateRegistry(game, login);
    UpdatePanel(GameReady(game) ? game : nullptr, RealTickCount64());
    if (!TryAcquireSRWLockShared(&g_lock)) return;
    const auto request = g_pending && !g_pending->done ? g_pending : nullptr;
    ReleaseSRWLockShared(&g_lock);
    if (!request || RealTickCount64() >= request->deadline) return;
    if (request->processing) {
      if (request->tool == Tool::CloseDialogs || request->tool == Tool::DialogAnswer) return;
      // WaitModal pumps Update recursively. Release the single HTTP worker so the caller
      // can inspect and answer the prompt without timing out or repeating the action.
      if (g_windowMgr.Top()) {
        Json pending(jsoncons::json_object_arg, {{"pending_dialog", true}});
        AcquireSRWLockExclusive(&g_lock);
        request->result = std::move(pending);
        request->done = true;
        WakeConditionVariable(&g_completed);
        ReleaseSRWLockExclusive(&g_lock);
      }
      return;
    }

    request->processing = true;
    std::optional<Json> result;
    std::exception_ptr error;
    try {
      result = Dispatch(*request, game, login);
    } catch (const std::exception&) {
      error = std::current_exception();
    }
    request->processing = false;
    if (request->done || (!result && !error)) return;

    AcquireSRWLockExclusive(&g_lock);
    if (result) request->result = std::move(*result);
    request->error = std::move(error);
    request->done = true;
    WakeConditionVariable(&g_completed);
    ReleaseSRWLockExclusive(&g_lock);
  }

  struct GameHook : CGameMode {
    void ReceiveBroadcastDetour(const unsigned char* packet) {
      // ZC_NOTIFY_PLAYERCHAT holds a 2-byte id and length, then the server's text. Only match the exact
      // rAthena confirmations; ordinary player chat includes the sender's name.
      if (!g_replayAnimationScaling) {
        const unsigned length = packet[2] | (packet[3] << 8);
        if (length > 4 && length <= 365) {
          auto text = std::string_view(reinterpret_cast<const char*>(packet + 4), length - 4);
          text = text.substr(0, text.find('\0'));
          if (text == "You are now immune to attacks.") g_monsterImmunity = true;
          else if (text == "Returned to normal state.") g_monsterImmunity = false;
        }
      }
      (this->*g_receiveBroadcast)(packet);
    }

    void UpdateDetour() {
      g_mainThread = GetCurrentThreadId();
      RunPending(this, nullptr);
      if (g_frozen.load(std::memory_order_acquire)) std::srand(g_frozenSeed);
      // Frozen, GetSkipFrameCount stays 0, and CGameMode::Update sends its time sync (the keepalive) only on a frame
      // that steps: send it here instead. It waits g_gameTickInterval on the running clock between two, as the game.
      if (g_frozen.load(std::memory_order_acquire)) (this->*&CGameMode::SendSyncRequest)(false);
      (this->*g_gameUpdate)();
    }
  };

  // Frozen: the frame-without-a-step pass does not run (see the header comment).
  struct WorldHook : CWorld {
    void OnProcessDetour() {
      if (g_frozen.load(std::memory_order_acquire) && GetCurrentThreadId() == g_mainThread) return;
      (this->*g_worldOnProcess)();
    }
  };

  struct LoginHook : CLoginMode {
    void UpdateDetour() {
      g_mainThread = GetCurrentThreadId();
      g_monsterImmunity.reset();
      RunPending(nullptr, this);
      (this->*g_loginUpdate)();
    }
  };

  std::string TextArgument(const Json& arguments, const char* name, unsigned maxBytes) {
    if (arguments.contains(name) && arguments.at(name).is_string()) {
      const auto value = arguments.at(name).as_string_view();
      if (!value.empty() && value.size() <= maxBytes && value.find('\0') == value.npos) return std::string(value);
    }
    throw std::invalid_argument(std::string(name) + " must be a nonempty string within the input limit, without NUL bytes.");
  }

  unsigned NumberArgument(const Json& arguments, const char* name, unsigned max) {
    if (arguments.contains(name) && arguments.at(name).is_uint64()) {
      const auto value = arguments.at(name).as<std::uint64_t>();
      if (value <= max) return static_cast<unsigned>(value);
    }
    throw std::invalid_argument(std::string(name) + " must be an integer from 0 to " + std::to_string(max) + '.');
  }

  bool BoolArgument(const Json& arguments, const char* name) {
    if (arguments.contains(name) && arguments.at(name).is_bool()) return arguments.at(name).as<bool>();
    throw std::invalid_argument(std::string(name) + " must be true or false.");
  }
}

Json Call(Tool tool, const Json& arguments) {
  if (tool >= Tool::PluginList && tool <= Tool::Instances) return CallHost(tool, arguments);
  auto request = std::make_shared<Request>(tool);
  switch (tool) {
  case Tool::SelectServer:
    request->number = NumberArgument(arguments, "index", INT_MAX);
    break;
  case Tool::Chat:
    request->text = TextArgument(arguments, "text", 4 * 361);
    break;
  case Tool::Login:
    if (arguments.contains("user") || arguments.contains("password")) {
      request->text = TextArgument(arguments, "user", 4 * 24);
      request->password = TextArgument(arguments, "password", 4 * 24);
    }
    [[fallthrough]];
  case Tool::RenameCharacter:
  case Tool::CreateCharacter:
  case Tool::ScheduleDeletion:
  case Tool::CancelDeletion:
  case Tool::SwitchCharacter:
    request->number = NumberArgument(arguments, "character_slot", 255);
    break;
  case Tool::WaitFrames:
    request->number = NumberArgument(arguments, "count", UINT_MAX);
    break;
  case Tool::Wait:
    if (!arguments.contains("until") || !arguments.at("until").is_string()) throw std::invalid_argument("Missing argument: until");
    if (arguments.at("until").as_string() == "map" && (!arguments.contains("map") || !arguments.at("map").is_string()))
      throw std::invalid_argument("until map needs map.");
    if (arguments.at("until").as_string() == "frames" && !arguments.contains("frames"))
      throw std::invalid_argument("until frames needs frames.");
    if (arguments.at("until").as_string() == "window") {
      if (!arguments.contains("window")) throw std::invalid_argument("until window needs window.");
      const Json& w = arguments.at("window");
      const Json& id = w.is_object() && w.contains("id") ? w.at("id") : w;
      if (!(id.is_string() || id.is_uint64()) || (w.is_object() && w.contains("open") && !w.at("open").is_bool()))
        throw std::invalid_argument("window must be an id or a game_open_window name, or {\"id\": either, \"open\": boolean}.");
    }
    if (arguments.at("until").as_string() == "actors") {
      const Json* a = arguments.contains("actors") ? &arguments.at("actors") : nullptr;
      if (!a || (a->contains("name") && !a->at("name").is_string()) || (a->contains("kind") && !a->at("kind").is_string()) ||
          (a->contains("count") && !a->at("count").is_uint64()) || (!a->contains("name") && !a->contains("kind")))
        throw std::invalid_argument("until actors needs actors: {\"name\": string and/or \"kind\": string, \"count\": integer}.");
    }
    if (arguments.contains("cell")) {
      const Json& c = arguments.at("cell");
      if (c.size() != 2 || !c[0].is_uint64() || !c[1].is_uint64()) throw std::invalid_argument("cell must be [x, y].");
    }
    if (arguments.contains("frames") && !arguments.at("frames").is_uint64()) throw std::invalid_argument("frames must be a non-negative integer.");
    request->number = arguments.contains("timeout") ? NumberArgument(arguments, "timeout", 60) : 30;
    if (!request->number) throw std::invalid_argument("timeout must be 1 to 60 seconds.");
    request->arguments = arguments;
    break;
  case Tool::FreezeClock:
    request->number = BoolArgument(arguments, "frozen");
    break;
    case Tool::Screenshot:
    if (arguments.contains("path")) request->text = TextArgument(arguments, "path", 4 * MAX_PATH);
    if (arguments.contains("hide_fps")) request->number = BoolArgument(arguments, "hide_fps");
    break;
  default:
    request->arguments = arguments;
    break;
  }

  // Switching spans both the return to character selection and the next world's initial load.
  const DWORD timeout = tool == Tool::Wait ? request->number * 1000 : tool == Tool::SwitchCharacter ? 2 * kTimeoutMs : kTimeoutMs;
  AcquireSRWLockExclusive(&g_lock);
  request->startedAt = RealTickCount64();
  request->deadline = request->startedAt + timeout;
  g_pending = request;
  while (!request->done) {
    const ULONGLONG now = RealTickCount64();
    if (now >= request->deadline) break;
    if (!SleepConditionVariableSRW(&g_completed, &g_lock, static_cast<DWORD>(request->deadline - now), 0)) break;
  }
  const bool done = request->done;
  const std::string seen = request->seen;
  g_pending.reset();
  ReleaseSRWLockExclusive(&g_lock);

  if (!done) {
    if (tool == Tool::Wait) {
      throw std::runtime_error("game_wait timed out after " + std::to_string(timeout / 1000) + " seconds; last seen: " +
                               (seen.empty() ? std::string("no frame ran (the client is busy or not drawing)") : seen) + '.');
    }
    throw std::runtime_error("The client did not finish this request within " + std::to_string(timeout / 1000) + " seconds. Check game_state before retrying.");
  }
  if (request->error) std::rethrow_exception(request->error);
  return std::move(request->result);
}
}

namespace gamecontrol {
Json MonsterImmunity() {
  return g_monsterImmunity && !g_replayAnimationScaling ? Json(*g_monsterImmunity) : Json::null();
}
}

RO_PLUGIN_EXPORT bool RoPlugin_Init(const RoHostApi* host) {
  using namespace gamecontrol;
  if (host->version < 6) return false;
  if (!host->SettingBool(kName, "Enabled")) return true;
  InitHost();
  g_queryThread = reinterpret_cast<QueryThread>(GetProcAddress(GetModuleHandleA("ntdll.dll"), "NtQueryInformationThread"));
  return g_queryThread &&
         ro::HookSystem(host, "winmm.dll", "timeGetTime", &TimeGetTimeDetour, g_timeGetTime, kName) &&
         ro::HookSystem(host, "kernel32.dll", "GetTickCount", &GetTickCountDetour, g_getTickCount, kName) &&
         ro::HookSystem(host, "kernel32.dll", "GetTickCount64", &GetTickCount64Detour, g_getTickCount64, kName) &&
         ro::HookSystem(host, "kernel32.dll", "QueryPerformanceCounter", &QueryPerformanceCounterDetour, g_queryPerformanceCounter, kName) &&
         ro::HookSystem(host, "kernel32.dll", "GetSystemTimeAsFileTime", &GetSystemTimeAsFileTimeDetour, g_getSystemTimeAsFileTime, kName) &&
         ro::HookSystem(host, "kernel32.dll", "GetSystemTimePreciseAsFileTime", &GetSystemTimePreciseAsFileTimeDetour,
                        g_getSystemTimePreciseAsFileTime, kName) &&
         ro::Hook(host, &CGameMode::SendSyncRequest, &SyncHook::SendSyncRequestDetour, g_sendSyncRequest, kName) &&
         ro::Hook(host, &CLoginMode::SendKeepalive, &KeepaliveHook::SendKeepaliveDetour, g_sendKeepalive, kName) &&
         ro::Hook(host, &CGameMode::ReceiveBroadcast, &GameHook::ReceiveBroadcastDetour, g_receiveBroadcast, kName) &&
         ro::HookVirtual<&CGameMode::Update>(host, &GameHook::UpdateDetour, g_gameUpdate, kName) &&
         ro::Hook(host, &CWorld::OnProcess, &WorldHook::OnProcessDetour, g_worldOnProcess, kName) &&
         ro::HookVirtual<&CLoginMode::Update>(host, &LoginHook::UpdateDetour, g_loginUpdate, kName) &&
         InstallPanel(host) && InstallInput(host) && StartServer(static_cast<int>(host->SettingInt(kName, "Port")), host);
}
