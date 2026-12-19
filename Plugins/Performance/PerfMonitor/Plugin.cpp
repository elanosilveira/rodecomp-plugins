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
// Inside them, the functions a crowd of actors and effects multiplies, so a frame that grows with the scene says why:
//   in CWorld::OnProcess, the actors' OnProcess (CPc, CPlayer, CNpc, CSkill, CItem) and their ProcessState
//   (CGameActor, CPc), the effects' (CRagEffect, CMsgEffect) and their particles' (CEffectPrim) and the particles'
//   creation (CRagEffect::LaunchEffectPrim); anywhere, a new effect (EffectActor::LaunchEffect, both);
//   in CView::Render, the models (C3dActorV1/V2::Draw), the ground (GroundGeometry::DrawLit, ::RenderLod), the
//   actors' Render (CPc, CNpc, CSkill, CItem) and their sprites (CRenderObject::DrawSprite), the effects' and the
//   particles' Render (CRagEffect, CMsgEffect, CEffectPrim); in UIWindowMgr::DrawWindows, TextContext::Measure.
// They are called up to tens of thousands of times a frame in a crowd, so they are timed only after perf_set_zones
// {detail: "fine"} (until then each call costs one flag test); a timed call costs two TSC reads and a few stores,
// measured at start and reported by perf_summary (measuring_cost). Zones nest, each counts its own time without the
// zones inside it.
// In PumpApplicationMessages, user32's DispatchMessageA (hooked for the game's own pump only) times each message the
// game window handles, and each frame keeps the slowest one.
// The renderer's Draw and Present are virtual calls on g_renderer, which a plugin may replace with its own class
// (RendererDX12): the time from the end of CMode::DrawFadeIn to CMode::TakeScreenshot, the calls right before and
// after them in every Update, is the render part for any backend, and CRendererDX9/DX7::Draw and ::Present are
// timed inside it when the game's own renderers run.
//
// Network. CConnection::ReadPacket (the game and login modes both read through it) counts each packet and
// times its handling as the time until the next one is read; CConnection::Send counts what is sent;
// CSession::AddPingSample receives the round trip of the game's time-sync packet, as the game measures it.
//
// Interface. UIWindow::Update and UIScrollWnd::Update (its one override) are hooked to count, per kind of window, the
// updates that found it invalidated and the time each takes; CDCBitmap::UpdateCache and CDCBitmap::UploadTexture,
// the two places a window's surface becomes a texture, to count and time the uploads (WindowStats.h).
//
// The flame graph, the threads and the process figures need no hook: the monitor thread samples them (Monitor.h).
// Triggers (Trigger.h) need none either: the monitor thread checks their conditions on the frames already recorded and
// keeps the frames and stack samples around the ones that match.
// Other plugins can ask for the server's port through PerfMonitor_Port (PerfMonitorApi.h).
//
// GameControl panel "Performance monitor" (no hook): the flame graph's sampling rate, applied at once and saved as
// SampleRate; the fine zones above (perf_set_zones), for this session; and two buttons that open the dashboard, or
// its flame graph (#flame), in the default browser.
#include "RoPlugin.h"

#include "Monitor.h"
#include "PerfMonitorApi.h"
#include "Recorder.h"
#include "Server.h"
#include "WindowStats.h"

#include "Client/Application/ApplicationMessages.h"
#include "Client/Mode/CGameMode.h"
#include "Client/Mode/CLoginMode.h"
#include "Client/Session/Session.h"
#include "Contents/Actors/GameActor.h"
#include "Contents/Actors/Item.h"
#include "Contents/Actors/Npc.h"
#include "Contents/Actors/Pc.h"
#include "Contents/Actors/RenderObject.h"
#include "Contents/Actors/Skill.h"
#include "Contents/Camera/Camera.h"
#include "Contents/Effects/Core/EffectActor.h"
#include "Contents/Effects/Core/EffectLists.h"
#include "Contents/Effects/Core/MsgEffect.h"
#include "Contents/Effects/Core/RagEffect.h"
#include "Contents/Effects/Primitives/EffectPrim.h"
#include "Contents/Ground/GroundGeometry.h"
#include "Contents/Models/ModelActor.h"
#include "Contents/Schedule/TimeScheduler.h"
#include "Contents/Sound/SoundMgr.h"
#include "Contents/World/World.h"
#include "Network/Connection/Connection.h"
#include "Render/DX7/RendererDX7.h"
#include "Render/DX9/RendererDX9.h"
#include "Render/DeviceContext/DCBitmap.h"
#include "Render/Renderer.h"
#include "Render/Text/TextContext.h"
#include "Resource/ResourceMgr.h"
#include "UI/Lists/UIScrollWnd.h"
#include "UI/Window/UIWindow.h"
#include "UI/Window/UIWindowMgr.h"

