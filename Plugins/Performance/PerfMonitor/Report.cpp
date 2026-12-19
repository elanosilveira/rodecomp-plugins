#include "Report.h"

#include "Monitor.h"
#include "PacketNames.h"
#include "Recorder.h"
#include "Renderer.h"
#include "Symbols.h"
#include "Trigger.h"
#include "WindowStats.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <mutex>
#include <stdexcept>
#include <thread>
#include <unordered_map>

namespace perf {
  namespace {
    using Json = jsoncons::ojson;

    Json Object() {
      return Json(jsoncons::json_object_arg);
    }
    Json Array() {
      return Json(jsoncons::json_array_arg);
    }

    // "ZC_NOTIFY_TIME (0x007F)": rodecomp's name and the id, or the id alone for a packet it doesn't name.
    std::string PacketLabel(std::uint32_t id) {
      const auto found = std::lower_bound(std::begin(kPacketNames), std::end(kPacketNames), id,
                                          [](const PacketName& entry, std::uint32_t value) { return static_cast<std::uint32_t>(entry.id) < value; });
      char text[96];
      if (found != std::end(kPacketNames) && static_cast<std::uint32_t>(found->id) == id) {
        std::snprintf(text, sizeof(text), "%s (0x%04X)", found->name, id);
      } else {
        std::snprintf(text, sizeof(text), "0x%04X", id);
      }
      return text;
    }

    // The game's text (file names, map names) is in its own code page, Korean; JSON is UTF-8.
    std::string Utf8(const char* text) {
      wchar_t wide[128];
      char out[384];
      const int length = MultiByteToWideChar(949, 0, text, -1, wide, static_cast<int>(std::size(wide)));
      if (length <= 0 || WideCharToMultiByte(CP_UTF8, 0, wide, length, out, sizeof(out), nullptr, nullptr) <= 0) {
        return {};
      }
      return out;
    }

    // Rounded, so the text carries the digits that mean something and no more.
    double R(double value, int digits = 2) {
      if (!std::isfinite(value)) {
        return 0;
      }
      const double scale = std::pow(10.0, digits);
      return std::round(value * scale) / scale;
    }

    double Number(const Json& parameters, const char* key, double fallback, double low, double high) {
      if (!parameters.is_object() || !parameters.contains(key)) {
        return fallback;
      }
      const Json& item = parameters.at(key);
      double value;
      if (item.is_string()) {
        const std::string text = item.as<std::string>();
        char* end = nullptr;
        value = std::strtod(text.c_str(), &end);
        if (end == text.c_str() || *end != '\0') {
          throw std::invalid_argument(std::string(key) + " must be a number");
        }
      } else if (item.is_number()) {
        value = item.as_double();
      } else {
        throw std::invalid_argument(std::string(key) + " must be a number");
      }
      return std::clamp(value, low, high);
    }

    std::string Text(const Json& parameters, const char* key) {
      if (!parameters.is_object() || !parameters.contains(key) || !parameters.at(key).is_string()) {
        return {};
      }
      return parameters.at(key).as<std::string>();
    }

    std::uint64_t Now() {
      if (UsPerTick() <= 0) {
        throw std::runtime_error("the monitor is still starting, ask again in a moment");
      }
      return __rdtsc();
    }

    std::uint64_t TicksOf(double seconds) {
      return static_cast<std::uint64_t>(seconds * 1e6 / UsPerTick());
    }

    double Seconds(std::uint64_t ticks) {
      return R(Uptime(ticks), 4);
    }

    // The ticks of a t_s (seconds on PerfMonitor's clock, as every report gives them).
    std::uint64_t TicksAt(double seconds) {
      return g_clock.startTicks + TicksOf(std::max(seconds, 0.0));
    }

    // The time a report covers: from_s .. to_s when given (to_s defaults to now), else the last `seconds`.
    struct Span {
      std::uint64_t from, to, now;
      bool exact;  // from_s was given
    };

    Span ReadSpan(const Json& parameters, double fallback, double longest) {
      Span span;
      span.now = Now();
      const double now = Uptime(span.now);
      span.exact = parameters.is_object() && parameters.contains("from_s");
      if (span.exact) {
        const double from = Number(parameters, "from_s", 0, 0, now);
        const double to = Number(parameters, "to_s", now, from, now);
        span.from = TicksAt(from);
        span.to = std::min(TicksAt(to), span.now);
      } else {
        const double seconds = Number(parameters, "seconds", fallback, 0.001, longest);
        span.to = span.now;
        span.from = span.now - std::min(TicksOf(seconds), span.now - g_clock.startTicks);
      }
      return span;
    }

    void WriteSpan(Json& out, const Span& span) {
      out.insert_or_assign("now_s", Seconds(span.now));
      out.insert_or_assign("from_s", Seconds(span.from));
      out.insert_or_assign("to_s", Seconds(span.to));
    }

    // The frames that began in a span, oldest first, and the seconds they cover.
    struct Window {
      std::vector<FrameRecord> frames;
      Span range;
      std::uint64_t now;
      double span;  // seconds
    };

    // One buffer for every report (they run one at a time): a span can hold the whole ring, 24 MB.
    Window& SharedWindow() {
      static Window window;
      return window;
    }

    // The frames that began at or after `from` and at or before `to`, through the ring's index: no copy of the rest.
    void ReadFrames(std::uint64_t from, std::uint64_t to, std::vector<FrameRecord>& out) {
      const Ring<FrameRecord, FrameCapacity>& ring = g_recorder.frames;
      const std::uint32_t first = ring.Find([from](const FrameRecord& frame) { return frame.begin < from; });
      const std::uint32_t end = ring.Find([to](const FrameRecord& frame) { return frame.begin <= to; });
      ring.ReadRange(first, end, out);
      // A record overwritten while it was searched can put the bounds off by one: trim to the span.
      while (!out.empty() && out.front().begin < from) {
        out.erase(out.begin());
      }
      while (!out.empty() && out.back().begin > to) {
        out.pop_back();
      }
    }

    void ReadWindow(const Span& range, Window& window) {
      window.range = range;
      window.now = range.now;
      ReadFrames(range.from, range.to, window.frames);
      // Frames older than the ring holds are gone: the span is what is left, never more than was asked for.
      if (window.frames.empty()) {
        window.span = 0.0;
      } else {
        const FrameRecord& first = window.frames.front();
        const std::uint64_t start = std::max(range.from, first.begin - std::min(first.begin, TicksOf(first.gap / 1e6)));
        const FrameRecord& last = window.frames.back();
        // An exact span ends at to_s; one that looks back ends now, after the last frame.
        const std::uint64_t end = range.exact ? std::min(range.to, last.begin + TicksOf(last.work / 1e6)) : range.to;
        window.span = std::max(Microseconds(end - start), 1.0) / 1e6;
      }
    }

    // A window message by name, for the common ones; else its number.
    std::string MessageName(std::uint32_t message) {
      static const struct {
        std::uint32_t id;
        const char* name;
      } names[] = {
        {0x0001, "WM_CREATE"}, {0x0003, "WM_MOVE"}, {0x0005, "WM_SIZE"}, {0x0006, "WM_ACTIVATE"}, {0x0007, "WM_SETFOCUS"},
        {0x0008, "WM_KILLFOCUS"}, {0x000F, "WM_PAINT"}, {0x0010, "WM_CLOSE"}, {0x0014, "WM_ERASEBKGND"}, {0x001C, "WM_ACTIVATEAPP"},
        {0x0020, "WM_SETCURSOR"}, {0x0024, "WM_GETMINMAXINFO"}, {0x0046, "WM_WINDOWPOSCHANGING"}, {0x0047, "WM_WINDOWPOSCHANGED"},
        {0x007F, "WM_GETICON"}, {0x0084, "WM_NCHITTEST"}, {0x0085, "WM_NCPAINT"}, {0x0086, "WM_NCACTIVATE"}, {0x00A0, "WM_NCMOUSEMOVE"},
        {0x00FF, "WM_INPUT"}, {0x0100, "WM_KEYDOWN"}, {0x0101, "WM_KEYUP"}, {0x0102, "WM_CHAR"}, {0x0104, "WM_SYSKEYDOWN"},
        {0x0105, "WM_SYSKEYUP"}, {0x0112, "WM_SYSCOMMAND"}, {0x0113, "WM_TIMER"}, {0x0200, "WM_MOUSEMOVE"}, {0x0201, "WM_LBUTTONDOWN"},
        {0x0202, "WM_LBUTTONUP"}, {0x0204, "WM_RBUTTONDOWN"}, {0x0205, "WM_RBUTTONUP"}, {0x020A, "WM_MOUSEWHEEL"},
        {0x0215, "WM_CAPTURECHANGED"}, {0x0231, "WM_ENTERSIZEMOVE"}, {0x0232, "WM_EXITSIZEMOVE"}, {0x0281, "WM_IME_SETCONTEXT"},
        {0x0282, "WM_IME_NOTIFY"}, {0x02A3, "WM_MOUSELEAVE"}, {0x0400, "WM_USER"},
      };
      for (const auto& entry : names) {
        if (entry.id == message) {
          return entry.name;
        }
      }
      char text[16];
      std::snprintf(text, sizeof(text), "0x%04X", message);
      return text;
    }

