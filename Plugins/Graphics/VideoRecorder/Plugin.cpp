// VideoRecorder: records what the game window shows, interface included, to H.264 or HEVC MP4 files through Media
// Foundation's sink writer (Encoder.cpp), on its own thread; each frame carries the QueryPerformanceCounter time it
// was presented, so the video plays at the game's real speed whatever its frame rate. Nothing is captured or hooked
// into the frame's work until a recording starts.
// - Codec, Quality, Encoder, MaxFps, Folder: the recording's format, read when a recording starts (Codec, Quality and
//   MaxFps can be changed in the GameControl panel, and saved from it).
// - DirectX 9: DeviceOwnerDX9::Present and ::Close (hooked, CaptureDX9.cpp): an asynchronous GPU copy of the back
//   buffer, read a few frames later. DirectX 7: DeviceOwnerDX7::Present (hooked, CaptureDX7.cpp).
// - Plugin renderers (DirectX 12, Vulkan, OpenGL: RendererCore's PluginRenderer, whose Present is not an exe
//   function): CMode::TakeScreenshot (hooked), which every mode's Update calls right after CRenderer::Present, asks
//   RendererCore_RequestReadback for the next frame, as GameControl's game_screenshot does, and reads the frame just
//   presented through CRenderer::LockBackBuffer (PluginRenderer::LockBackBuffer, the renderer's own ReadScene).
//   RendererCore offers no asynchronous readback yet, so that read waits for the frame on the GPU.
// - Hotkey: polled in the same CMode::TakeScreenshot detour, only while the game window has the focus.
// - GameControl discovers the panel and recording operations through optional exports (no dependency).
// - The floating controls and selection outline are owned Windows popups, outside the recorded back buffer.
//   With cursor capture off, CMode::DrawCursor is replaced for the clip by a desktop pointer, also outside the video.
// - ShutdownManagers (hooked): a recording still running when the game closes is finished, so the file plays.
#include "RoPlugin.h"

#include "Capture.h"
#include "Encoder.h"
#include "Selector.h"
#include "Toolbar.h"
#include "../../System/GameControl/ExtensionApi.h"
#include <jsoncons/json.hpp>

#include "Client/Application/ApplicationWindow.h"
#include "Client/Application/Launcher.h"
#include "Client/Mode/CMode.h"
#include "Render/Renderer.h"

#include <cstdio>
#include <cwchar>
#include <deque>
#include <iterator>
#include <string>

namespace recorder {
  const RoHostApi* g_host;

  namespace {
    enum class Hotkey { None, ScrollLock, CtrlShiftF9 };

    extern const gamecontrol::ExtensionPanel kPanel;
    Config g_config;           // the panel's values; the folder and encoder come from plugin.toml
    Area g_clipArea;           // includes a possible one-clip override from GameControl
    Hotkey g_hotkey = Hotkey::None;
    bool g_keyHeld;
    bool g_toolbarOpen, g_panelWasVisible;
    bool g_captureCursor = true, g_wasRecording;
    int g_delay;
    ULONGLONG g_startAt;
    struct Command { ToolbarAction action; int value; };
    std::deque<Command> g_commands;
    void (CMode::*g_drawCursor)();
    bool g_showedPointer;
    HCURSOR g_previousCursor;
    unsigned g_lastFrame;      // CRenderer::frame at the last plugin renderer read
    bool g_readbackAsked;      // RendererCore_RequestReadback was called for the frame being drawn
    std::wstring g_lastError;  // the last failure to start, for the panel

    void (CMode::*g_takeScreenshot)();
    void (*g_shutdownManagers)();

    constexpr const char* kCodecs[] = {"H264", "HEVC"};
    constexpr const char* kQualities[] = {"Best", "High", "Compact"};
    constexpr const char* kEncoders[] = {"Auto", "Hardware", "Software"};
    constexpr const char* kHotkeys[] = {"None", "ScrollLock", "CtrlShiftF9"};

    template <std::size_t N>
    int Index(const char* const (&names)[N], const char* value) {
      for (std::size_t i = 0; i < N; ++i) {
        if (std::strcmp(names[i], value) == 0) return static_cast<int>(i);
      }
      return 0;
    }

    bool Recording() {
      return Accepting();
    }

