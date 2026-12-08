#include "Report.h"

#include "Monitor.h"
#include "PacketNames.h"
#include "Recorder.h"
#include "Symbols.h"
#include "WindowStats.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <mutex>
#include <stdexcept>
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
      return R(Uptime(ticks), 3);
    }

    // The frames of the last `seconds`, oldest first, and the time they span.
    struct Window {
      std::vector<FrameRecord> frames;
      std::uint64_t now;
      double span;  // seconds
    };

    void ReadWindow(double seconds, Window& window) {
      window.now = Now();
      const std::uint64_t cutoff = window.now - std::min(TicksOf(seconds), window.now - g_clock.startTicks);
      g_recorder.frames.Read(FrameCapacity - 1, window.frames);
      const auto first = std::find_if(window.frames.begin(), window.frames.end(), [&](const FrameRecord& frame) { return frame.begin >= cutoff; });
      window.frames.erase(window.frames.begin(), first);
      // Frames older than the ring holds are gone: the span is what is left, never more than was asked for.
      window.span = window.frames.empty() ? 0.0 : std::min(seconds, (Microseconds(window.now - window.frames.front().begin) + window.frames.front().gap) / 1e6);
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
      static Window window;
      const double seconds = Number(parameters, "seconds", 5, 1, 600);
      ReadWindow(seconds, window);
      const std::size_t count = window.frames.size();

      Json out = Object();
      out.insert_or_assign("now_s", Seconds(window.now));
      out.insert_or_assign("window_s", R(window.span));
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
      out.insert_or_assign("work_ms", R(work / frames / 1000.0, 3));

      // Every part of the average frame; the parts add up to frame_ms.avg.
      struct Part {
        std::string name, function;
        double ms, totalMs, calls;
      };
      std::vector<Part> parts;
      double accounted = 0;
      for (int zone = 0; zone < ZoneCount; ++zone) {
        accounted += self[zone];
        if (calls[zone] > 0) {
          parts.push_back({kZones[zone].name, kZones[zone].function, self[zone] / frames / 1000.0, total[zone] / frames / 1000.0, calls[zone] / frames});
        }
      }
      std::sort(parts.begin(), parts.end(), [](const Part& a, const Part& b) { return a.ms > b.ms; });
      if (count) {
        parts.push_back({"Other game code", "the rest of the mode's Update", std::max(0.0, work - accounted) / frames / 1000.0, 0, 0});
        parts.push_back({"Between frames", "the mode loop; CGameMode::Run sleeps 1 ms", gap / frames / 1000.0, 0, 0});
      }
      Json zones = Array();
      for (const Part& part : parts) {
        Json zone = Object();
        zone.insert_or_assign("name", part.name);
        zone.insert_or_assign("function", part.function);
        zone.insert_or_assign("ms", R(part.ms, 3));
        zone.insert_or_assign("pct", R(period > 0 ? 100.0 * part.ms / period : 0.0, 1));
        if (part.calls > 0) {
          zone.insert_or_assign("with_children_ms", R(part.totalMs, 3));
          zone.insert_or_assign("calls", R(part.calls, 1));
        }
        zones.push_back(std::move(zone));
      }
      out.insert_or_assign("zones", std::move(zones));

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
      out.insert_or_assign("sample_rate_hz", SampleRate());
      return out;
    }

    Json History(const Json& parameters) {
      static std::vector<SecondRecord> seconds;
      Now();
      g_seconds.Read(static_cast<std::uint32_t>(Number(parameters, "seconds", 120, 1, 4000)), seconds);
      Json out = Object();
      Json columns = Array();
      for (const char* column : {"t_s", "fps", "p50_ms", "p99_ms", "max_ms", "cpu_pct", "private_mb", "ping_ms", "rtt_ms", "in_bytes", "out_bytes"}) {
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
        rows.push_back(std::move(row));
      }
      out.insert_or_assign("rows", std::move(rows));
      return out;
    }

    Json Frames(const Json& parameters) {
      static std::vector<FrameRecord> frames;
      Now();
      g_recorder.frames.Read(static_cast<std::uint32_t>(Number(parameters, "count", 600, 1, 5000)), frames);
      bool used[ZoneCount] = {};
      for (const FrameRecord& frame : frames) {
        for (int zone = 0; zone < ZoneCount; ++zone) {
          used[zone] = used[zone] || frame.calls[zone] != 0;
        }
      }
      Json out = Object();
      Json columns = Array();
      for (const char* column : {"t_s", "frame_ms", "work_ms"}) {
        columns.push_back(column);
      }
      for (int zone = 0; zone < ZoneCount; ++zone) {
        if (used[zone]) {
          columns.push_back(kZones[zone].name);
        }
      }
      out.insert_or_assign("columns", std::move(columns));
      Json rows = Array();
      for (const FrameRecord& frame : frames) {
        Json row = Array();
        row.push_back(Seconds(frame.begin));
        row.push_back(R(Period(frame)));
        row.push_back(R(frame.work / 1000.0));
        for (int zone = 0; zone < ZoneCount; ++zone) {
          if (used[zone]) {
            row.push_back(R(frame.self[zone] / 1000.0, 3));
          }
        }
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

    // The samples of `thread` taken since `cutoff`, oldest first.
    void ParseSamples(const std::vector<std::uint32_t>& words, DWORD thread, std::uint64_t cutoff, std::vector<SampleView>& out) {
      out.clear();
      for (std::size_t at = 0; at + SampleHeader <= words.size();) {
        const std::uint32_t count = words[at];
        const std::uint64_t time = words[at + 2] | static_cast<std::uint64_t>(words[at + 3]) << 32;
        if (words[at + 1] == thread && time >= cutoff) {
          out.push_back({time, count, words.data() + at + SampleHeader});
        }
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
      static Window window;
      static std::vector<EventRecord> events;
      static std::vector<std::uint32_t> words;
      static std::vector<SampleView> samples;
      const double seconds = Number(parameters, "seconds", 60, 1, 600);
      const double minimum = Number(parameters, "min_ms", 0, 0, 100000);
      const std::size_t limit = static_cast<std::size_t>(Number(parameters, "limit", 15, 1, 100));
      ReadWindow(seconds, window);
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
      out.insert_or_assign("now_s", Seconds(window.now));
      out.insert_or_assign("window_s", R(window.span));
      out.insert_or_assign("median_ms", R(median));
      out.insert_or_assign("threshold_ms", R(threshold));
      out.insert_or_assign("count", found);

      std::lock_guard<std::mutex> symbols(SymbolsMutex());
      if (SampleRate() > 0 && !slow.empty()) {
        CopySamples(words);
        ParseSamples(words, g_recorder.mainThread, window.now - TicksOf(seconds + 1), samples);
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

        int order[ZoneCount];
        for (int zone = 0; zone < ZoneCount; ++zone) {
          order[zone] = zone;
        }
        std::sort(order, order + ZoneCount, [&](int a, int b) { return frame->self[a] > frame->self[b]; });
        Json zones = Array();
        for (int index = 0; index < 4 && frame->self[order[index]] >= 100.0f; ++index) {
          Json zone = Object();
          zone.insert_or_assign("name", kZones[order[index]].name);
          zone.insert_or_assign("ms", R(frame->self[order[index]] / 1000.0));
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
          hitch.insert_or_assign("sampled_in", TopCounts(leaves, 3));
          hitch.insert_or_assign("sampled_game_code", TopCounts(game, 3));
        }
        hitches.push_back(std::move(hitch));
      }
      out.insert_or_assign("hitches", std::move(hitches));

      Json loads = Array();
      for (const EventRecord& event : events) {
        if (event.kind == EventMapLoad && Microseconds(window.now - event.time) <= seconds * 1e6) {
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
    void ReadSamples(const Json& parameters, DWORD thread, std::vector<SampleView>& samples, Json& out) {
      static std::vector<std::uint32_t> words;
      if (SampleRate() == 0) {
        throw std::runtime_error("the flame graph is off: set PerfMonitor's SampleRate above 0 and restart the client");
      }
      const double seconds = Number(parameters, "seconds", 30, 1, 600);
      const std::uint64_t now = Now();
      CopySamples(words);
      ParseSamples(words, thread, now - std::min(TicksOf(seconds), now - g_clock.startTicks), samples);
      out.insert_or_assign("thread", thread);
      out.insert_or_assign("window_s", R(samples.empty() ? 0.0 : std::min(seconds, Microseconds(now - samples.front().time) / 1e6)));
      out.insert_or_assign("samples", samples.size());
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

    Json FlameGraph(const Json& parameters) {
      static std::vector<SampleView> samples;
      const double minimum = Number(parameters, "min_pct", 0.5, 0, 100);
      const int maxDepth = static_cast<int>(Number(parameters, "depth", 64, 1, 128));
      const std::string focusName = Text(parameters, "focus");
      Json out = Object();
      std::lock_guard<std::mutex> symbols(SymbolsMutex());
      ReadSamples(parameters, ThreadOf(parameters), samples, out);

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
        row.insert_or_assign("name", thread.name);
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
      static std::vector<FrameRecord> frames;
      const int seconds = static_cast<int>(Number(parameters, "seconds", 5, 1, WindowHistorySeconds));
      const std::size_t limit = static_cast<std::size_t>(Number(parameters, "limit", 25, 1, 500));
      Now();
      std::uint64_t from = 0, to = 0;
      if (!WindowHistory(seconds, older, from, newer, to)) {
        throw std::runtime_error("the monitor is still starting, ask again in a moment");
      }
      g_recorder.frames.Read(FrameCapacity - 1, frames);
      std::size_t count = 0;
      for (const FrameRecord& frame : frames) {
        count += frame.begin >= from && frame.begin < to && frame.rendered;
      }

      Json out = Object();
      out.insert_or_assign("now_s", Seconds(to));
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
      static Window window;
      static std::vector<PingRecord> pings;
      const double seconds = Number(parameters, "seconds", 120, 1, 3600);
      const std::size_t limit = static_cast<std::size_t>(Number(parameters, "limit", 20, 1, 500));
      ReadWindow(5, window);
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
    // One answer at a time: the reports keep their working buffers between calls.
    static std::mutex mutex;
    std::lock_guard<std::mutex> lock(mutex);
    static const struct {
      const char* name;
      Json (*make)(const Json&);
    } reports[] = {
      {"summary", &Summary},   {"history", &History},       {"frames", &Frames},      {"hitches", &Hitches}, {"hotspots", &Hotspots},
      {"flamegraph", &FlameGraph}, {"threads", &ThreadList}, {"network", &Network}, {"windows", &Windows},
    };
    for (const auto& report : reports) {
      if (name == report.name) {
        return report.make(parameters);
      }
    }
    throw std::invalid_argument("no report named " + name);
  }
}