    Json SlowestMessage(const FrameRecord& frame) {
      Json json = Object();
      json.insert_or_assign("message", MessageName(frame.message));
      json.insert_or_assign("wparam", frame.wParam);
      json.insert_or_assign("lparam", frame.lParam);
      json.insert_or_assign("ms", R(frame.messageTime / 1000.0, 3));
      json.insert_or_assign("messages_in_frame", frame.messages);
      return json;
    }

    float Period(const FrameRecord& frame) {
      return (frame.gap + frame.work) / 1000.0f;
    }

    float Percentile(const std::vector<float>& sorted, int percent) {
      return sorted.empty() ? 0.0f : sorted[std::min(sorted.size() - 1, sorted.size() * percent / 100)];
    }

    const char* ModeName(const Window& window) {
      return window.frames.empty() ? "none" : window.frames.back().mode == 1 ? "game" : "login";
    }

    Json Summary(const Json& parameters) {
      Window& window = SharedWindow();
      ReadWindow(ReadSpan(parameters, 5, 600), window);
      const std::size_t count = window.frames.size();

      Json out = Object();
      WriteSpan(out, window.range);
      out.insert_or_assign("window_s", R(window.span, 3));
      out.insert_or_assign("mode", ModeName(window));

      std::vector<float> periods;
      periods.reserve(count);
      double work = 0, gap = 0, self[ZoneCount] = {}, total[ZoneCount] = {}, calls[ZoneCount] = {}, primitives = 0;
      std::uint64_t packetsIn = 0, bytesIn = 0, packetsOut = 0, bytesOut = 0;
      std::size_t drawn = 0;
      for (const FrameRecord& frame : window.frames) {
        periods.push_back(Period(frame));
        work += frame.work;
        gap += frame.gap;
        for (int zone = 0; zone < ZoneCount; ++zone) {
          self[zone] += frame.self[zone];
          total[zone] += frame.total[zone];
          calls[zone] += frame.calls[zone];
        }
        primitives += frame.primitives;
        drawn += frame.rendered;
        packetsIn += frame.packetsIn;
        bytesIn += frame.bytesIn;
        packetsOut += frame.packetsOut;
        bytesOut += frame.bytesOut;
      }
      std::sort(periods.begin(), periods.end());
      const double frames = count ? static_cast<double>(count) : 1.0;
      const double span = window.span > 0 ? window.span : 1.0;
      const double period = (work + gap) / frames / 1000.0;

      out.insert_or_assign("fps", R(drawn / span, 1));
      out.insert_or_assign("updates_s", R(count / span, 1));
      Json frameMs = Object();
      frameMs.insert_or_assign("avg", R(period));
      frameMs.insert_or_assign("p50", R(Percentile(periods, 50)));
      frameMs.insert_or_assign("p95", R(Percentile(periods, 95)));
      frameMs.insert_or_assign("p99", R(Percentile(periods, 99)));
      frameMs.insert_or_assign("max", R(periods.empty() ? 0.0f : periods.back()));
      out.insert_or_assign("frame_ms", std::move(frameMs));
      // Low rates: the update rate the slowest 1% / 0.1% of frames would give, from their frame time.
      Json lows = Object();
      const float p99 = Percentile(periods, 99), p999 = periods.empty() ? 0.0f : periods[std::min(periods.size() - 1, periods.size() * 999 / 1000)];
      lows.insert_or_assign("low_1pct", R(p99 > 0 ? 1000.0 / p99 : 0.0, 1));
      lows.insert_or_assign("low_0_1pct", R(p999 > 0 ? 1000.0 / p999 : 0.0, 1));
      out.insert_or_assign("updates_low_s", std::move(lows));
      out.insert_or_assign("work_ms", R(work / frames / 1000.0, 3));

      // Every part of the average frame; the parts add up to frame_ms.avg. A zone's ms leaves out the zones inside it
      // (`in` names the zone it is usually inside); with_children_ms includes them.
      struct Part {
        std::string name, function;
        const char* parent;
        double ms, totalMs, calls;
      };
      std::vector<Part> parts;
      double accounted = 0, allCalls = 0;
      for (int zone = 0; zone < ZoneCount; ++zone) {
        accounted += self[zone];
        allCalls += calls[zone];
        if (calls[zone] > 0) {
          parts.push_back({kZones[zone].name, kZones[zone].function, kZones[zone].parent, self[zone] / frames / 1000.0, total[zone] / frames / 1000.0,
                           calls[zone] / frames});
        }
      }
      std::sort(parts.begin(), parts.end(), [](const Part& a, const Part& b) { return a.ms > b.ms; });
      if (count) {
        parts.push_back({"Other game code", "the rest of the mode's Update", nullptr, std::max(0.0, work - accounted) / frames / 1000.0, 0, 0});
        parts.push_back({"Between frames", "the mode loop; CGameMode::Run sleeps 1 ms", nullptr, gap / frames / 1000.0, 0, 0});
      }
      Json zones = Array();
      for (const Part& part : parts) {
        Json zone = Object();
        zone.insert_or_assign("name", part.name);
        zone.insert_or_assign("function", part.function);
        if (part.parent != nullptr) {
          zone.insert_or_assign("in", part.parent);
        }
        zone.insert_or_assign("ms", R(part.ms, 3));
        zone.insert_or_assign("pct", R(period > 0 ? 100.0 * part.ms / period : 0.0, 1));
        if (part.calls > 0) {
          zone.insert_or_assign("with_children_ms", R(part.totalMs, 3));
          zone.insert_or_assign("calls", R(part.calls, 1));
        }
        zones.push_back(std::move(zone));
      }
      out.insert_or_assign("zones", std::move(zones));
      // What timing the zones costs the game per frame: calls times the cost of one, measured at start. Included in
      // the zones' own times.
      Json measuring = Object();
      measuring.insert_or_assign("zone_call_ns", R(g_recorder.scopeTicks * UsPerTick() * 1000.0, 1));
      measuring.insert_or_assign("zone_calls_per_frame", R(allCalls / frames, 0));
      measuring.insert_or_assign("ms_per_frame", R(allCalls / frames * g_recorder.scopeTicks * UsPerTick() / 1000.0, 3));
      measuring.insert_or_assign("zone_detail", g_fineZones.load(std::memory_order_relaxed) ? "fine" : "basic");
      out.insert_or_assign("measuring_cost", std::move(measuring));

      if (count) {
        const FrameRecord& last = window.frames.back();
        Json scene = Object();
        scene.insert_or_assign("primitives", R(primitives / std::max<std::size_t>(drawn, 1), 0));
        if (last.mode == 1) {
          scene.insert_or_assign("actors", last.actors);
          scene.insert_or_assign("objects", last.objects);
          scene.insert_or_assign("items", last.items);
          scene.insert_or_assign("skills", last.skills);
        }
        out.insert_or_assign("scene", std::move(scene));
      }

      const ProcessStats process = Process();
      Json processJson = Object();
      processJson.insert_or_assign("cpu_pct", R(process.cpu, 1));
      processJson.insert_or_assign("monitor_cpu_pct", R(process.monitorCpu, 1));
      processJson.insert_or_assign("private_mb", R(process.privateMb, 0));
      processJson.insert_or_assign("free_address_mb", R(process.freeAddressMb, 0));
      processJson.insert_or_assign("gdi_objects", process.gdiObjects);
      out.insert_or_assign("process", std::move(processJson));

      Json network = Object();
      static std::vector<PingRecord> pings;
      g_recorder.pings.Read(1, pings);
      if (!pings.empty() && Microseconds(window.now - pings[0].time) < 30e6) {
        network.insert_or_assign("ping_ms", pings[0].milliseconds);
      } else {
        network.insert_or_assign("ping_ms", Json::null());
      }
      const TcpStats tcp = Tcp();
      if (tcp.valid) {
        network.insert_or_assign("rtt_ms", R(tcp.rtt, 1));
      } else {
        network.insert_or_assign("rtt_ms", Json::null());
      }
      network.insert_or_assign("in_bytes_s", R(bytesIn / span, 0));
      network.insert_or_assign("out_bytes_s", R(bytesOut / span, 0));
      network.insert_or_assign("in_packets_s", R(packetsIn / span, 1));
      network.insert_or_assign("out_packets_s", R(packetsOut / span, 1));
      out.insert_or_assign("network", std::move(network));

      // The plugin renderer's own count of what it was given and what it presented, over its last one-second
      // window. Submitted frames are not displayed frames: only presents reach the screen, and the display may show
      // fewer still (vsync, compositor). Null without a plugin renderer.
      const RendererSecond renderer = Renderer();
      if (renderer.core) {
        const RendererFrameStats& stats = renderer.frame;
        Json json = Object();
        json.insert_or_assign("window_s", R(stats.seconds, 3));
        json.insert_or_assign("submitted_frames_s", R(stats.frames / stats.seconds, 1));
        json.insert_or_assign("presents_s", R(stats.presents / stats.seconds, 1));
        if (stats.frames) {
          Json accelerated = Object();
          const double n = stats.frames;
          accelerated.insert_or_assign("ground_meshes", R(stats.groundMeshes / n, 2));
          accelerated.insert_or_assign("model_meshes", R(stats.modelMeshes / n, 2));
          accelerated.insert_or_assign("sprite_batches", R(stats.spriteBatches / n, 2));
          accelerated.insert_or_assign("sprites", R(stats.sprites / n, 2));
          json.insert_or_assign("accelerated_per_frame", std::move(accelerated));
        }
        Json cpu = Object();
        cpu.insert_or_assign("opaque_ms", R(stats.opaqueUs / 1000.0, 3));
        cpu.insert_or_assign("ground_ms", R(stats.groundUs / 1000.0, 3));
        cpu.insert_or_assign("alpha_ms", R(stats.alphaUs / 1000.0, 3));
        cpu.insert_or_assign("queue_ms", R(stats.queueUs / 1000.0, 3));
        cpu.insert_or_assign("present_ms", R(stats.presentUs / 1000.0, 3));
        json.insert_or_assign("cpu_ms_per_call", std::move(cpu));
        if (renderer.dx12) {
          const Dx12Stats& dx = renderer.dx12Stats;
          Json counters = Object();
          counters.insert_or_assign("frames", R(dx.frames, 1));
          counters.insert_or_assign("draws", R(dx.draws, 0));
          counters.insert_or_assign("pipelines", R(dx.pipelines, 0));
          counters.insert_or_assign("root_binds", R(dx.rootBinds, 0));
          counters.insert_or_assign("tables", R(dx.tables, 0));
          counters.insert_or_assign("tables_reused", R(dx.tablesReused, 0));
          counters.insert_or_assign("descriptor_copies", R(dx.descriptorCopies, 0));
          counters.insert_or_assign("constants", R(dx.constants, 0));
          counters.insert_or_assign("vertex_binds", R(dx.vertexBinds, 0));
          counters.insert_or_assign("barriers", R(dx.barriers, 0));
          counters.insert_or_assign("copies", R(dx.copies, 0));
          counters.insert_or_assign("executes", R(dx.executes, 3));
          counters.insert_or_assign("signals", R(dx.signals, 0));
          counters.insert_or_assign("gpu_ms", dx.gpuMs > 0 ? Json(R(dx.gpuMs, 3)) : Json::null());
          counters.insert_or_assign("render_thread_wait_ms", R(dx.waitMs, 3));
          counters.insert_or_assign("sorted_entries", R(dx.sortedEntries, 0));
          counters.insert_or_assign("sort_ms", R(dx.sortMs, 3));
          json.insert_or_assign("dx12_per_frame", std::move(counters));
        }
        if (renderer.dx12Telemetry) {
          const Dx12Telemetry& t = renderer.telemetry;
          Json tj = Object();
          tj.insert_or_assign("window_s", R(t.seconds, 3));
          tj.insert_or_assign("submitted_fps", R(t.submittedFps, 1));
          tj.insert_or_assign("completed_fps", R(t.completedFps, 1));
          tj.insert_or_assign("presented_fps", R(t.presentedFps, 1));
          tj.insert_or_assign("displayed_fps", t.displayedFps > 0 ? Json(R(t.displayedFps, 1)) : Json::null());
          tj.insert_or_assign("present_cpu_ms", R(t.presentCpuMs, 3));
          tj.insert_or_assign("fence_wait_ms", R(t.fenceWaitMs, 3));
          tj.insert_or_assign("signals_per_frame", R(t.signalsPerFrame, 2));
          tj.insert_or_assign("executes_per_frame", R(t.executesPerFrame, 2));
          tj.insert_or_assign("barrier_calls_per_frame", R(t.barrierCallsPerFrame, 2));
          tj.insert_or_assign("transitions_per_frame", R(t.transitionsPerFrame, 2));
          tj.insert_or_assign("frames_in_flight", t.framesInFlight);
          tj.insert_or_assign("offscreen", (t.flags & 1) != 0);
          tj.insert_or_assign("uncapped", (t.flags & 2) != 0);
          tj.insert_or_assign("tearing", (t.flags & 4) != 0);
          tj.insert_or_assign("early_submit", (t.flags & 8) != 0);
          tj.insert_or_assign("render_thread", (t.flags & 16) != 0);
          json.insert_or_assign("dx12_telemetry", std::move(tj));
        }
        // Schema 2 (appended; every key above is unchanged): RendererCore's granular counters, per submitted frame
        // unless named otherwise. Absent with a RendererCore older than 2.1.
        if (renderer.coreV2 && stats.frames) {
          const RendererFrameStatsV2& v2 = renderer.frameV2;
          const double n = stats.frames;
          const double builds = v2.buildFrames ? double(v2.buildFrames) : n;
          Json detail = Object();
          detail.insert_or_assign("schema", 2);
          static const char* const stageNames[RendererStageCount] = {"opaque", "ground", "auxiliary", "sorted", "alpha", "other"};
          Json stages = Object();
          double draws = 0, vertices = 0, triangles = 0;
          for (unsigned i = 0; i < RendererStageCount; ++i) {
            const RendererStageTotals& s = v2.stage[i];
            Json stage = Object();
            stage.insert_or_assign("draws", R(s.draws / n, 1));
            stage.insert_or_assign("vertices", R(s.vertices / n, 0));
            stage.insert_or_assign("triangles", R(s.triangles / n, 0));
            stage.insert_or_assign("cpu_ms", R(s.cpuUs / n / 1000.0, 3));
            stages.insert_or_assign(stageNames[i], std::move(stage));
            draws += double(s.draws);
            vertices += double(s.vertices);
            triangles += double(s.triangles);
          }
          detail.insert_or_assign("stages", std::move(stages));
          Json total = Object();
          total.insert_or_assign("draws", R(draws / n, 1));
          total.insert_or_assign("vertices", R(vertices / n, 0));
          total.insert_or_assign("triangles", R(triangles / n, 0));
          detail.insert_or_assign("total", std::move(total));
          static const char* const buildNames[RendererBuildCount] = {"ground", "model", "sprite", "ui", "capture", "snapshot"};
          Json build = Object();
          for (unsigned i = 0; i < RendererBuildCount; ++i) {
            Json item = Object();
            item.insert_or_assign("items", R(v2.build[i].items / builds, 1));
            item.insert_or_assign("cpu_ms", R(v2.build[i].cpuUs / builds / 1000.0, 3));
            build.insert_or_assign(buildNames[i], std::move(item));
          }
          detail.insert_or_assign("construction_per_game_frame", std::move(build));
          detail.insert_or_assign("game_frames_s", R(v2.buildFrames / stats.seconds, 1));
          detail.insert_or_assign("sorted_entries", R(v2.sortedEntries / n, 0));
          detail.insert_or_assign("sort_ms", R(v2.sortUs / n / 1000.0, 3));
          detail.insert_or_assign("allocations", R(v2.allocations / n, 2));
          detail.insert_or_assign("allocation_bytes", R(v2.allocationBytes / n, 0));
          detail.insert_or_assign("queue_draws", R(v2.queueDraws / n, 1));
          detail.insert_or_assign("queue_commands", R(v2.queueCommands / n, 1));
          detail.insert_or_assign("fence_waits", R(v2.fenceWaits / builds, 2));
          detail.insert_or_assign("fence_wait_ms", R(v2.fenceWaitUs / builds / 1000.0, 3));
          detail.insert_or_assign("uploads", R(v2.uploads / n, 2));
          detail.insert_or_assign("upload_bytes", R(v2.uploadBytes / n, 0));
          detail.insert_or_assign("queue_depth_max", v2.queueDepthMax);
          detail.insert_or_assign("textures_live", v2.texturesLive);
          detail.insert_or_assign("texture_mb", R(v2.textureBytes / 1048576.0, 1));
          if (v2.driverFrames) {
            const RendererDriverFrame& d = v2.driver;
            const double k = v2.driverFrames;
            Json driver = Object();
            driver.insert_or_assign("frames_s", R(k / stats.seconds, 1));
            driver.insert_or_assign("gpu_ms", d.gpuUs > 0 ? Json(R(d.gpuUs / k / 1000.0, 3)) : Json::null());
            driver.insert_or_assign("fence_waits", R(d.fenceWaits / k, 2));
            driver.insert_or_assign("fence_wait_ms", R(d.fenceWaitUs / k / 1000.0, 3));
            driver.insert_or_assign("uploads", R(d.uploads / k, 2));
            driver.insert_or_assign("upload_bytes", R(d.uploadBytes / k, 0));
            driver.insert_or_assign("memory_mb", d.memoryUsage ? Json(R(d.memoryUsage / 1048576.0, 1)) : Json::null());
            driver.insert_or_assign("budget_mb", d.memoryBudget ? Json(R(d.memoryBudget / 1048576.0, 1)) : Json::null());
            driver.insert_or_assign("queue_depth", d.queueDepth);
            detail.insert_or_assign("driver", std::move(driver));
          } else {
            detail.insert_or_assign("driver", Json::null());
          }
          json.insert_or_assign("v2", std::move(detail));
        }
        out.insert_or_assign("renderer", std::move(json));
      } else {
        out.insert_or_assign("renderer", Json::null());
      }
      out.insert_or_assign("sample_rate_hz", SampleRate());
      return out;
    }