    bool StartRecording(const Config& config) {
      g_startAt = 0;
      if (Selecting()) {
        g_lastError = L"Confirm or cancel the area selection first";
        return false;
      }
      if (!config.area.Full() && (!g_renderer || !config.area.Fits(g_renderer->viewport.width, g_renderer->viewport.height))) {
        g_lastError = L"Choose an area inside the game window with even dimensions of at least 64 pixels";
        return false;
      }
      std::wstring error;
      g_readbackAsked = false;
      g_lastFrame = g_renderer ? g_renderer->frame : 0;
      if (!Start(config, error)) {
        g_lastError = error;
        char utf8[256] = {};
        WideCharToMultiByte(CP_UTF8, 0, error.c_str(), -1, utf8, sizeof(utf8) - 1, nullptr, nullptr);
        g_host->Log("%s: cannot record: %s", kName, utf8);
        return false;
      }
      g_clipArea = config.area;
      g_lastError.clear();
      return true;
    }

    // The DirectX 9 copies still on the GPU are read first: they are the recording's last frames.
    void StopRecording() {
      g_startAt = 0;
      if (!Recording()) return;
      FlushDX9();
      Stop();
    }

    void ShowSettings() {
      const HMODULE module = GetModuleHandleW(L"GameControl.dll");
      const auto show = module ? reinterpret_cast<decltype(&gamecontrol::GameControl_ShowPanel)>(
          GetProcAddress(module, "GameControl_ShowPanel")) : nullptr;
      if (!show || !show(&kPanel))
        MessageBoxW(hWnd, L"Enable GameControl 2.3 or later to open recorder settings.", L"Video recorder", MB_ICONINFORMATION);
    }

    int Countdown(ULONGLONG now) {
      return g_startAt > now ? static_cast<int>((g_startAt - now + 999) / 1000) : 0;
    }

    void StartInteractive() {
      if (StartRecording(g_config)) g_toolbarOpen = true;
      else if (g_toolbarOpen && !Selecting()) ShowSettings();
    }

    void ToggleRecording() {
      if (Recording() || g_startAt) StopRecording();
      else if (g_delay && !Selecting() && !Busy()) {
        g_lastError.clear();
        g_toolbarOpen = true;
        g_startAt = GetTickCount64() + g_delay * 1000;
      } else StartInteractive();
    }

    // Never flush the renderer or destroy the toolbar inside its own mouse handler.
    void DispatchCommands() {
      while (!g_commands.empty()) {
        const auto [action, value] = g_commands.front();
        g_commands.pop_front();
        switch (action) {
        case ToolbarAction::Record: ToggleRecording(); break;
        case ToolbarAction::Pause:
          if (Recording()) {
            if (!Paused()) FlushDX9();
            SetPaused(!Paused());
          }
          break;
        case ToolbarAction::Cancel:
          if (Recording()) {
            const bool resume = !Paused();
            if (resume) {
              FlushDX9();
              SetPaused(true);
            }
            if (MessageBoxW(hWnd, L"Discard this recording without saving?", L"Video recorder",
                            MB_YESNO | MB_ICONWARNING | MB_DEFBUTTON2) == IDYES) Stop(true);
            else if (resume) SetPaused(false);
          }
          break;
        case ToolbarAction::Select:
          if (!Recording() && !g_startAt && g_renderer) {
            SetArea({});
            CloseToolbar();
            SelectArea(hWnd, g_renderer->viewport.width, g_renderer->viewport.height, g_config.area);
          }
          break;
        case ToolbarAction::Delay: g_delay = value; break;
        case ToolbarAction::Audio: g_config.audio = value != 0; break;
        case ToolbarAction::Cursor: g_captureCursor = value != 0; break;
        case ToolbarAction::Settings: ShowSettings(); break;
        case ToolbarAction::Close:
          g_startAt = 0;
          g_toolbarOpen = false;
          CloseToolbar();
          break;
        }
      }
      if (g_startAt && GetTickCount64() >= g_startAt) StartInteractive();
    }

    void RestorePointer() {
      if (!g_showedPointer) return;
      ShowCursor(FALSE);
      SetCursor(g_previousCursor);
      g_showedPointer = false;
    }

