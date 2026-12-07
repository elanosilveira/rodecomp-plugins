// Measures the client while it runs and serves the measurements on 127.0.0.1 (Server.h): a dashboard page, JSON,
// and MCP tools for AI clients. Nothing here changes what the game does; every detour calls the original.
//
// Frames. A frame is one call of the running mode's Update: CGameMode::Update, CLoginMode::Update and
// CLoginMode::OnUpdateEx (the login mode's update while a dialog is up) are hooked to open and close it.
// CGameMode::Initialize is timed as a map load, and the time around it is not counted as a frame.
//
// Parts of a frame. Each is an exe function the Update calls, hooked to time every call (Recorder.h, kZones):
//   PumpApplicationMessages, CGameMode::ProcessIncomingPackets, CLoginMode::PollNetworkStatus,
//   CTimeScheduler::Process, CGameMode::ProcessInput, CSoundMgr::Update, EffectLists::Update, CWorld::OnProcess,
//   CView::Update, CView::Render, CGameMode::DrawMiniMap, UIWindowMgr::DrawWindows, ResourceMgr::Load (both).
// The renderer's Draw and Present are virtual calls on g_renderer, which a plugin may replace with its own class
// (RendererDX12): the time from the end of CMode::DrawFadeIn to CMode::TakeScreenshot, the calls right before and
// after them in every Update, is the render part for any backend, and CRendererDX9/DX7::Draw and ::Present are
// timed inside it when the game's own renderers run.
//
// Network. CConnection::ReadPacket (both overloads: the game mode's and the login mode's) counts each packet and
// times its handling as the time until the next one is read; CConnection::Send counts what is sent;
// CSession::AddPingSample receives the round trip of the game's time-sync packet, as the game measures it.
//
// Interface. UIWindow::Update and UIScrollWnd::Update (its one override) are hooked to count, per kind of window, the
// updates that found it invalidated and the time each takes; CDCBitmap::UpdateCache and CDCBitmap::UploadTexture,
// the two places a window's surface becomes a texture, to count and time the uploads (WindowStats.h).
//
// The flame graph, the threads and the process figures need no hook: the monitor thread samples them (Monitor.h).
#include "RoPlugin.h"

#include "Monitor.h"
#include "Recorder.h"
#include "Server.h"
#include "WindowStats.h"

#include "Client/Application/ApplicationMessages.h"
#include "Client/Mode/CGameMode.h"
#include "Client/Mode/CLoginMode.h"
#include "Client/Session/Session.h"
#include "Contents/Camera/Camera.h"
#include "Contents/Effects/Core/EffectLists.h"
#include "Contents/Schedule/TimeScheduler.h"
#include "Contents/Sound/SoundMgr.h"
#include "Contents/World/World.h"
#include "Network/Connection/Connection.h"
#include "Render/DX7/RendererDX7.h"
#include "Render/DX9/RendererDX9.h"
#include "Render/DeviceContext/DCBitmap.h"
#include "Render/Renderer.h"
#include "Resource/ResourceMgr.h"
#include "UI/Lists/UIScrollWnd.h"
#include "UI/Window/UIWindow.h"
#include "UI/Window/UIWindowMgr.h"

#include <cstring>
#include <string>
#include <utility>

namespace {
  using namespace perf;

  constexpr const char* kName = "PerfMonitor";
  // What the MCP server reports; the host only knows a plugin's version once its RoPlugin_Init has returned.
  constexpr const char* kVersion = "1.1.0";

  // A detour that times `Member`, any member function of the exe, as zone Z and changes nothing else.
  template <auto Member, Zone Z>
  struct Timed;
  template <class Class, class Result, class... Arguments, Result (Class::*Member)(Arguments...), Zone Z>
  struct Timed<Member, Z> : Class {
    static inline Result (Class::*original)(Arguments...);
    Result Detour(Arguments... arguments) {
      Scope scope(Z);
      return (this->*original)(arguments...);
    }
  };

  template <auto Member, Zone Z>
  bool HookZone(const RoHostApi* host) {
    return ro::Hook(host, Member, &Timed<Member, Z>::Detour, Timed<Member, Z>::original, kName);
  }
  template <auto Member, Zone Z>
  bool HookVirtualZone(const RoHostApi* host) {
    return ro::HookVirtual<Member>(host, &Timed<Member, Z>::Detour, Timed<Member, Z>::original, kName);
  }

  void (*g_pumpMessages)();
  void PumpApplicationMessagesDetour() {
    Scope scope(ZoneMessages);
    g_pumpMessages();
  }