    Json SetZones(const Json& parameters) {
      Now();
      const std::string detail = Text(parameters, "detail");
      if (detail != "basic" && detail != "fine") {
        throw std::invalid_argument("detail must be \"basic\" or \"fine\"");
      }
      g_fineZones.store(detail == "fine", std::memory_order_relaxed);
      Json out = Object();
      out.insert_or_assign("detail", detail);
      out.insert_or_assign("t_s", Seconds(__rdtsc()));
      return out;
    }

    Json TriggerSet(const Json& parameters) {
      Now();
      return SetTrigger(parameters.is_object() ? parameters : Object());
    }
    Json TriggerSlow(const Json& parameters) {
      Now();
      return SlowFrameTrigger(parameters.is_object() ? parameters : Object());
    }
    Json TriggerList(const Json&) {
      return ListTriggers();
    }
    Json TriggerClear(const Json& parameters) {
      return ClearTriggers(Text(parameters, "name"));
    }

    Json NowReport(const Json&) {
      Json out = Object();
      out.insert_or_assign("t_s", Seconds(Now()));
      return out;
    }

    Json SampleRateJson() {
      Json out = Object();
      const std::uint64_t until = SampleRateUntil();
      out.insert_or_assign("sample_rate_hz", SampleRate());
      out.insert_or_assign("configured_hz", ConfiguredSampleRate());
      out.insert_or_assign("until_s", until != 0 ? Json(Seconds(until)) : Json::null());
      out.insert_or_assign("achieved_hz_last_second", AchievedSampleRate());
      out.insert_or_assign("high_resolution_timer", HighResolutionTimer());
      out.insert_or_assign("sample_buffer_mb", R(SampleBytes() / (1024.0 * 1024.0), 1));
      return out;
    }