    // A plugin renderer's frame, read right after it was presented.
    void CapturePluginFrame() {
      static const auto request = [] {
        const HMODULE core = GetModuleHandleA("RendererCore.dll");
        return core ? reinterpret_cast<bool (*)()>(GetProcAddress(core, "RendererCore_RequestReadback")) : nullptr;
      }();
      if (!g_renderer || !request) return;
      const unsigned frame = g_renderer->frame;
      if (frame == g_lastFrame) return;  // nothing presented (a skipped render)
      g_lastFrame = frame;
      LARGE_INTEGER now;
      QueryPerformanceCounter(&now);
      if (g_readbackAsked && Due(now.QuadPart)) {
        // PluginRenderer::LockBackBuffer copies the retained frame into memory the renderer owns until the next
        // lock. UnlockBackBuffer would upload it back unchanged: it is left out, and the pointer dropped.
        // Its rows are the device's width (pitch / 4); the viewport has the device's size (RendererCore_Resize).
        if (g_renderer->LockBackBuffer() && g_renderer->backBuffer.pixels && g_renderer->backBuffer.bitsPerPixel == 32) {
          const unsigned pitch = static_cast<unsigned>(g_renderer->backBuffer.pitch);
          Submit(g_renderer->backBuffer.pixels, pitch, pitch / 4, static_cast<unsigned>(g_renderer->viewport.height), now.QuadPart);
        } else {
          Drop(1);
        }
        g_renderer->backBuffer.pixels = nullptr;
      }
      // The next frame stays readable after its Present (flip-discard swap chains drop the back buffer).
      g_readbackAsked = Recording() && !Paused() && request();
    }

    bool HotkeyDown() {
      switch (g_hotkey) {
      case Hotkey::ScrollLock:
        return (GetAsyncKeyState(VK_SCROLL) & 0x8000) != 0;
      case Hotkey::CtrlShiftF9:
        return (GetAsyncKeyState(VK_F9) & GetAsyncKeyState(VK_CONTROL) & GetAsyncKeyState(VK_SHIFT) & 0x8000) != 0;
      default:
        return false;
      }
    }

    void PollHotkey() {
      if (g_hotkey == Hotkey::None) return;
      const bool down = HotkeyDown() && GetForegroundWindow() == hWnd;
      if (down && !g_keyHeld) {
        ToggleRecording();
      }
      g_keyHeld = down;
    }

    // ---- GameControl extension ---------------------------------------------------------------------------------

    using Json = jsoncons::ojson;

    std::string Utf8(const std::wstring& text) {
      std::string out(text.size() * 3 + 1, '\0');
      const int length = WideCharToMultiByte(CP_UTF8, 0, text.c_str(), static_cast<int>(text.size()), out.data(),
                                             static_cast<int>(out.size()), nullptr, nullptr);
      out.resize(length > 0 ? length : 0);
      return out;
    }

    Json AreaInfo(const Area& a) {
      return Json(jsoncons::json_object_arg, {{"full", a.Full()}, {"x", a.x}, {"y", a.y},
        {"width", a.Full() && g_renderer ? int(g_renderer->viewport.width) : a.width},
        {"height", a.Full() && g_renderer ? int(g_renderer->viewport.height) : a.height}});
    }

    const char* RecorderStatus(CGameMode&) {
      static std::string reply;
      constexpr const char* states[] = {"idle", "recording", "saving", "failed"};
      Status s;
      Read(s);
      Json result(jsoncons::json_object_arg, {{"state", states[static_cast<int>(s.state)]},
        {"recording", s.state == State::Recording}, {"path", Utf8(s.path)}, {"frames", s.frames},
        {"dropped", s.dropped}, {"seconds", s.seconds}, {"bytes", s.bytes}, {"error", Utf8(s.error)},
        {"start_error", Utf8(g_lastError)}, {"area", AreaInfo(g_config.area)}, {"selecting", Selecting()},
        {"codec", kCodecs[static_cast<int>(g_config.codec)]}, {"quality", kQualities[static_cast<int>(g_config.quality)]},
        {"encoder", kEncoders[static_cast<int>(g_config.encoder)]}, {"max_fps", g_config.maxFps},
        {"folder", Utf8(g_config.folder)}, {"hotkey", kHotkeys[static_cast<int>(g_hotkey)]},
        {"countdown", Countdown(GetTickCount64())}, {"paused", Paused()}, {"capture_cursor", g_captureCursor}});
      if (s.frames) {
        result["actual_codec"] = s.hevc ? "HEVC" : "H264";
        result["hardware"] = s.hardware;
      }
      if (s.area.width) {
        auto clip = AreaInfo(s.area);
        clip["full"] = s.full;
        result["clip_area"] = std::move(clip);
      }
      reply.clear();
      result.dump(reply);
      return reply.c_str();
    }