  void (CGameMode::*g_gameUpdate)();
  void (CGameMode::*g_gameInitialize)(const char*);
  void (CGameMode::*g_processIncomingPackets)();
  void (CLoginMode::*g_loginUpdate)();
  void (CLoginMode::*g_loginUpdateEx)(int);
  void (CLoginMode::*g_pollNetworkStatus)();
  void (CMode::*g_drawFadeIn)();
  void (CMode::*g_takeScreenshot)();
  CRes* (ResourceMgr::*g_load)(const char*);
  CRes* (ResourceMgr::*g_loadString)(std::string);
  bool (CConnection::*g_readPacket)(void*, unsigned short*);
  bool (CConnection::*g_readPacketLengths)(void*, unsigned short*, const PacketLengths&);
  bool (CConnection::*g_send)(int, const void*);
  std::uint32_t (CSession::*g_addPingSample)(std::uint32_t);
  bool (UIWindow::*g_windowUpdate)(int);
  bool (UIScrollWnd::*g_scrollUpdate)(int);
  void (CDCBitmap::*g_updateCache)();
  void (CDCBitmap::*g_uploadTexture)(CTexture*&);

  struct GameModeHook : CGameMode {
    void UpdateDetour() {
      const bool frame = BeginFrame();
      (this->*g_gameUpdate)();
      if (frame) {
        FrameCounters counters = {};
        counters.mode = 1;
        if (const CWorld* world = this->scene) {
          counters.actors = static_cast<std::uint32_t>(world->actors.size());
          counters.objects = static_cast<std::uint32_t>(world->objects.size());
          counters.items = static_cast<std::uint32_t>(world->items.size());
          counters.skills = static_cast<std::uint32_t>(world->skills.size());
        }
        EndFrame(counters);
      }
    }

    void InitializeDetour(const char* name) {
      const std::uint64_t start = __rdtsc();
      (this->*g_gameInitialize)(name);
      if (OnMainThread()) {
        AddEvent(EventMapLoad, start, __rdtsc() - start, 0, name);
        g_recorder.skipGap = true;
      }
    }

    void ProcessIncomingPacketsDetour() {
      Scope scope(ZonePackets);
      (this->*g_processIncomingPackets)();
      if (OnMainThread()) {
        PacketBoundary();
      }
    }
  };

  struct LoginModeHook : CLoginMode {
    void UpdateDetour() {
      const bool frame = BeginFrame();
      (this->*g_loginUpdate)();
      if (frame) {
        EndFrame({});
      }
    }

    void OnUpdateExDetour(int value) {
      const bool frame = BeginFrame();
      (this->*g_loginUpdateEx)(value);
      if (frame) {
        EndFrame({});
      }
    }

    void PollNetworkStatusDetour() {
      Scope scope(ZonePackets);
      (this->*g_pollNetworkStatus)();
      if (OnMainThread()) {
        PacketBoundary();
      }
    }
  };

  // What the frame queued for the renderer's Draw.
  std::uint32_t QueuedPrimitives() {
    const CRenderer* r = g_renderer;
    if (r == nullptr) {
      return 0;
    }
    return static_cast<std::uint32_t>(
      r->queue_015C.size() + r->queue_0168.size() + r->queue_0174.size() + r->queue_0180.size() + r->queue_018C.size() + r->queue_0198.size() +
      r->queue_01A4.size() + r->queue_01B0.size() + r->queue_01BC.size() + r->queue_01C8.size() + r->queue_01D4.size() + r->queue_01E0.size() +
      r->queue_01EC.size() + r->lightmappedFirst.size() + r->lightmappedSecond.size() + r->queue_0210.size() + r->queue_021C.size() +
      r->queue_0228.size() + r->queue_0234.size() + r->queue_0240.size());
  }

  struct ModeHook : CMode {
    void DrawFadeInDetour() {
      (this->*g_drawFadeIn)();
      OpenFlush(QueuedPrimitives());
    }

    void TakeScreenshotDetour() {
      CloseFlush();
      (this->*g_takeScreenshot)();
    }
  };

  struct ResourceHook : ResourceMgr {
    CRes* LoadDetour(const char* name) {
      if (!OnMainThread()) {
        return (this->*g_load)(name);
      }
      const std::uint64_t start = __rdtsc();
      CRes* resource;
      {
        Scope scope(ZoneResources);
        resource = (this->*g_load)(name);
      }
      SlowLoad(start, name);
      return resource;
    }

    CRes* LoadStringDetour(std::string name) {
      if (!OnMainThread()) {
        return (this->*g_loadString)(std::move(name));
      }
      // The original takes the string over: keep what a slow-load event shows.
      char shown[sizeof(EventRecord::text)];
      const std::size_t length = std::min(name.size(), sizeof(shown) - 1);
      std::memcpy(shown, name.data(), length);
      shown[length] = '\0';
      const std::uint64_t start = __rdtsc();
      CRes* resource;
      {
        Scope scope(ZoneResources);
        resource = (this->*g_loadString)(std::move(name));
      }
      SlowLoad(start, shown);
      return resource;
    }
  };

