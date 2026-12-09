// Developer tools, each off unless its setting is on (NEMO AddCrashCommand, AddMakeWindow, EnablePingLog,
// LogResources, ShowPacketErrors, ShowFps). CSession::GetTalkType tags the two local commands and passes the
// arguments to CGameMode::ExecuteTalkType. Unknown commands don't update the game's stored chat input.
// - CrashCommand: "/crash" raises an access violation, to test the game's crash dialog (CUnhandledExceptionHandler,
//   which this client always installs: NEMO RestoreExceptionHandler has nothing to restore here).
// - MakeWindowCommand: "/makewindow <id>" calls UIWindowMgr::EnsureWindow(id), to open any window by its WID_ number.
// - PingLog: g_pingLogEnabled (never set by the game) is set, so the login and game modes write PingLog.txt.
// - ResourceLog: ResourceMgr::Load(const char*) appends every requested name to resources.log in the client folder.
// - PacketErrors: PacketLengths::Lookup answers {-1, 4} for an id it does not know; the first time each such id
//   arrives a chat line names it (the game then reads its first 4 bytes as a variable-length header, as before).
// - Fps: CGameMode::Update counts frames and once a second writes the rate to the chat window.
// NEMO SkipEncryptedFiles targets the old encrypted-GRF check; this client decrypts those archives itself.
#include "RoPlugin.h"

#include "Client/Mode/CGameMode.h"
#include "Client/Mode/CLoginMode.h"
#include "Client/Session/Session.h"
#include "Network/Packets/PacketLengths.h"
#include "Resource/ResourceMgr.h"
#include "UI/Window/UIEnums.h"
#include "UI/Window/UIWindowMgr.h"

#include <windows.h>
#include <timeapi.h>

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <set>
#include <string>

namespace {
  constexpr const char* kName = "DebugTools";
  constexpr std::uint32_t kInfoColor = 0x00FFFF;
  constexpr int kCrashTalkType = -2;
  constexpr int kMakeWindowTalkType = -3;
  constexpr char kMakeWindowCommand[] = "/makewindow ";

  bool g_crashCommand;
  bool g_makeWindowCommand;
  bool g_pingLog;
  bool g_packetErrors;
  bool g_fps;
  FILE* g_resourceLog;
  std::set<int> g_reportedPackets;
  DWORD g_fpsStart;
  int g_fpsFrames;

  void Chat(const char* text) {
    g_windowMgr.SendNotice(UIM_PUSHINTOCHATHISTORY, reinterpret_cast<std::intptr_t>(text), kInfoColor, 0, 0, 0);
  }

  void OpenWindow(const char* argument) {
    char* end = nullptr;
    const long id = std::strtol(argument, &end, 10);
    char text[96];
    if (end == argument) {
      std::snprintf(text, sizeof(text), "/makewindow <window id>");
    } else {
      UIWindow* window = g_windowMgr.EnsureWindow(static_cast<int>(id));
      std::snprintf(text, sizeof(text), window != nullptr ? "window %ld created" : "window %ld: none", id);
    }
    Chat(text);
  }

  int (CSession::*g_getTalkType)(const char*, int*, std::string*);
  void (CGameMode::*g_executeTalkType)(int, std::string*);
  void (CGameMode::*g_update)();
  void (CLoginMode::*g_loginInitialize)(const char*);
  CRes* (ResourceMgr::*g_load)(const char*);
  PacketLengthResult (PacketLengths::*g_lookup)(int) const;

  struct SessionHook : CSession {
    int GetTalkTypeDetour(const char* text, int* talkType, std::string* parts) {
      if (text != nullptr) {
        if (g_crashCommand && std::strcmp(text, "/crash") == 0) {
          *talkType = kCrashTalkType;
          return -1;
        }
        constexpr std::size_t commandLength = sizeof(kMakeWindowCommand) - 1;
        if (g_makeWindowCommand && std::strncmp(text, kMakeWindowCommand, commandLength) == 0) {
          *talkType = kMakeWindowTalkType;
          parts[0] = text + commandLength;
          return -1;
        }
      }
      return (this->*g_getTalkType)(text, talkType, parts);
    }
  };