    const char* Invoke(CGameMode&, const char* id, const char* arguments, bool* success) {
      static std::string reply;
      Status status;
      *success = false;
      reply.clear();
      if (std::strcmp(id, "stop") == 0) {
        const bool was = Recording();
        StopRecording();
        Read(status);
        Json(jsoncons::json_object_arg, {{"was_recording", was}, {"path", Utf8(status.path)}, {"frames", status.frames},
          {"dropped", status.dropped}, {"seconds", status.seconds}, {"bytes", status.bytes}}).dump(reply);
      } else {
        const bool setArea = std::strcmp(id, "set_area") == 0;
        const auto args = Json::parse(arguments);
        if (setArea && args.empty()) {
          auto area = AreaInfo(g_config.area);
          area["selecting"] = Selecting();
          area.dump(reply);
          *success = true;
          return reply.c_str();
        }
        if (g_startAt) return "Cancel the recording countdown first.";
        if (Recording()) {
          Read(status);
          reply = "Already recording to " + Utf8(status.path) + ".";
          return reply.c_str();
        }
        Area area = g_config.area;
        if (setArea && args.size() == 1 && args.get_value_or<bool>("full", false)) {
          area = {};
        } else if (!args.empty()) {
          auto pixel = [&](const char* key) {
            if (!args.contains(key)) return -1;
            const auto v = args.at(key).as<std::uint64_t>();
            return v <= INT_MAX ? static_cast<int>(v) : -1;
          };
          area = {pixel("x"), pixel("y"), pixel("width"), pixel("height")};
          if (args.size() != 4 || !g_renderer || !area.Fits(g_renderer->viewport.width, g_renderer->viewport.height)) {
            return "Supply x,y,width,height inside the window; dimensions must be even and at least 64.";
          }
        }
        if (setArea) {
          SetArea(area);
          *success = true;
          return "{\"applied\":true}";
        }
        Config config = g_config;
        config.audio = false;  // Automation remains video-only; the speaker is an interactive control.
        config.area = area;
        if (!StartRecording(config)) {
          reply = Utf8(g_lastError) + ".";
          return reply.c_str();
        }
        Read(status);
        Json(jsoncons::json_object_arg, {{"recording", true}, {"path", Utf8(status.path)}}).dump(reply);
      }
      *success = true;
      return reply.c_str();
    }

    const char* Recordings(CGameMode&, const char*, const char*, bool* success) {
      static std::string reply;
      *success = false;
      std::wstring folder = g_config.folder;
      while (!folder.empty() && (folder.back() == L'\\' || folder.back() == L'/')) folder.pop_back();
      folder += L'\\';
      WIN32_FIND_DATAW file;
      const HANDLE search = FindFirstFileW((folder + L"RO_*.mp4").c_str(), &file);
      if (search == INVALID_HANDLE_VALUE) {
        const DWORD error = GetLastError();
        if (error != ERROR_FILE_NOT_FOUND && error != ERROR_PATH_NOT_FOUND) return "Cannot open the recording folder.";
        *success = true;
        return "[]";
      }
      Status status;
      Read(status);
      reply = "[";
      do {
        if (file.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) continue;
        const std::wstring path = folder + file.cFileName;
        const bool active = (status.state == State::Recording || status.state == State::Saving) && path == status.path;
        const auto bytes = (std::uint64_t(file.nFileSizeHigh) << 32) | file.nFileSizeLow;
        const auto& time = file.ftLastWriteTime;
        const auto ticks = (std::uint64_t(time.dwHighDateTime) << 32) | time.dwLowDateTime;
        if (reply.size() > 1) reply += ',';
        Json(jsoncons::json_object_arg, {{"name", Utf8(file.cFileName)}, {"path", Utf8(path)}, {"bytes", bytes},
          {"modified_ms", static_cast<std::int64_t>(ticks / 10000) - 11644473600000LL}, {"active", active}}).dump(reply);
      } while (FindNextFileW(search, &file));
      const DWORD end = GetLastError();
      FindClose(search);
      if (end != ERROR_NO_MORE_FILES) return "Cannot finish reading the recording folder.";
      reply += ']';
      *success = true;
      return reply.c_str();
    }