    Json SetRate(const Json& parameters) {
      Now();
      if (!parameters.is_object() || !parameters.contains("hz")) {
        throw std::invalid_argument("hz is required");
      }
      SetSampleRate(static_cast<int>(Number(parameters, "hz", 0, 0, MaxSampleRate)), Number(parameters, "seconds", 0, 0, 3600));
      Json out = SampleRateJson();
      out.insert_or_assign("t_s", Seconds(__rdtsc()));
      return out;
    }

    std::size_t CountSamples(const std::vector<std::uint32_t>& words) {
      std::size_t count = 0;
      for (std::size_t at = 0; at + SampleHeader <= words.size(); at += SampleHeader + words[at]) {
        ++count;
      }
      return count;
    }

    Json History(const Json& parameters) {
      static std::vector<SecondRecord> seconds;
      Now();
      g_seconds.Read(static_cast<std::uint32_t>(Number(parameters, "seconds", 120, 1, 4000)), seconds);
      Json out = Object();
      Json columns = Array();
      for (const char* column : {"t_s", "fps", "p50_ms", "p99_ms", "max_ms", "cpu_pct", "private_mb", "ping_ms", "rtt_ms", "in_bytes", "out_bytes",
                                 "low_1pct_s", "submitted_frames_s", "presents_s", "queue_ms", "present_ms"}) {
        columns.push_back(column);
      }
      out.insert_or_assign("columns", std::move(columns));
      Json rows = Array();
      for (const SecondRecord& second : seconds) {
        Json row = Array();
        row.push_back(R(Uptime(second.time), 1));
        row.push_back(R(second.fps, 1));
        row.push_back(R(second.p50));
        row.push_back(R(second.p99));
        row.push_back(R(second.worst));
        row.push_back(R(second.cpu, 1));
        row.push_back(R(second.privateMb, 0));
        row.push_back(second.ping < 0 ? Json::null() : Json(R(second.ping, 0)));
        row.push_back(second.rtt < 0 ? Json::null() : Json(R(second.rtt, 1)));
        row.push_back(second.bytesIn);
        row.push_back(second.bytesOut);
        row.push_back(R(second.low1, 1));
        const auto optional = [](float value, int digits) { return value < 0 ? Json::null() : Json(R(value, digits)); };
        row.push_back(optional(second.submitted, 1));
        row.push_back(optional(second.presented, 1));
        row.push_back(optional(second.queueMs, 3));
        row.push_back(optional(second.presentMs, 3));
        rows.push_back(std::move(row));
      }
      out.insert_or_assign("rows", std::move(rows));
      return out;
    }

    // Without from_s, the latest `count` frames. With it, the first `count` frames from from_s to to_s, and
    // next_from_s to ask for the rest.
    Json Frames(const Json& parameters) {
      std::vector<FrameRecord>& frames = SharedWindow().frames;
      const std::uint64_t now = Now();
      const std::uint32_t count = static_cast<std::uint32_t>(Number(parameters, "count", 600, 1, FrameCapacity - 1));
      const double messageMinimum = Number(parameters, "message_min_ms", 20, 0, 100000);
      Json out = Object();
      out.insert_or_assign("now_s", Seconds(now));
      if (parameters.is_object() && parameters.contains("from_s")) {
        const Span span = ReadSpan(parameters, 0, 0);
        ReadFrames(span.from, span.to, frames);
        out.insert_or_assign("from_s", Seconds(span.from));
        out.insert_or_assign("to_s", Seconds(span.to));
        if (frames.size() > count) {
          out.insert_or_assign("next_from_s", Seconds(frames[count].begin));
          frames.resize(count);
        } else {
          out.insert_or_assign("next_from_s", Json::null());
        }
      } else {
        g_recorder.frames.Read(count, frames);
      }
      bool used[ZoneCount] = {};
      for (const FrameRecord& frame : frames) {
        for (int zone = 0; zone < ZoneCount; ++zone) {
          used[zone] = used[zone] || frame.calls[zone] != 0;
        }
      }
      Json columns = Array();
      for (const char* column : {"t_s", "frame_ms", "work_ms", "actors"}) {
        columns.push_back(column);
      }
      for (int zone = 0; zone < ZoneCount; ++zone) {
        if (used[zone]) {
          columns.push_back(kZones[zone].name);
        }
      }
      columns.push_back("slowest_message");
      out.insert_or_assign("columns", std::move(columns));
      out.insert_or_assign("count", frames.size());
      Json rows = Array();
      for (const FrameRecord& frame : frames) {
        Json row = Array();
        row.push_back(Seconds(frame.begin));
        row.push_back(R(Period(frame), 3));
        row.push_back(R(frame.work / 1000.0, 3));
        row.push_back(frame.actors);
        for (int zone = 0; zone < ZoneCount; ++zone) {
          if (used[zone]) {
            row.push_back(R(frame.self[zone] / 1000.0, 3));
          }
        }
        row.push_back(frame.messageTime > 0 && Period(frame) >= messageMinimum ? SlowestMessage(frame) : Json::null());
        rows.push_back(std::move(row));
      }
      out.insert_or_assign("rows", std::move(rows));
      return out;
    }

    struct SampleView {
      std::uint64_t time;
      std::uint32_t count;
      const std::uint32_t* frames;  // innermost first
    };

    // Views of the samples CopySamples copied, oldest first.
    void ParseSamples(const std::vector<std::uint32_t>& words, std::vector<SampleView>& out) {
      out.clear();
      for (std::size_t at = 0; at + SampleHeader <= words.size();) {
        const std::uint32_t count = words[at];
        const std::uint64_t time = words[at + 2] | static_cast<std::uint64_t>(words[at + 3]) << 32;
        out.push_back({time, count, words.data() + at + SampleHeader});
        at += SampleHeader + count;
      }
    }

    // Callers' frames are return addresses: the byte before one is inside the call, so inside the caller.
    std::uint32_t FrameSymbol(const SampleView& sample, std::uint32_t index) {
      return Resolve(index == 0 ? sample.frames[0] : sample.frames[index] - 1);
    }