  struct GameModeHook : CGameMode {
    void ExecuteTalkTypeDetour(int talkType, std::string* arguments) {
      switch (talkType) {
      case kCrashTalkType:
        *static_cast<volatile int*>(nullptr) = 0;
        return;
      case kMakeWindowTalkType:
        OpenWindow(arguments[0].c_str());
        return;
      }
      (this->*g_executeTalkType)(talkType, arguments);
    }

    void UpdateDetour() {
      (this->*g_update)();
      ++g_fpsFrames;
      const DWORD now = timeGetTime();
      if (g_fpsStart == 0) {
        g_fpsStart = now;
      } else if (now - g_fpsStart >= 1000) {
        char text[32];
        std::snprintf(text, sizeof(text), "FPS: %d", g_fpsFrames * 1000 / static_cast<int>(now - g_fpsStart));
        Chat(text);
        g_fpsStart = now;
        g_fpsFrames = 0;
      }
    }
  };

  struct LoginModeHook : CLoginMode {
    void InitializeDetour(const char* argument) {
      g_pingLogEnabled = true;
      (this->*g_loginInitialize)(argument);
    }
  };

  struct ResourceHook : ResourceMgr {
    CRes* LoadDetour(const char* name) {
      if (name != nullptr && g_resourceLog != nullptr) {
        std::fprintf(g_resourceLog, "%s\n", name);
        std::fflush(g_resourceLog);
      }
      return (this->*g_load)(name);
    }
  };

  struct LengthsHook : PacketLengths {
    PacketLengthResult LookupDetour(int id) const {
      const PacketLengthResult result = (this->*g_lookup)(id);
      if (result.kind == -1 && g_reportedPackets.insert(id).second && g_windowMgr.chatWnd != nullptr) {
        char text[64];
        std::snprintf(text, sizeof(text), "unknown packet 0x%04X from the server", static_cast<unsigned>(id));
        Chat(text);
      }
      return result;
    }
  };
}

RO_PLUGIN_EXPORT bool RoPlugin_Init(const RoHostApi* host) {
  if (host->version < 6) {
    host->Log("%s: needs RoPluginHost API 6 for settings, found %u", kName, host->version);
    return false;
  }
  g_crashCommand = host->SettingBool(kName, "CrashCommand");
  g_makeWindowCommand = host->SettingBool(kName, "MakeWindowCommand");
  g_pingLog = host->SettingBool(kName, "PingLog");
  const bool resourceLog = host->SettingBool(kName, "ResourceLog");
  g_packetErrors = host->SettingBool(kName, "PacketErrors");
  g_fps = host->SettingBool(kName, "Fps");
  const bool commands = g_crashCommand || g_makeWindowCommand;
  if (!commands && !g_pingLog && !resourceLog && !g_packetErrors && !g_fps) {
    host->Log("%s: every tool is off, nothing to do", kName);
    return true;
  }
  if (resourceLog) {
    g_resourceLog = std::fopen("resources.log", "a");
    if (g_resourceLog == nullptr) {
      host->Log("%s: cannot open resources.log, the resource log is off", kName);
    }
  }
  return (!commands ||
          (ro::Hook(host, &CSession::GetTalkType, &SessionHook::GetTalkTypeDetour, g_getTalkType, kName) &&
           ro::Hook(host, &CGameMode::ExecuteTalkType, &GameModeHook::ExecuteTalkTypeDetour, g_executeTalkType, kName))) &&
         (!g_fps || ro::HookVirtual<&CGameMode::Update>(host, &GameModeHook::UpdateDetour, g_update, kName)) &&
         (!g_pingLog || ro::HookVirtual<&CLoginMode::Initialize>(host, &LoginModeHook::InitializeDetour, g_loginInitialize, kName)) &&
         (g_resourceLog == nullptr ||
          ro::Hook(host, static_cast<CRes* (ResourceMgr::*)(const char*)>(&ResourceMgr::Load), &ResourceHook::LoadDetour, g_load, kName)) &&
         (!g_packetErrors || ro::Hook(host, &PacketLengths::Lookup, &LengthsHook::LookupDetour, g_lookup, kName));
}