    const gamecontrol::Operation kActions[] = {
      {"start", "Record MP4 using the panel area, or supply all four pixel coordinates for this clip only.",
       {{"x", "integer", "Left edge from game origin", true}, {"y", "integer", "Top edge from game origin", true},
        {"width", "integer", "Even width, at least 64", true}, {"height", "integer", "Even height, at least 64", true}}, Invoke, nullptr},
      {"set_area", "Read the panel crop with no arguments, set all four values or reset with full:true.",
       {{"x", "integer", "Left edge", true}, {"y", "integer", "Top edge", true}, {"width", "integer", "Even width, at least 64", true},
        {"height", "integer", "Even height, at least 64", true}, {"full", "boolean", "Reset to full screen", true}}, Invoke, nullptr},
      {"stop", "Stop recording. The file finishes in the background; returns frames, dropped frames, seconds and bytes so far.",
       {}, Invoke, nullptr},
    };
    const gamecontrol::Operation kDatasets[] = {
      {"recordings", "RO_*.mp4 in the video folder. modified_ms is Unix time; active includes saving.",
       {}, Recordings, "name,path,bytes,modified_ms,active"},
    };
    const gamecontrol::ExtensionV2 kExtension = {
      kActions, unsigned(std::size(kActions)), kDatasets, unsigned(std::size(kDatasets)), RecorderStatus};

    struct ModeHook : CMode {
      void DrawCursorDetour() {
        if (g_captureCursor || !Recording()) {
          RestorePointer();
          (this->*g_drawCursor)();
          return;
        }
        // The game also advances the cursor animation and notifies UI windows in DrawCursor.
        // Move only its sprite off-screen, never the mouse used by hit tests.
        const float offset = cursorOffsetX;
        cursorOffsetX = -65536.0f;
        (this->*g_drawCursor)();
        cursorOffsetX = offset;
        if (!g_showedPointer) {
          g_previousCursor = GetCursor();
          ShowCursor(TRUE);
          g_showedPointer = true;
        }
        POINT p;
        if (GetCursorPos(&p) && WindowFromPoint(p) == hWnd) {
          static const HCURSOR arrow = LoadCursor(nullptr, IDC_ARROW);
          SetCursor(arrow);
        }
      }

      void TakeScreenshotDetour() {
        (this->*g_takeScreenshot)();
        if (!g_nativePresented && (Recording() || g_readbackAsked)) CapturePluginFrame();
        g_nativePresented = false;
        static const auto visible = [] {
          const HMODULE module = GetModuleHandleW(L"GameControl.dll");
          return module ? reinterpret_cast<decltype(&gamecontrol::GameControl_PanelVisible)>(
              GetProcAddress(module, "GameControl_PanelVisible")) : nullptr;
        }();
        const bool panel = visible && visible(&kPanel);
        if (panel && !g_panelWasVisible) g_toolbarOpen = true;
        g_panelWasVisible = panel;
        PollHotkey();
        DispatchCommands();
        const bool recording = Recording();
        if (g_wasRecording && !recording && g_toolbarOpen && !panel) {
          Status status;
          Read(status);
          if (status.state == State::Failed) ShowSettings();
        }
        g_wasRecording = recording;
        if (!recording || g_captureCursor) RestorePointer();
        const Area& area = recording ? g_clipArea : g_config.area;
        if (area.Full() && !g_toolbarOpen && !panel && !recording && !Selecting()) {
          CloseAreaOverlay();
          return;
        }
        SyncAreaOverlay(hWnd, g_renderer ? g_renderer->viewport.width : 0, g_renderer ? g_renderer->viewport.height : 0,
                        area, recording);
        RECT bounds;
        if (g_toolbarOpen && OutlineBounds(bounds)) {
          SyncToolbar(hWnd, bounds, recording, Paused(), Countdown(GetTickCount64()), g_delay, g_config.audio, g_captureCursor);
        } else CloseToolbar();
      }
    };

    void ShutdownManagersDetour() {
      RestorePointer();
      CloseToolbar();
      CloseAreaOverlay();
      if (Recording()) {
        StopRecording();
        g_host->Log("%s: the game is closing, finishing the recording", kName);
      }
      Join(10000);
      g_shutdownManagers();
    }

    // ---- GameControl panel -------------------------------------------------------------------------------------

