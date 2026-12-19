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
// - Fps: after CMode::DrawFadeIn, queue the GPU fence rate above the HUD, even when windows are hidden.
//   DebugTools_HideFps (exported, for GameControl's screenshots) leaves it out of the next few frames.
// NEMO SkipEncryptedFiles targets the old encrypted-GRF check; this client decrypts those archives itself.
#include "RoPlugin.h"

#include "Client/Mode/CGameMode.h"
#include "Client/Mode/CLoginMode.h"
#include "Client/Mode/ModeMgr.h"
#include "Render/Primitives/RenderQueues.h"
#include "Render/Renderer.h"
#include "Render/Textures/TextureCache.h"
#include "Client/Session/Session.h"
#include "Network/Packets/PacketLengths.h"
#include "Resource/ResourceMgr.h"
#include "UI/Window/UIEnums.h"
#include "UI/Window/UIWindowMgr.h"

#include <windows.h>

#include <atomic>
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
  const RoHostApi* g_host;

  // One indexed draw. Rebuild only when the sample or viewport changes. The render
  // thread snapshots both arrays before returning control to the game.
  struct Counter {
    int width = 0, height = 0, rate = -1;
    int rectangles = 0;
    // At most 3 horizontal runs per 5-pixel row, 10 digits and the FPS suffix.
    static constexpr int capacity = 1 + 13 * 7 * 3;
    RenderVertex vertices[capacity * 4];
    std::uint16_t indices[capacity * 6];

    void Rect(int x, int y, int w, int h, std::uint32_t color) {
      const int base = rectangles * 4;
      for (int i = 0; i < 4; ++i) {
        vertices[base + i] = {float(x + (i & 1 ? w : 0)), float(y + (i & 2 ? h : 0)),
                              0.000001f, 0.999999f, {color}, 0xFF000000u, 0, 0};
      }
      constexpr int order[] = {0, 1, 2, 2, 1, 3};
      for (int i = 0; i < 6; ++i) indices[rectangles * 6 + i] = static_cast<std::uint16_t>(base + order[i]);
      ++rectangles;
    }

    void Build(int fps, int w, int h) {
      static constexpr unsigned char glyphs[][7] = {
        {14,17,19,21,25,17,14}, {4,12,4,4,4,4,14}, {14,17,1,2,4,8,31}, {30,1,1,14,1,1,30},
        {2,6,10,18,31,2,2}, {31,16,16,30,1,1,30}, {14,16,16,30,17,17,14}, {31,1,2,4,8,8,8},
        {14,17,17,14,17,17,14}, {14,17,17,15,1,1,14},
        {31,16,16,30,16,16,16}, {30,17,17,30,16,16,16}, {15,16,16,14,1,1,30} // F P S
      };
      width = w;
      height = h;
      rate = fps;
      rectangles = 0;
      char digits[12];
      const int count = std::snprintf(digits, sizeof(digits), "%d", rate);
      int x = width - 18 - (count + 3) * 12 - 6;
      const int y = height - 31;
      Rect(x - 8, y - 5, width - x - 2, 24, 0xCF101820u);
      for (int i = 0; i < count + 3; ++i, x += 12) {
        if (i == count) x += 6;
        const auto& glyph = glyphs[i < count ? digits[i] - '0' : 10 + i - count];
        for (int row = 0; row < 7; ++row) {
          for (int col = 0; col < 5;) {
            if (!(glyph[row] & (16 >> col))) { ++col; continue; }
            const int start = col++;
            while (col < 5 && (glyph[row] & (16 >> col))) ++col;
            Rect(x + start * 2, y + row * 2, (col - start) * 2, 2, i < count ? 0xFFFFFFFFu : 0xFF70E8A6u);
          }
        }
      }
    }
  } counter;

  void (CMode::*g_fade)();
  // Frames GameControl asked to draw without the counter (DebugTools_HideFps): a screenshot hashes the world only.
  std::atomic<unsigned> g_hiddenFrames{0};
  struct ModeHook : CMode {
    void FadeDetour() {
      (this->*g_fade)();
      if (g_modeMgr.GetGameMode() != static_cast<CMode*>(this)) return;
      // DebugTools also works without a plugin renderer. Resolve after plugin loading, not at Init.
      static const auto readFps = [] {
        const auto core = GetModuleHandleA("RendererCore.dll");
        const auto fn = core ? reinterpret_cast<int (*)()>(GetProcAddress(core, "RendererCore_GpuFps")) : nullptr;
        if (!fn) g_host->Log("%s: GPU FPS needs RendererCore 2.3 or later", kName);
        return fn;
      }();
      if (!readFps) return;
      if (g_hiddenFrames.load(std::memory_order_relaxed)) {
        g_hiddenFrames.fetch_sub(1, std::memory_order_relaxed);
        return;
      }
      const int fps = readFps();
      if (fps < 0) return;
      const auto& viewport = g_renderer->viewport;
      if (counter.rate != fps || counter.width != viewport.width || counter.height != viewport.height)
        counter.Build(fps, viewport.width, viewport.height);
      auto* cmd = g_renderer->AcquireCommand();
      cmd->vertices = counter.vertices;
      cmd->vertexCount = counter.rectangles * 4;
      cmd->indices = counter.indices;
      cmd->indexCount = counter.rectangles * 6;
      cmd->texture = g_texMgr.Default();
      // Last UI queue, depth >= 0.99 selects ordinary source-alpha blending.
      g_renderer->noDepthCustomBlendQueue.push_back({1.0f, cmd});
    }
  };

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

// Leave the FPS counter out of the next `frames` drawn frames (0 shows it again at once).
RO_PLUGIN_EXPORT void DebugTools_HideFps(unsigned frames) {
  g_hiddenFrames.store(frames, std::memory_order_relaxed);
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
  g_host = host;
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
         (!g_fps || ro::Hook(host, &CMode::DrawFadeIn, &ModeHook::FadeDetour, g_fade, kName)) &&
         (!g_pingLog || ro::HookVirtual<&CLoginMode::Initialize>(host, &LoginModeHook::InitializeDetour, g_loginInitialize, kName)) &&
         (g_resourceLog == nullptr ||
          ro::Hook(host, static_cast<CRes* (ResourceMgr::*)(const char*)>(&ResourceMgr::Load), &ResourceHook::LoadDetour, g_load, kName)) &&
         (!g_packetErrors || ro::Hook(host, &PacketLengths::Lookup, &LengthsHook::LookupDetour, g_lookup, kName));
}