  struct ConnectionHook : CConnection {
    // `bytes` may be null: the login mode reads packets without asking for their size.
    bool ReadPacketDetour(void* output, unsigned short* bytes) {
      if (!OnMainThread()) {
        return (this->*g_readPacket)(output, bytes);
      }
      PacketBoundary();
      unsigned short size = 0;
      const bool read = (this->*g_readPacket)(output, &size);
      if (read) {
        if (bytes != nullptr) {
          *bytes = size;
        }
        PacketRead(*static_cast<const std::uint16_t*>(output), size, this->m_socket);
      }
      return read;
    }

    bool ReadPacketLengthsDetour(void* output, unsigned short* bytes, const PacketLengths& lengths) {
      if (!OnMainThread()) {
        return (this->*g_readPacketLengths)(output, bytes, lengths);
      }
      PacketBoundary();
      unsigned short size = 0;
      const bool read = (this->*g_readPacketLengths)(output, &size, lengths);
      if (read) {
        if (bytes != nullptr) {
          *bytes = size;
        }
        PacketRead(*static_cast<const std::uint16_t*>(output), size, this->m_socket);
      }
      return read;
    }

    bool SendDetour(int bytes, const void* data) {
      // Read before the original, which scrambles the id in place.
      if (OnMainThread() && bytes >= 2 && data != nullptr) {
        PacketSent(*static_cast<const std::uint16_t*>(data), static_cast<std::uint32_t>(bytes), this->m_socket);
      }
      return (this->*g_send)(bytes, data);
    }
  };

  struct SessionHook : CSession {
    std::uint32_t AddPingSampleDetour(std::uint32_t sample) {
      if (OnMainThread()) {
        AddPing(sample);
      }
      return (this->*g_addPingSample)(sample);
    }
  };

  // One Update of a window, counted for its class: the vtable address is the first word of the object.
  class WindowUpdateScope {
  public:
    WindowUpdateScope(const UIWindow* window, bool invalidated) : m_active(OnMainThread()) {
      if (m_active) {
        BeginWindowUpdate(*reinterpret_cast<const std::uint32_t*>(window), window->geometry.id, window->geometry.surface, invalidated);
      }
    }
    ~WindowUpdateScope() {
      if (m_active) {
        EndWindowUpdate();
      }
    }
    WindowUpdateScope(const WindowUpdateScope&) = delete;
    WindowUpdateScope& operator=(const WindowUpdateScope&) = delete;

  private:
    bool m_active;
  };

  struct WindowHook : UIWindow {
    bool UpdateDetour(int redraw) {
      WindowUpdateScope scope(this, this->m_dirty == 1);
      return (this->*g_windowUpdate)(redraw);
    }
  };

  struct ScrollWindowHook : UIScrollWnd {
    bool UpdateDetour(int redraw) {
      WindowUpdateScope scope(this, this->m_dirty == 1);
      return (this->*g_scrollUpdate)(redraw);
    }
  };

  struct BitmapHook : CDCBitmap {
    // The window manager's drawing calls this for every window on every frame; it uploads only a changed surface.
    void UpdateCacheDetour() {
      if (!this->m_bitmap.dirty || !OnMainThread()) {
        (this->*g_updateCache)();
        return;
      }
      const bool created = this->m_textures.empty();
      const std::uint64_t start = __rdtsc();
      (this->*g_updateCache)();
      WindowUpload(this, __rdtsc() - start, this->m_bitmap.width * this->m_bitmap.height, created);
    }

    // A control inside a window drawn through a texture of its own: uploaded whenever that window is drawn again.
    void UploadTextureDetour(CTexture*& texture) {
      if (!OnMainThread()) {
        (this->*g_uploadTexture)(texture);
        return;
      }
      const bool created = texture == nullptr;
      const std::uint64_t start = __rdtsc();
      (this->*g_uploadTexture)(texture);
      WindowUpload(this, __rdtsc() - start, this->m_bitmap.width * this->m_bitmap.height, created);
    }
  };
}