    const wchar_t* const kCodecLabels[] = {L"H.264", L"HEVC (H.265)"};
    const wchar_t* const kQualityLabels[] = {L"Best", L"High", L"Compact"};

    const wchar_t* const kTransport[] = {L"Start recording", L"Stop recording"};
    const gamecontrol::PanelControl kControls[] = {
      {L"Record", gamecontrol::ControlKind::Toggle, kTransport, 0, 1, [](CGameMode&) { return Recording() || g_startAt ? 1 : 0; },
       [](CGameMode&, int on) {
         if (on && !Recording() && !g_startAt) ToggleRecording();
         else if (!on) StopRecording();
       }},
      {L"Select recording area", gamecontrol::ControlKind::Action, nullptr, 0, 0, nullptr, [](CGameMode&, int) {
         if (Recording() || g_startAt || !g_renderer) return;
         CloseToolbar();
         g_toolbarOpen = true;
         g_lastError.clear();
         SelectArea(hWnd, g_renderer->viewport.width, g_renderer->viewport.height, g_config.area);
       }},
      {L"Reset to full screen", gamecontrol::ControlKind::Action, nullptr, 0, 0, nullptr, [](CGameMode&, int) {
         if (!Recording() && !g_startAt) SetArea({});
       }},
      {L"Video format", gamecontrol::ControlKind::Choice, kCodecLabels, 0, 1, [](CGameMode&) { return static_cast<int>(g_config.codec); },
       [](CGameMode&, int v) { g_config.codec = static_cast<Codec>(v); }},
      {L"Quality", gamecontrol::ControlKind::Choice, kQualityLabels, 0, 2, [](CGameMode&) { return static_cast<int>(g_config.quality); },
       [](CGameMode&, int v) { g_config.quality = static_cast<Quality>(v); }},
      {L"Maximum frames per second", gamecontrol::ControlKind::Range, nullptr, 10, 144, [](CGameMode&) { return g_config.maxFps; },
       [](CGameMode&, int v) { g_config.maxFps = v; }},
      {L"Recording toolbar", gamecontrol::ControlKind::Toggle, nullptr, 0, 1, [](CGameMode&) { return int(g_toolbarOpen); },
       [](CGameMode&, int on) {
         g_toolbarOpen = on != 0;
         if (!on) { g_startAt = 0; CloseToolbar(); }
       }},
      {L"Open Folder", gamecontrol::ControlKind::Action, nullptr, 0, 0, nullptr, [](CGameMode&, int) {
         if (!CreateFolders(g_config.folder) ||
             reinterpret_cast<INT_PTR>(ShellExecuteW(hWnd, L"open", g_config.folder.c_str(), nullptr, nullptr, SW_SHOWNORMAL)) <= 32)
           MessageBoxW(hWnd, g_config.folder.c_str(), L"Cannot open video folder", MB_ICONERROR);
       }},
    };

    void PanelStatus(CGameMode&, wchar_t* text, unsigned size) {
      if (g_startAt) {
        swprintf_s(text, size, L"Recording starts in %d s. Stop to cancel.", Countdown(GetTickCount64()));
        return;
      }
      Status status;
      Read(status);
      if (Selecting()) {
        swprintf_s(text, size, L"Selecting area: Enter to apply, Escape to cancel");
        return;
      }
      const wchar_t* slash = std::wcsrchr(status.path.c_str(), L'\\');
      const wchar_t* file = slash ? slash + 1 : status.path.c_str();
      const unsigned seconds = static_cast<unsigned>(status.seconds);
      const double megabytes = static_cast<double>(status.bytes) / (1024.0 * 1024.0);
      switch (status.state) {
      case State::Recording:
        swprintf_s(text, size, L"%s %u:%02u  |  %.1f MB  |  %u dropped  |  %s%s  |  %s", Paused() ? L"Paused" : L"Recording",
                   seconds / 60, seconds % 60, megabytes,
                   status.dropped, status.hevc ? L"HEVC" : L"H.264", status.frames ? (status.hardware ? L" (GPU)" : L" (CPU)") : L"", file);
        break;
      case State::Saving:
        swprintf_s(text, size, L"Saving %s...", file);
        break;
      case State::Failed:
        swprintf_s(text, size, L"Recording failed: %s", status.error.c_str());
        break;
      default:
        if (!g_lastError.empty()) swprintf_s(text, size, L"Cannot record: %s", g_lastError.c_str());
        else if (!g_config.area.Full()) {
          const Area& a = g_config.area;
          swprintf_s(text, size, L"Area: %d x %d at (%d, %d)  |  %s", a.width, a.height, a.x, a.y, file);
        }
        else if (status.path.empty()) swprintf_s(text, size, L"Ready  |  Full screen");
        else swprintf_s(text, size, L"Saved %s  |  %u:%02u  |  %.1f MB  |  %u dropped%s%s", file, seconds / 60, seconds % 60,
                        megabytes, status.dropped, status.error.empty() ? L"" : L"  |  ", status.error.c_str());
        break;
      }
    }