    bool IsGameCode(const std::string& name) {
      return name.find('!') == std::string::npos && name[0] != '[';
    }

    Json TopCounts(std::unordered_map<std::uint32_t, std::uint32_t>& counts, std::size_t limit) {
      std::vector<std::pair<std::uint32_t, std::uint32_t>> sorted(counts.begin(), counts.end());
      std::sort(sorted.begin(), sorted.end(), [](const auto& a, const auto& b) { return a.second > b.second; });
      Json out = Array();
      for (std::size_t index = 0; index < sorted.size() && index < limit; ++index) {
        Json item = Object();
        item.insert_or_assign("function", SymbolName(sorted[index].first));
        item.insert_or_assign("samples", sorted[index].second);
        out.push_back(std::move(item));
      }
      return out;
    }

    Json Hitches(const Json& parameters) {
      Window& window = SharedWindow();
      static std::vector<EventRecord> events;
      static std::vector<std::uint32_t> words;
      static std::vector<SampleView> samples;
      const double minimum = Number(parameters, "min_ms", 0, 0, 100000);
      const std::size_t limit = static_cast<std::size_t>(Number(parameters, "limit", 15, 1, 100));
      ReadWindow(ReadSpan(parameters, 60, 600), window);
      g_recorder.events.Read(1023, events);

      std::vector<float> periods;
      periods.reserve(window.frames.size());
      for (const FrameRecord& frame : window.frames) {
        periods.push_back(Period(frame));
      }
      std::sort(periods.begin(), periods.end());
      const double median = Percentile(periods, 50);
      // A frame that stands out from the usual one, whatever the frame rate.
      const double threshold = minimum > 0 ? minimum : std::max(2.5 * median, median + 4.0);

      std::vector<const FrameRecord*> slow;
      for (const FrameRecord& frame : window.frames) {
        if (Period(frame) >= threshold) {
          slow.push_back(&frame);
        }
      }
      const std::size_t found = slow.size();
      std::sort(slow.begin(), slow.end(), [](const FrameRecord* a, const FrameRecord* b) { return Period(*a) > Period(*b); });
      slow.resize(std::min(found, limit));

      Json out = Object();
      WriteSpan(out, window.range);
      out.insert_or_assign("window_s", R(window.span, 3));
      out.insert_or_assign("median_ms", R(median));
      out.insert_or_assign("threshold_ms", R(threshold));
      out.insert_or_assign("count", found);

      std::lock_guard<std::mutex> symbols(SymbolsMutex());
      if (!slow.empty()) {
        CopySamples(g_recorder.mainThread, window.range.from, window.range.to + TicksOf(1), words);
        ParseSamples(words, samples);
      } else {
        samples.clear();
      }

      Json hitches = Array();
      for (const FrameRecord* frame : slow) {
        const std::uint64_t end = frame->begin + TicksOf(frame->work / 1e6);
        Json hitch = Object();
        hitch.insert_or_assign("t_s", Seconds(frame->begin));
        hitch.insert_or_assign("frame_ms", R(Period(*frame)));
        hitch.insert_or_assign("work_ms", R(frame->work / 1000.0));
        hitch.insert_or_assign("between_frames_ms", R(frame->gap / 1000.0));
        hitch.insert_or_assign("actors", frame->actors);
        if (frame->messageTime > 0) {
          hitch.insert_or_assign("slowest_message", SlowestMessage(*frame));
        }

        int order[ZoneCount];
        for (int zone = 0; zone < ZoneCount; ++zone) {
          order[zone] = zone;
        }
        std::sort(order, order + ZoneCount, [&](int a, int b) { return frame->self[a] > frame->self[b]; });
        Json zones = Array();
        for (int index = 0; index < 6 && frame->self[order[index]] >= 100.0f; ++index) {
          Json zone = Object();
          zone.insert_or_assign("name", kZones[order[index]].name);
          zone.insert_or_assign("ms", R(frame->self[order[index]] / 1000.0));
          zone.insert_or_assign("calls", frame->calls[order[index]]);
          zones.push_back(std::move(zone));
        }
        hitch.insert_or_assign("zones", std::move(zones));

        Json causes = Array();
        for (const EventRecord& event : events) {
          if (event.kind == EventMapLoad || event.time < frame->begin || event.time > end) {
            continue;
          }
          Json cause = Object();
          if (event.kind == EventSlowLoad) {
            cause.insert_or_assign("kind", "resource load");
            cause.insert_or_assign("what", Utf8(event.text));
          } else {
            cause.insert_or_assign("kind", "packet handler");
            cause.insert_or_assign("what", PacketLabel(event.value));
          }
          cause.insert_or_assign("ms", R(event.duration / 1000.0));
          causes.push_back(std::move(cause));
        }
        hitch.insert_or_assign("slow_calls", std::move(causes));

        // What the main thread was seen doing during the frame: the function it was in, and the innermost function
        // of the exe on its stack.
        std::unordered_map<std::uint32_t, std::uint32_t> leaves, game;
        auto sample = std::lower_bound(samples.begin(), samples.end(), frame->begin, [](const SampleView& s, std::uint64_t time) { return s.time < time; });
        for (; sample != samples.end() && sample->time <= end; ++sample) {
          ++leaves[FrameSymbol(*sample, 0)];
          for (std::uint32_t index = 0; index < sample->count; ++index) {
            const std::uint32_t symbol = FrameSymbol(*sample, index);
            if (IsGameCode(SymbolName(symbol))) {
              ++game[symbol];
              break;
            }
          }
        }
        if (!leaves.empty()) {
          std::uint32_t seen = 0;
          for (const auto& leaf : leaves) {
            seen += leaf.second;
          }
          hitch.insert_or_assign("samples", seen);
          hitch.insert_or_assign("sampled_in", TopCounts(leaves, 3));
          hitch.insert_or_assign("sampled_game_code", TopCounts(game, 3));
        }
        hitches.push_back(std::move(hitch));
      }
      out.insert_or_assign("hitches", std::move(hitches));

      Json loads = Array();
      for (const EventRecord& event : events) {
        if (event.kind == EventMapLoad && event.time >= window.range.from && event.time <= window.range.to) {
          Json load = Object();
          load.insert_or_assign("t_s", Seconds(event.time));
          load.insert_or_assign("map", Utf8(event.text));
          load.insert_or_assign("ms", R(event.duration / 1000.0, 0));
          loads.push_back(std::move(load));
        }
      }
      out.insert_or_assign("map_loads", std::move(loads));
      return out;
    }

    DWORD ThreadOf(const Json& parameters) {
      return static_cast<DWORD>(Number(parameters, "thread", g_recorder.mainThread, 0, 4294967295.0));
    }

    // The samples a flame graph or a hotspot list is made of. Call with SymbolsMutex held.
    // sample_rate_hz is what was achieved: the samples over the time from the first to the end of the span.
    void ReadSamples(const Json& parameters, DWORD thread, std::vector<SampleView>& samples, Json& out) {
      static std::vector<std::uint32_t> words;
      const Span span = ReadSpan(parameters, 30, 600);
      CopySamples(thread, span.from, span.to, words);
      ParseSamples(words, samples);
      if (samples.empty() && SampleRate() == 0) {
        throw std::runtime_error("the flame graph is off: use GameControl's set_sample_rate action, perf_set_sample_rate or a positive SampleRate setting");
      }
      out.insert_or_assign("thread", thread);
      WriteSpan(out, span);
      const double covered = samples.empty() ? 0.0 : Microseconds((span.exact ? span.to : span.now) - std::max(span.from, samples.front().time)) / 1e6;
      out.insert_or_assign("window_s", R(covered, 3));
      out.insert_or_assign("samples", samples.size());
      out.insert_or_assign("sample_rate_hz", R(covered > 0 ? samples.size() / covered : 0.0, 0));
    }

    Json Hotspots(const Json& parameters) {
      static std::vector<SampleView> samples;
      const std::size_t limit = static_cast<std::size_t>(Number(parameters, "limit", 40, 1, 500));
      Json out = Object();
      std::lock_guard<std::mutex> symbols(SymbolsMutex());
      ReadSamples(parameters, ThreadOf(parameters), samples, out);

      struct Count {
        std::uint32_t self, total, stamp;
      };
      std::unordered_map<std::uint32_t, Count> counts;
      std::uint32_t stamp = 0;
      for (const SampleView& sample : samples) {
        ++stamp;
        for (std::uint32_t index = 0; index < sample.count; ++index) {
          Count& count = counts[FrameSymbol(sample, index)];
          count.self += index == 0;
          // Once per sample, however often the function is on the stack.
          if (count.stamp != stamp) {
            count.stamp = stamp;
            ++count.total;
          }
        }
      }
      std::vector<std::pair<std::uint32_t, Count>> sorted(counts.begin(), counts.end());
      std::sort(sorted.begin(), sorted.end(), [](const auto& a, const auto& b) {
        return a.second.self != b.second.self ? a.second.self > b.second.self : a.second.total > b.second.total;
      });
      const double all = samples.empty() ? 1.0 : static_cast<double>(samples.size());
      Json functions = Array();
      for (std::size_t index = 0; index < sorted.size() && index < limit; ++index) {
        Json function = Object();
        function.insert_or_assign("function", SymbolName(sorted[index].first));
        function.insert_or_assign("self_pct", R(100.0 * sorted[index].second.self / all));
        function.insert_or_assign("total_pct", R(100.0 * sorted[index].second.total / all));
        function.insert_or_assign("self_samples", sorted[index].second.self);
        function.insert_or_assign("total_samples", sorted[index].second.total);
        functions.push_back(std::move(function));
      }
      out.insert_or_assign("functions", std::move(functions));
      return out;
    }