RO_PLUGIN_EXPORT bool RoPlugin_Init(const RoHostApi* host) {
  if (host->version < 6) {
    host->Log("%s: needs RoPluginHost API 6 for settings, found %u", kName, host->version);
    return false;
  }
  const int port = static_cast<int>(host->SettingInt(kName, "Port"));
  const int sampleRate = static_cast<int>(host->SettingInt(kName, "SampleRate"));
  InitRecorder();

  const bool hooked =
    ro::HookVirtual<&CGameMode::Update>(host, &GameModeHook::UpdateDetour, g_gameUpdate, kName) &&
    ro::HookVirtual<&CGameMode::Initialize>(host, &GameModeHook::InitializeDetour, g_gameInitialize, kName) &&
    ro::HookVirtual<&CLoginMode::Update>(host, &LoginModeHook::UpdateDetour, g_loginUpdate, kName) &&
    ro::HookVirtual<&CLoginMode::OnUpdateEx>(host, &LoginModeHook::OnUpdateExDetour, g_loginUpdateEx, kName) &&
    ro::Hook(host, &PumpApplicationMessages, &PumpApplicationMessagesDetour, g_pumpMessages, kName) &&
    ro::Hook(host, &CGameMode::ProcessIncomingPackets, &GameModeHook::ProcessIncomingPacketsDetour, g_processIncomingPackets, kName) &&
    ro::Hook(host, &CLoginMode::PollNetworkStatus, &LoginModeHook::PollNetworkStatusDetour, g_pollNetworkStatus, kName) &&
    HookZone<&CTimeScheduler::Process, ZoneScheduler>(host) &&
    HookZone<&CGameMode::ProcessInput, ZoneInput>(host) &&
    HookZone<&CSoundMgr::Update, ZoneSound>(host) &&
    HookZone<&EffectLists::Update, ZoneEffects>(host) &&
    HookZone<&CWorld::OnProcess, ZoneActors>(host) &&
    HookVirtualZone<&CView::Update, ZoneCamera>(host) &&
    HookVirtualZone<&CView::Render, ZoneScene>(host) &&
    HookZone<&CGameMode::DrawMiniMap, ZoneMiniMap>(host) &&
    HookZone<&UIWindowMgr::DrawWindows, ZoneInterface>(host) &&
    ro::Hook(host, &CMode::DrawFadeIn, &ModeHook::DrawFadeInDetour, g_drawFadeIn, kName) &&
    ro::Hook(host, &CMode::TakeScreenshot, &ModeHook::TakeScreenshotDetour, g_takeScreenshot, kName) &&
    HookVirtualZone<&CRendererDX9::Draw, ZoneDraw>(host) &&
    HookVirtualZone<&CRendererDX9::Present, ZonePresent>(host) &&
    HookVirtualZone<&CRendererDX7::Draw, ZoneDraw>(host) &&
    HookVirtualZone<&CRendererDX7::Present, ZonePresent>(host) &&
    ro::Hook(host, static_cast<CRes* (ResourceMgr::*)(const char*)>(&ResourceMgr::Load), &ResourceHook::LoadDetour, g_load, kName) &&
    ro::Hook(host, static_cast<CRes* (ResourceMgr::*)(std::string)>(&ResourceMgr::Load), &ResourceHook::LoadStringDetour, g_loadString, kName) &&
    ro::Hook(host, static_cast<bool (CConnection::*)(void*, unsigned short*)>(&CConnection::ReadPacket), &ConnectionHook::ReadPacketDetour,
             g_readPacket, kName) &&
    ro::Hook(host, static_cast<bool (CConnection::*)(void*, unsigned short*, const PacketLengths&)>(&CConnection::ReadPacket),
             &ConnectionHook::ReadPacketLengthsDetour, g_readPacketLengths, kName) &&
    ro::Hook(host, &CConnection::Send, &ConnectionHook::SendDetour, g_send, kName) &&
    ro::Hook(host, &CSession::AddPingSample, &SessionHook::AddPingSampleDetour, g_addPingSample, kName) &&
    ro::HookVirtual<&UIWindow::Update>(host, &WindowHook::UpdateDetour, g_windowUpdate, kName) &&
    ro::HookVirtual<&UIScrollWnd::Update>(host, &ScrollWindowHook::UpdateDetour, g_scrollUpdate, kName) &&
    ro::Hook(host, &CDCBitmap::UpdateCache, &BitmapHook::UpdateCacheDetour, g_updateCache, kName) &&
    ro::Hook(host, &CDCBitmap::UploadTexture, &BitmapHook::UploadTextureDetour, g_uploadTexture, kName);
  if (!hooked) {
    return false;
  }

  host->Log("%s: flame graph %s", kName, sampleRate > 0 ? "on" : "off (SampleRate is 0)");
  if (sampleRate > 0) {
    host->Log("%s: sampling the main thread %d times a second, other busy threads a quarter as often", kName, sampleRate);
  }
  StartMonitor(sampleRate);
  StartServer(port, host, kName, kVersion);
  return true;
}