    const gamecontrol::ExtensionPanel kPanel = {
      L"Video recorder", L"Stop recording to save the MP4 in your video folder.",
      kControls, static_cast<unsigned>(std::size(kControls)), PanelStatus};
  }

  void ToolbarCommand(ToolbarAction action, int value) {
    g_commands.push_back({action, value});
  }

  void SetArea(Area area) {
    g_startAt = 0;
    CloseAreaOverlay();
    g_config.area = area;
    if (!area.Full()) g_toolbarOpen = true;
    g_lastError.clear();
  }
}

RO_PLUGIN_EXPORT const gamecontrol::ExtensionV2* GameControl_GetExtensionV2() { return &recorder::kExtension; }

RO_PLUGIN_EXPORT const gamecontrol::ExtensionPanel* GameControl_GetPanelV1() {
  return &recorder::kPanel;
}

RO_PLUGIN_EXPORT const char* GameControl_PanelSettingsV1(bool saved) {
  using namespace recorder;
  static char text[192];
  if (saved) return text;
  const Area& a = g_config.area;
  char region[64] = {};
  if (!a.Full()) std::snprintf(region, sizeof(region), "%d,%d,%d,%d", a.x, a.y, a.width, a.height);
  std::snprintf(text, sizeof(text), "{\"Codec\":\"%s\",\"Quality\":\"%s\",\"MaxFps\":%d,\"Area\":\"%s\"}", kCodecs[static_cast<int>(g_config.codec)],
                kQualities[static_cast<int>(g_config.quality)], g_config.maxFps, region);
  return text;
}

RO_PLUGIN_EXPORT bool RoPlugin_Init(const RoHostApi* host) {
  using namespace recorder;
  if (host->version < 7) {
    host->Log("%s: needs RoPluginHost API 7, found %u", kName, host->version);
    return false;
  }
  g_host = host;
  g_config.codec = static_cast<Codec>(Index(kCodecs, host->SettingString(kName, "Codec")));
  g_config.quality = static_cast<Quality>(Index(kQualities, host->SettingString(kName, "Quality")));
  g_config.encoder = static_cast<EncoderChoice>(Index(kEncoders, host->SettingString(kName, "Encoder")));
  g_config.maxFps = static_cast<int>(std::clamp(host->SettingInt(kName, "MaxFps"), 10ll, 144ll));
  g_config.folder = host->SettingPath(kName, "Folder");
  g_config.audio = true;
  const char* region = host->SettingString(kName, "Area");
  if (*region) {
    Area& a = g_config.area;
    char extra;
    if (sscanf_s(region, " %9d , %9d , %9d , %9d %c", &a.x, &a.y, &a.width, &a.height, &extra, 1u) != 4 || a.Full()) {
      host->Log("%s: invalid Area, select a region or reset to full screen before recording", kName);
      a = {-1, -1, 0, 0};  // Never silently record outside the requested area.
    }
  }
  g_toolbarOpen = !g_config.area.Full();
  g_hotkey = static_cast<Hotkey>(Index(kHotkeys, host->SettingString(kName, "Hotkey")));
  host->Log("%s: videos go to %s, start/stop key %s", kName, host->SettingString(kName, "Folder"), kHotkeys[static_cast<int>(g_hotkey)]);
  return InstallCaptureDX9(host) && InstallCaptureDX7(host) &&
         ro::Hook(host, &CMode::DrawCursor, &ModeHook::DrawCursorDetour, g_drawCursor, kName) &&
         ro::Hook(host, &CMode::TakeScreenshot, &ModeHook::TakeScreenshotDetour, g_takeScreenshot, kName) &&
         ro::Hook(host, &ShutdownManagers, &ShutdownManagersDetour, g_shutdownManagers, kName);
}