    // The call tree of `samples` into out.root (and out.focus, out.focus_samples). Call with SymbolsMutex held.
    void FlameTree(const std::vector<SampleView>& samples, const Json& parameters, Json& out) {
      const double minimum = Number(parameters, "min_pct", 0.5, 0, 100);
      const int maxDepth = static_cast<int>(Number(parameters, "depth", 64, 1, 128));
      const std::string focusName = Text(parameters, "focus");
      struct Node {
        std::uint32_t symbol, total, self;
        std::vector<std::uint32_t> children;
      };
      std::vector<Node> nodes;
      std::unordered_map<std::uint64_t, std::uint32_t> edges;  // (parent, symbol) -> node
      const bool focused = !focusName.empty();
      const std::uint32_t focus = focused ? Intern(focusName) : 0;
      nodes.push_back({focused ? focus : Intern("all"), 0, 0, {}});
      for (const SampleView& sample : samples) {
        // Outermost frame first. With a focus, the stack starts below its outermost call of that function.
        std::uint32_t index = sample.count;
        if (focused) {
          while (index > 0 && FrameSymbol(sample, index - 1) != focus) {
            --index;
          }
          if (index == 0) {
            continue;
          }
          --index;
        }
        std::uint32_t node = 0;
        ++nodes[0].total;
        while (index > 0) {
          const std::uint32_t symbol = FrameSymbol(sample, --index);
          const auto [edge, added] = edges.try_emplace(static_cast<std::uint64_t>(node) << 32 | symbol, static_cast<std::uint32_t>(nodes.size()));
          if (added) {
            nodes.push_back({symbol, 0, 0, {}});
            nodes[node].children.push_back(edge->second);
          }
          node = edge->second;
          ++nodes[node].total;
        }
        ++nodes[node].self;
      }
      if (focused) {
        out.insert_or_assign("focus", focusName);
        out.insert_or_assign("focus_samples", nodes[0].total);
      }

      const double floor = nodes[0].total * minimum / 100.0;
      const auto build = [&](const auto& self, std::uint32_t index, int depth) -> Json {
        const Node& node = nodes[index];
        Json json = Object();
        json.insert_or_assign("name", SymbolName(node.symbol));
        json.insert_or_assign("samples", node.total);
        json.insert_or_assign("self", node.self);
        std::vector<std::uint32_t> children;
        for (const std::uint32_t child : node.children) {
          if (nodes[child].total >= floor && depth < maxDepth) {
            children.push_back(child);
          }
        }
        if (!children.empty()) {
          std::sort(children.begin(), children.end(), [&](std::uint32_t a, std::uint32_t b) { return nodes[a].total > nodes[b].total; });
          Json list = Array();
          for (const std::uint32_t child : children) {
            list.push_back(self(self, child, depth + 1));
          }
          json.insert_or_assign("children", std::move(list));
        }
        return json;
      };
      out.insert_or_assign("root", build(build, 0, 0));
    }

    Json FlameGraph(const Json& parameters) {
      static std::vector<SampleView> samples;
      Json out = Object();
      std::lock_guard<std::mutex> symbols(SymbolsMutex());
      ReadSamples(parameters, ThreadOf(parameters), samples, out);
      FlameTree(samples, parameters, out);
      return out;
    }

    // The top self functions and the heaviest call paths (outermost first, exe functions only, at most 8 deep from
    // the innermost) of `samples`. Call with SymbolsMutex held.
    void TopOf(const std::vector<SampleView>& samples, std::size_t limit, Json& out) {
      std::unordered_map<std::uint32_t, std::uint32_t> self;
      std::unordered_map<std::string, std::uint32_t> paths;
      std::string path;
      for (const SampleView& sample : samples) {
        ++self[FrameSymbol(sample, 0)];
        path.clear();
        int depth = 0;
        for (std::uint32_t index = 0; index < sample.count && depth < 8; ++index) {
          const std::string& name = SymbolName(FrameSymbol(sample, index));
          if (!IsGameCode(name) && depth == 0 && index + 1 < sample.count) {
            continue;  // start the path at the innermost exe function
          }
          path = depth == 0 ? name : name + " > " + path;
          ++depth;
        }
        ++paths[path];
      }
      out.insert_or_assign("top_self", TopCounts(self, limit));
      std::vector<std::pair<const std::string*, std::uint32_t>> sorted;
      for (const auto& entry : paths) {
        sorted.push_back({&entry.first, entry.second});
      }
      std::sort(sorted.begin(), sorted.end(), [](const auto& a, const auto& b) { return a.second > b.second; });
      Json list = Array();
      for (std::size_t index = 0; index < sorted.size() && index < limit; ++index) {
        Json item = Object();
        item.insert_or_assign("path", *sorted[index].first);
        item.insert_or_assign("samples", sorted[index].second);
        list.push_back(std::move(item));
      }
      out.insert_or_assign("top_paths", std::move(list));
    }

    Json ZonesOf(const FrameRecord& frame, int count) {
      int order[ZoneCount];
      for (int zone = 0; zone < ZoneCount; ++zone) {
        order[zone] = zone;
      }
      std::sort(order, order + ZoneCount, [&](int a, int b) { return frame.self[a] > frame.self[b]; });
      Json zones = Array();
      for (int index = 0; index < count && frame.self[order[index]] >= 50.0f; ++index) {
        Json zone = Object();
        zone.insert_or_assign("name", kZones[order[index]].name);
        zone.insert_or_assign("ms", R(frame.self[order[index]] / 1000.0, 3));
        zone.insert_or_assign("calls", frame.calls[order[index]]);
        zones.push_back(std::move(zone));
      }
      return zones;
    }

    // The samples of a kept capture taken during one of its frames.
    void FrameSamples(const CaptureCopy& capture, const FrameRecord& frame, std::vector<SampleView>& all, std::vector<SampleView>& out) {
      const std::uint64_t end = frame.begin + TicksOf(frame.work / 1e6);
      out.clear();
      for (const SampleView& sample : all) {
        if (sample.time >= frame.begin && sample.time <= end) {
          out.push_back(sample);
        }
      }
    }

    Json CaptureJson(const CaptureCopy& capture, std::size_t top, bool everyFrame) {
      static std::vector<SampleView> all, inFrame;
      ParseSamples(capture.samples, all);
      Json json = Object();
      json.insert_or_assign("id", capture.id);
      json.insert_or_assign("trigger", capture.trigger);
      json.insert_or_assign("when", capture.when);
      json.insert_or_assign("t_s", Seconds(capture.fired));
      Json matched = Array();
      for (const CaptureCopy::Matched& item : capture.matched) {
        Json entry = Object();
        entry.insert_or_assign("condition", item.condition);
        entry.insert_or_assign("value", R(item.value, 3));
        entry.insert_or_assign("true", item.matched);
        matched.push_back(std::move(entry));
      }
      json.insert_or_assign("matched", std::move(matched));
      json.insert_or_assign("samples", all.size());
      json.insert_or_assign("samples_complete", capture.samplesComplete);
      if (!capture.frames.empty()) {
        json.insert_or_assign("from_s", Seconds(capture.frames.front().begin));
        json.insert_or_assign("to_s", Seconds(capture.frames.back().begin + TicksOf(capture.frames.back().work / 1e6)));
      }
      Json frames = Array();
      for (std::size_t index = 0; index < capture.frames.size(); ++index) {
        const FrameRecord& frame = capture.frames[index];
        const bool fired = index == capture.firedIndex;
        Json item = Object();
        item.insert_or_assign("frame", static_cast<int>(index) - static_cast<int>(capture.firedIndex));
        item.insert_or_assign("t_s", Seconds(frame.begin));
        item.insert_or_assign("frame_ms", R(Period(frame), 3));
        item.insert_or_assign("work_ms", R(frame.work / 1000.0, 3));
        item.insert_or_assign("actors", frame.actors);
        item.insert_or_assign("zones", ZonesOf(frame, 6));
        if (frame.messageTime > 0) {
          item.insert_or_assign("slowest_message", SlowestMessage(frame));
        }
        FrameSamples(capture, frame, all, inFrame);
        item.insert_or_assign("samples", inFrame.size());
        if ((everyFrame || fired) && !inFrame.empty()) {
          TopOf(inFrame, top, item);
        }
        frames.push_back(std::move(item));
      }
      json.insert_or_assign("frames", std::move(frames));
      return json;
    }