#include "../../System/GameControl/GameControlApi.h"

#include <cstdio>
#include <cstring>
#include <cwchar>
#include <iterator>
#include <string>
#include <utility>

namespace {
  using namespace perf;

  constexpr const char* kName = "PerfMonitor";
  // What the MCP server reports; the host only knows a plugin's version once its RoPlugin_Init has returned.
  constexpr const char* kVersion = "1.9.0";

  // A detour that times `Member`, any member function of the exe, as zone Z and changes nothing else.
  template <auto Member, Zone Z>
  struct Timed;
  template <class Class, class Result, class... Arguments, Result (Class::*Member)(Arguments...), Zone Z>
  struct Timed<Member, Z> : Class {
    static inline Result (Class::*original)(Arguments...);
    Result Detour(Arguments... arguments) {
      if constexpr (IsFine(Z)) {
        if (!g_fineZones.load(std::memory_order_relaxed)) {
          return (this->*original)(arguments...);
        }
      }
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

  // Every thread's DispatchMessageA comes here; only the game's pump (the main thread inside
  // PumpApplicationMessages) is timed, the rest passes straight through.
  decltype(&::DispatchMessageA) g_dispatchMessage;
  LRESULT WINAPI DispatchMessageDetour(const MSG* message) {
    Recorder& r = g_recorder;
    if (message == nullptr || !OnMainThread() || r.depth == 0 || r.stack[r.depth - 1].zone != ZoneMessages || r.depth >= MaxDepth) {
      return g_dispatchMessage(message);
    }
    const std::uint32_t id = message->message;
    const std::uint32_t wParam = static_cast<std::uint32_t>(message->wParam);
    const std::uint32_t lParam = static_cast<std::uint32_t>(message->lParam);
    const std::uint64_t start = __rdtsc();
    LRESULT result;
    {
      Scope scope(ZoneDispatch);
      result = g_dispatchMessage(message);
    }
    MessageDispatched(id, wParam, lParam, __rdtsc() - start);
    return result;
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
  bool (CConnection::*g_send)(int, const void*);
  std::uint32_t (CSession::*g_addPingSample)(std::uint32_t);
  bool (UIWindow::*g_windowUpdate)(int);
  bool (UIScrollWnd::*g_scrollUpdate)(int);
  void (CDCBitmap::*g_updateCache)();
  void (CDCBitmap::*g_uploadTexture)(CTexture*&);

  bool HookSubZones(const RoHostApi* host) {
    using LaunchAt = CRagEffect* (EffectActor::*)(int, vector3d, float);
    using LaunchFor = CRagEffect* (EffectActor::*)(int, int);
    return HookVirtualZone<&CPc::OnProcess, ZoneActorUpdate>(host) &&
           HookVirtualZone<&CPlayer::OnProcess, ZoneActorUpdate>(host) &&
           HookVirtualZone<&CNpc::OnProcess, ZoneActorUpdate>(host) &&
           HookVirtualZone<&CSkill::OnProcess, ZoneActorUpdate>(host) &&
           HookVirtualZone<&CItem::OnProcess, ZoneActorUpdate>(host) &&
           HookVirtualZone<&CGameActor::ProcessState, ZoneActorState>(host) &&
           HookVirtualZone<&CPc::ProcessState, ZoneActorState>(host) &&
           HookVirtualZone<&CRagEffect::OnProcess, ZoneEffectUpdate>(host) &&
           HookVirtualZone<&CMsgEffect::OnProcess, ZoneEffectUpdate>(host) &&
           HookVirtualZone<&CEffectPrim::OnProcess, ZoneParticleUpdate>(host) &&
           HookZone<static_cast<LaunchAt>(&EffectActor::LaunchEffect), ZoneEffectLaunch>(host) &&
           HookZone<static_cast<LaunchFor>(&EffectActor::LaunchEffect), ZoneEffectLaunch>(host) &&
           HookZone<&CRagEffect::LaunchEffectPrim, ZoneParticleLaunch>(host) &&
           HookVirtualZone<&C3dActorV1::Draw, ZoneModels>(host) &&
           HookVirtualZone<&C3dActorV2::Draw, ZoneModels>(host) &&
           HookVirtualZone<&GroundGeometry::DrawLit, ZoneGround>(host) &&
           HookVirtualZone<&GroundGeometry::RenderLod, ZoneGround>(host) &&
           HookVirtualZone<&CPc::Render, ZoneActorDraw>(host) &&
           HookVirtualZone<&CNpc::Render, ZoneActorDraw>(host) &&
           HookVirtualZone<&CSkill::Render, ZoneActorDraw>(host) &&
           HookVirtualZone<&CItem::Render, ZoneActorDraw>(host) &&
           HookZone<&CRenderObject::DrawSprite, ZoneSprites>(host) &&
           HookVirtualZone<&CRagEffect::Render, ZoneEffectDraw>(host) &&
           HookVirtualZone<&CMsgEffect::Render, ZoneEffectDraw>(host) &&
           HookVirtualZone<&CEffectPrim::Render, ZoneParticleDraw>(host) &&
           HookZone<&TextContext::Measure, ZoneTextMeasure>(host);
  }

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
      r->opaqueQueue.size() + r->preOpaqueQueue.size() + r->postOpaqueQueue.size() + r->depthSortedAlphaQueue.size() + r->alphaTestedQueue.size() + r->noDepthAlphaQueue.size() +
      r->alphaQueue.size() + r->secondaryOpaqueQueue.size() + r->secondaryAlphaQueue.size() + r->depthSortedAdditiveQueue.size() + r->additiveQueue.size() + r->noDepthAdditiveQueue.size() +
      r->customBlendQueue.size() + r->lightmappedFirst.size() + r->lightmappedSecond.size() + r->topmostCustomBlendQueue.size() + r->topmostAlphaQueue.size() +
      r->highAlphaRefQueue.size() + r->noDepthCustomBlendQueue.size() + r->auxiliaryQueue.size());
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

  // The panel's sampling rates; a SampleRate setting that is none of them is offered last, as it is.
  int g_rateChoices[] = {0, 100, 250, 1000, MaxSampleRate, 0};
  wchar_t g_customRateLabel[24];
  const wchar_t* g_rateLabels[] = {L"Off", L"100 Hz", L"250 Hz", L"1000 Hz", L"Max (4000 Hz)", g_customRateLabel};

  // Opens the dashboard at `view` (a #route of dashboard.html, or empty) in the default browser.
  void OpenDashboard(const wchar_t* view) {
    const int port = PerfMonitor_Port();
    if (port == 0) {
      return;
    }
    wchar_t url[64];
    swprintf_s(url, std::size(url), L"http://127.0.0.1:%d/%ls", port, view);
    ShellExecuteW(nullptr, L"open", url, nullptr, nullptr, SW_SHOWNORMAL);
  }

  gamecontrol::PanelControl g_controls[] = {
    {L"Flame graph sampling", gamecontrol::ControlKind::Choice, g_rateLabels, 0, 4,
     [](CGameMode&) {
       const int rate = ConfiguredSampleRate();
       for (int index = 0; index < static_cast<int>(std::size(g_rateChoices)); ++index) {
         if (g_rateChoices[index] == rate) {
           return index;
         }
       }
       return 0;
     },
     [](CGameMode&, int index) { SetConfiguredSampleRate(g_rateChoices[index]); }},
    {L"Detailed timing of actors, effects and models (slower)", gamecontrol::ControlKind::Toggle, nullptr, 0, 1,
     [](CGameMode&) { return g_fineZones.load(std::memory_order_relaxed) ? 1 : 0; },
     [](CGameMode&, int value) { g_fineZones.store(value != 0, std::memory_order_relaxed); }},
    {L"Open dashboard", gamecontrol::ControlKind::Action, nullptr, 0, 0, nullptr, [](CGameMode&, int) { OpenDashboard(L""); }},
    {L"Open flame graph", gamecontrol::ControlKind::Action, nullptr, 0, 0, nullptr, [](CGameMode&, int) { OpenDashboard(L"#flame"); }},
  };

  void PanelStatus(CGameMode&, wchar_t* text, unsigned size) {
    wchar_t fps[16] = L"-";
    SecondRecord second;
    const std::uint32_t head = g_seconds.Head();
    if (head != 0 && g_seconds.Get(head - 1, second)) {
      swprintf_s(fps, std::size(fps), L"%.0f", second.fps);
    }
    wchar_t sampling[48] = L"flame graph off";
    if (const int rate = SampleRate(); rate > 0) {
      swprintf_s(sampling, std::size(sampling), L"sampling %d of %d/s", AchievedSampleRate(), rate);
    }
    wchar_t port[32] = L"no port, dashboard off";
    if (const int bound = PerfMonitor_Port(); bound != 0) {
      swprintf_s(port, std::size(port), L"port %d", bound);
    }
    swprintf_s(text, size, L"%ls fps   |   %ls   |   %ls", fps, sampling, port);
  }

  const gamecontrol::ExtensionPanel g_panel = {
    L"Performance monitor", L"Sampling applies at once; Save keeps it. The dashboard opens in your browser.", g_controls,
    static_cast<unsigned>(std::size(g_controls)), &PanelStatus};
}

RO_PLUGIN_EXPORT const gamecontrol::ExtensionPanel* GameControl_GetPanelV1() {
  return &g_panel;
}

// Only the sampling rate is a setting; the zone detail is for this session.
RO_PLUGIN_EXPORT const char* GameControl_PanelSettingsV1(bool) {
  static char text[32];
  std::snprintf(text, sizeof(text), "{\"SampleRate\":%d}", ConfiguredSampleRate());
  return text;
}

RO_PLUGIN_EXPORT bool RoPlugin_Init(const RoHostApi* host) {
  if (host->version < 6) {
    host->Log("%s: needs RoPluginHost API 6 for settings, found %u", kName, host->version);
    return false;
  }
  const int port = static_cast<int>(host->SettingInt(kName, "Port"));
  const int sampleRate = static_cast<int>(host->SettingInt(kName, "SampleRate"));
  if (std::find(std::begin(g_rateChoices), std::end(g_rateChoices) - 1, sampleRate) == std::end(g_rateChoices) - 1) {
    g_rateChoices[5] = sampleRate;
    swprintf_s(g_customRateLabel, std::size(g_customRateLabel), L"%d Hz", sampleRate);
    g_controls[0].maximum = 5;
  }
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
    ro::Hook(host, &CConnection::ReadPacket, &ConnectionHook::ReadPacketDetour, g_readPacket, kName) &&
    ro::Hook(host, &CConnection::Send, &ConnectionHook::SendDetour, g_send, kName) &&
    ro::Hook(host, &CSession::AddPingSample, &SessionHook::AddPingSampleDetour, g_addPingSample, kName) &&
    ro::HookVirtual<&UIWindow::Update>(host, &WindowHook::UpdateDetour, g_windowUpdate, kName) &&
    ro::HookVirtual<&UIScrollWnd::Update>(host, &ScrollWindowHook::UpdateDetour, g_scrollUpdate, kName) &&
    ro::Hook(host, &CDCBitmap::UpdateCache, &BitmapHook::UpdateCacheDetour, g_updateCache, kName) &&
    ro::Hook(host, &CDCBitmap::UploadTexture, &BitmapHook::UploadTextureDetour, g_uploadTexture, kName) &&
    HookSubZones(host) &&
    ro::HookSystem(host, "user32.dll", "DispatchMessageA", &DispatchMessageDetour, g_dispatchMessage, kName);
  if (!hooked) {
    return false;
  }

  MeasureScopeCost();
  host->Log("%s: flame graph %s", kName, sampleRate > 0 ? "on" : "off (SampleRate is 0; perf_set_sample_rate turns it on)");
  if (sampleRate > 0) {
    host->Log("%s: sampling the main thread %d times a second, other busy threads up to 62 times", kName, sampleRate);
  }
  StartMonitor(sampleRate);
  StartServer(port, host, kName, kVersion);
  return true;
}