    Json Captures(const Json& parameters) {
      static std::vector<CaptureCopy> captures;
      Now();
      const std::string trigger = Text(parameters, "trigger");
      const std::size_t limit = static_cast<std::size_t>(Number(parameters, "limit", 10, 1, 256));
      const std::size_t top = static_cast<std::size_t>(Number(parameters, "top", 5, 1, 50));
      const bool spanned = parameters.is_object() && parameters.contains("from_s");
      const Span span = ReadSpan(parameters, 3600, 1e9);
      CopyCaptures(trigger, 256, captures);
      std::vector<const CaptureCopy*> chosen;
      for (const CaptureCopy& capture : captures) {
        if (!spanned || (capture.fired >= span.from && capture.fired <= span.to)) {
          chosen.push_back(&capture);
        }
      }
      // Worst first: by the frame that matched.
      std::stable_sort(chosen.begin(), chosen.end(), [](const CaptureCopy* a, const CaptureCopy* b) {
        return Period(a->frames[a->firedIndex]) > Period(b->frames[b->firedIndex]);
      });
      Json out = Object();
      out.insert_or_assign("now_s", Seconds(span.now));
      out.insert_or_assign("count", chosen.size());
      Json list = Array();
      std::lock_guard<std::mutex> symbols(SymbolsMutex());
      for (std::size_t index = 0; index < chosen.size() && index < limit; ++index) {
        list.push_back(CaptureJson(*chosen[index], top, Text(parameters, "frames") == "all"));
      }
      out.insert_or_assign("captures", std::move(list));
      return out;
    }

    Json CaptureDetail(const Json& parameters) {
      static CaptureCopy capture;
      static std::vector<SampleView> all, chosen;
      Now();
      if (!parameters.is_object() || !parameters.contains("id")) {
        throw std::invalid_argument("id is required (from perf_captures)");
      }
      const std::uint32_t id = static_cast<std::uint32_t>(Number(parameters, "id", 0, 0, 4294967295.0));
      if (!CopyCapture(id, capture)) {
        throw std::invalid_argument("no capture " + std::to_string(id) + " is kept (perf_captures lists them)");
      }
      ParseSamples(capture.samples, all);
      Json out = Object();
      out.insert_or_assign("id", id);
      out.insert_or_assign("trigger", capture.trigger);
      if (parameters.contains("frame")) {
        const int offset = static_cast<int>(Number(parameters, "frame", 0, -MaxFramesAround, MaxFramesAround));
        const int index = static_cast<int>(capture.firedIndex) + offset;
        if (index < 0 || index >= static_cast<int>(capture.frames.size())) {
          throw std::invalid_argument("frame must be from " + std::to_string(-static_cast<int>(capture.firedIndex)) + " to " +
                                      std::to_string(static_cast<int>(capture.frames.size() - 1 - capture.firedIndex)));
        }
        const FrameRecord& frame = capture.frames[index];
        FrameSamples(capture, frame, all, chosen);
        out.insert_or_assign("frame", offset);
        out.insert_or_assign("t_s", Seconds(frame.begin));
        out.insert_or_assign("frame_ms", R(Period(frame), 3));
      } else {
        chosen = all;
      }
      out.insert_or_assign("samples", chosen.size());
      std::lock_guard<std::mutex> symbols(SymbolsMutex());
      FlameTree(chosen, parameters, out);
      return out;
    }

    Json ThreadList(const Json&) {
      Now();
      std::vector<ThreadRow> threads = Threads();
      std::sort(threads.begin(), threads.end(), [](const ThreadRow& a, const ThreadRow& b) { return a.cpu > b.cpu; });
      Json out = Object();
      out.insert_or_assign("main_thread", g_recorder.mainThread);
      Json list = Array();
      std::lock_guard<std::mutex> symbols(SymbolsMutex());
      for (const ThreadRow& thread : threads) {
        Json row = Object();
        row.insert_or_assign("id", thread.id);
        row.insert_or_assign("name", Utf8Name(thread.name));
        row.insert_or_assign("entry", thread.start ? SymbolName(Resolve(thread.start)) : std::string());
        row.insert_or_assign("cpu_pct", R(thread.cpu, 1));
        row.insert_or_assign("cpu_s", R(thread.cpuSeconds));
        row.insert_or_assign("priority", thread.priority);
        row.insert_or_assign("sampled", thread.sampled);
        list.push_back(std::move(row));
      }
      out.insert_or_assign("threads", std::move(list));
      return out;
    }

    // The class a vtable address belongs to: DbgHelp names it "UIShortCutWnd::`vftable'".
    std::string ClassName(std::uint32_t type) {
      if (type == NotAWindow) {
        return "(not a window)";
      }
      std::string name = SymbolName(Resolve(type));
      const std::size_t suffix = name.find("::`vftable'");
      if (suffix != std::string::npos) {
        name.resize(suffix);
      }
      return name;
    }

    Json Windows(const Json& parameters) {
      static std::vector<WindowStat> older, newer;
      std::vector<FrameRecord>& frames = SharedWindow().frames;
      const std::size_t limit = static_cast<std::size_t>(Number(parameters, "limit", 25, 1, 500));
      // The counters are copied once a second: the span is widened to the copies around it.
      const Span span = ReadSpan(parameters, 5, WindowHistorySeconds);
      std::uint64_t from = 0, to = 0;
      if (!WindowHistory(span.from, span.to, older, from, newer, to)) {
        throw std::runtime_error("the monitor is still starting, ask again in a moment");
      }
      ReadFrames(from, to - 1, frames);
      std::size_t count = 0;
      for (const FrameRecord& frame : frames) {
        count += frame.rendered;
      }

      Json out = Object();
      out.insert_or_assign("now_s", Seconds(span.now));
      out.insert_or_assign("from_s", Seconds(from));
      out.insert_or_assign("to_s", Seconds(to));
      out.insert_or_assign("window_s", R(Microseconds(to - from) / 1e6));
      out.insert_or_assign("frames", count);
      const double perFrame = count ? 1.0 / static_cast<double>(count) : 0.0;

      std::unordered_map<std::uint64_t, const WindowStat*> before;
      for (const WindowStat& stat : older) {
        before.emplace(static_cast<std::uint64_t>(stat.type) << 32 | stat.root, &stat);
      }
      struct Row {
        const WindowStat* stat;
        std::uint32_t updates, paints, uploads, creates;
        double updateMs, uploadMs, pixels;
      };
      std::vector<Row> rows;
      Row total = {};
      for (const WindowStat& stat : newer) {
        static const WindowStat none = {};
        const auto found = before.find(static_cast<std::uint64_t>(stat.type) << 32 | stat.root);
        const WindowStat& was = found != before.end() ? *found->second : none;
        Row row = {&stat, stat.updates - was.updates, stat.paints - was.paints, stat.uploads - was.uploads, stat.creates - was.creates,
                   Microseconds(stat.updateTicks - was.updateTicks) / 1000.0, Microseconds(stat.uploadTicks - was.uploadTicks) / 1000.0,
                   static_cast<double>(stat.pixels - was.pixels)};
        total.updates += row.updates;
        total.paints += row.paints;
        total.uploads += row.uploads;
        total.creates += row.creates;
        total.updateMs += row.updateMs;
        total.uploadMs += row.uploadMs;
        if (row.paints != 0 || row.uploads != 0) {
          rows.push_back(row);
        }
      }
      std::sort(rows.begin(), rows.end(), [](const Row& a, const Row& b) { return a.updateMs + a.uploadMs > b.updateMs + b.uploadMs; });

      const auto write = [&](Json& json, const Row& row) {
        json.insert_or_assign("ms", R((row.updateMs + row.uploadMs) * perFrame, 3));
        json.insert_or_assign("paints_per_frame", R(row.paints * perFrame));
        json.insert_or_assign("update_ms", R(row.updateMs * perFrame, 3));
        json.insert_or_assign("uploads_per_frame", R(row.uploads * perFrame));
        json.insert_or_assign("upload_ms", R(row.uploadMs * perFrame, 3));
        json.insert_or_assign("texture_creates_per_frame", R(row.creates * perFrame));
      };
      Json totals = Object();
      write(totals, total);
      totals.insert_or_assign("windows_updated_per_frame", R(total.updates * perFrame, 1));
      out.insert_or_assign("total", std::move(totals));

      Json list = Array();
      std::lock_guard<std::mutex> symbols(SymbolsMutex());
      for (std::size_t index = 0; index < rows.size() && index < limit; ++index) {
        const Row& row = rows[index];
        Json json = Object();
        json.insert_or_assign("window", ClassName(row.stat->type));
        if (row.stat->root != row.stat->type) {
          json.insert_or_assign("in", ClassName(row.stat->root));
        }
        json.insert_or_assign("id", row.stat->id);
        write(json, row);
        json.insert_or_assign("instances_per_frame", R(row.updates * perFrame, 1));
        if (row.uploads != 0) {
          json.insert_or_assign("kilopixels_per_upload", R(row.pixels / row.uploads / 1000.0, 1));
        }
        list.push_back(std::move(json));
      }
      out.insert_or_assign("windows", std::move(list));
      return out;
    }

    Json Network(const Json& parameters) {
      Window& window = SharedWindow();
      static std::vector<PingRecord> pings;
      const double seconds = Number(parameters, "seconds", 120, 1, 3600);
      const std::size_t limit = static_cast<std::size_t>(Number(parameters, "limit", 20, 1, 500));
      Json five = Object();
      five.insert_or_assign("seconds", 5);
      ReadWindow(ReadSpan(five, 5, 5), window);
      Json out = Object();
      out.insert_or_assign("now_s", Seconds(window.now));

      g_recorder.pings.Read(1023, pings);
      Json ping = Object();
      Json samples = Array();
      double sum = 0;
      std::uint32_t low = 0xFFFFFFFF, high = 0, count = 0;
      for (const PingRecord& record : pings) {
        if (Microseconds(window.now - record.time) > seconds * 1e6) {
          continue;
        }
        Json sample = Array();
        sample.push_back(R(Uptime(record.time), 1));
        sample.push_back(record.milliseconds);
        samples.push_back(std::move(sample));
        sum += record.milliseconds;
        low = std::min(low, record.milliseconds);
        high = std::max(high, record.milliseconds);
        ++count;
      }
      if (count) {
        ping.insert_or_assign("last_ms", pings.back().milliseconds);
        ping.insert_or_assign("avg_ms", R(sum / count, 1));
        ping.insert_or_assign("min_ms", low);
        ping.insert_or_assign("max_ms", high);
      }
      ping.insert_or_assign("samples", std::move(samples));
      out.insert_or_assign("ping", std::move(ping));

      const TcpStats tcp = Tcp();
      if (tcp.valid) {
        Json json = Object();
        json.insert_or_assign("rtt_ms", R(tcp.rtt, 1));
        json.insert_or_assign("min_rtt_ms", R(tcp.minRtt, 1));
        json.insert_or_assign("retransmitted_bytes", tcp.retransmittedBytes);
        json.insert_or_assign("timeouts", tcp.timeouts);
        out.insert_or_assign("tcp", std::move(json));
      } else {
        out.insert_or_assign("tcp", Json::null());
      }

      std::uint64_t bytesIn = 0, bytesOut = 0, packetsIn = 0, packetsOut = 0;
      for (const FrameRecord& frame : window.frames) {
        bytesIn += frame.bytesIn;
        bytesOut += frame.bytesOut;
        packetsIn += frame.packetsIn;
        packetsOut += frame.packetsOut;
      }
      const double span = window.span > 0 ? window.span : 1.0;
      Json rate = Object();
      rate.insert_or_assign("in_bytes_s", R(bytesIn / span, 0));
      rate.insert_or_assign("out_bytes_s", R(bytesOut / span, 0));
      rate.insert_or_assign("in_packets_s", R(packetsIn / span, 1));
      rate.insert_or_assign("out_packets_s", R(packetsOut / span, 1));
      out.insert_or_assign("rate", std::move(rate));

      const auto id = [](const PacketStat& stat) { return PacketLabel(stat.key - 1); };
      std::vector<PacketStat> received = CopyPackets(g_recorder.received);
      std::sort(received.begin(), received.end(), [](const PacketStat& a, const PacketStat& b) { return a.ticks > b.ticks; });
      Json receivedJson = Array();
      std::uint64_t totalCount = 0, totalBytes = 0;
      for (std::size_t index = 0; index < received.size(); ++index) {
        const PacketStat& stat = received[index];
        totalCount += stat.count;
        totalBytes += stat.bytes;
        if (index >= limit) {
          continue;
        }
        Json row = Object();
        row.insert_or_assign("id", id(stat));
        row.insert_or_assign("count", stat.count);
        row.insert_or_assign("bytes", stat.bytes);
        row.insert_or_assign("handling_ms", R(Microseconds(stat.ticks) / 1000.0));
        row.insert_or_assign("avg_us", R(Microseconds(stat.ticks) / std::max<std::uint32_t>(stat.count, 1), 1));
        row.insert_or_assign("max_us", R(Microseconds(stat.worst), 1));
        receivedJson.push_back(std::move(row));
      }
      Json receivedTotal = Object();
      receivedTotal.insert_or_assign("ids", received.size());
      receivedTotal.insert_or_assign("count", totalCount);
      receivedTotal.insert_or_assign("bytes", totalBytes);
      out.insert_or_assign("received_total", std::move(receivedTotal));
      out.insert_or_assign("received", std::move(receivedJson));

      std::vector<PacketStat> sent = CopyPackets(g_recorder.sent);
      std::sort(sent.begin(), sent.end(), [](const PacketStat& a, const PacketStat& b) { return a.count > b.count; });
      Json sentJson = Array();
      totalCount = totalBytes = 0;
      for (std::size_t index = 0; index < sent.size(); ++index) {
        const PacketStat& stat = sent[index];
        totalCount += stat.count;
        totalBytes += stat.bytes;
        if (index >= limit) {
          continue;
        }
        Json row = Object();
        row.insert_or_assign("id", id(stat));
        row.insert_or_assign("count", stat.count);
        row.insert_or_assign("bytes", stat.bytes);
        sentJson.push_back(std::move(row));
      }
      Json sentTotal = Object();
      sentTotal.insert_or_assign("ids", sent.size());
      sentTotal.insert_or_assign("count", totalCount);
      sentTotal.insert_or_assign("bytes", totalBytes);
      out.insert_or_assign("sent_total", std::move(sentTotal));
      out.insert_or_assign("sent", std::move(sentJson));
      return out;
    }
  }

  jsoncons::ojson Report(const std::string& name, const jsoncons::ojson& parameters) {
    // A capture waits on the server's thread, not under the reports' lock; the game and the sampler run on.
    if (name == "capture") {
      const double seconds = Number(parameters, "seconds", 1, 0.05, 30);
      const int hz = static_cast<int>(Number(parameters, "hz", MaxSampleRate, 1, MaxSampleRate));
      const std::uint64_t from = Now();
      SetSampleRate(hz, seconds);
      std::this_thread::sleep_for(std::chrono::microseconds(static_cast<long long>(seconds * 1e6)));
      const std::uint64_t to = __rdtsc();
      // The rate goes back by itself at the end; ask again so it is the setting even if the timer ran late.
      if (SampleRateUntil() != 0 && SampleRate() == hz) {
        SetSampleRate(ConfiguredSampleRate(), 0);
      }
      static std::mutex wordsMutex;
      std::lock_guard<std::mutex> lock(wordsMutex);
      static std::vector<std::uint32_t> words;
      CopySamples(g_recorder.mainThread, from, to, words);
      const std::size_t samples = CountSamples(words);
      Json out = Object();
      out.insert_or_assign("from_s", Seconds(from));
      out.insert_or_assign("to_s", Seconds(to));
      out.insert_or_assign("samples", samples);
      out.insert_or_assign("requested_hz", hz);
      out.insert_or_assign("sample_rate_hz", R(samples / std::max(Microseconds(to - from) / 1e6, 1e-3), 0));
      out.insert_or_assign("high_resolution_timer", HighResolutionTimer());
      return out;
    }
    // One answer at a time: the reports keep their working buffers between calls.
    static std::mutex mutex;
    std::lock_guard<std::mutex> lock(mutex);
    static const struct {
      const char* name;
      Json (*make)(const Json&);
    } reports[] = {
      {"summary", &Summary},   {"history", &History},       {"frames", &Frames},      {"hitches", &Hitches}, {"hotspots", &Hotspots},
      {"flamegraph", &FlameGraph}, {"threads", &ThreadList}, {"network", &Network}, {"windows", &Windows},
      {"now", &NowReport},     {"set_sample_rate", &SetRate}, {"set_zones", &SetZones},
      {"trigger_set", &TriggerSet}, {"trigger", &TriggerSlow}, {"trigger_list", &TriggerList}, {"trigger_clear", &TriggerClear},
      {"captures", &Captures}, {"capture_detail", &CaptureDetail},
    };
    for (const auto& report : reports) {
      if (name == report.name) {
        return report.make(parameters);
      }
    }
    throw std::invalid_argument("no report named " + name);
  }
}
