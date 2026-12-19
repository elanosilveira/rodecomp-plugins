#include "RoPlugin.h"
#include "../../System/GameControl/ExtensionApi.h"
#include "Monitor.h"
#include "PerfMonitorApi.h"
#include "Report.h"

#include <iterator>
#include <stdexcept>
#include <string_view>
#include <utility>

namespace {
  using namespace perf;
  using Json = jsoncons::ojson;

  const char* Encode(const Json& value) {
    static std::string text;
    text.clear();
    value.dump(text);
    return text.c_str();
  }

  // Status is polled. Use the monitor's completed second, never a synchronous profile or symbol lookup.
  const char* Status(CGameMode&) {
    Json out(jsoncons::json_object_arg);
    out.insert_or_assign("dashboard_port", PerfMonitor_Port());
    out.insert_or_assign("main_thread", g_recorder.mainThread);
    out.insert_or_assign("samples", MainSamples());
    out.insert_or_assign("sample_rate_hz", SampleRate());
    out.insert_or_assign("configured_hz", ConfiguredSampleRate());
    out.insert_or_assign("achieved_hz_last_second", AchievedSampleRate());
    const auto until = SampleRateUntil();
    out.insert_or_assign("until_s", until ? Json(Uptime(until)) : Json::null());
    out.insert_or_assign("zone_detail", g_fineZones.load(std::memory_order_relaxed) ? "fine" : "basic");
    const auto head = g_seconds.Head();
    SecondRecord second;
    if (head && g_seconds.Get(head - 1, second)) {
      out.insert_or_assign("t_s", Uptime(second.time));
      out.insert_or_assign("fps", second.fps);
      out.insert_or_assign("p50_ms", second.p50);
      out.insert_or_assign("p99_ms", second.p99);
      out.insert_or_assign("max_ms", second.worst);
      out.insert_or_assign("cpu_pct", second.cpu);
      out.insert_or_assign("private_mb", second.privateMb);
      out.insert_or_assign("ping_ms", second.ping < 0 ? Json::null() : Json(second.ping));
      out.insert_or_assign("rtt_ms", second.rtt < 0 ? Json::null() : Json(second.rtt));
    }
    return Encode(out);
  }

  // History and frames use compact column/row arrays on the wire to the dashboard. Frame zone columns
  // depend on what was actually timed, so group them under one stable field for GameControl.
  Json Records(Json report, bool frames) {
    const Json& columns = report.at("columns");
    Json& rows = report.at("rows");
    for (Json& values : rows.array_range()) {
      Json row(jsoncons::json_object_arg), zones(jsoncons::json_object_arg);
      for (std::size_t i = 0; i < columns.size(); ++i) {
        Json& target = frames && i >= 4 && i + 1 < columns.size() ? zones : row;
        target.insert_or_assign(columns.at(i).as_string_view(), std::move(values.at(i)));
      }
      if (frames) row.insert_or_assign("zones_ms", std::move(zones));
      values = std::move(row);
    }
    return std::move(rows);
  }

  // One row per call path, not per symbol. IDs are assigned before filtering/paging, so repeated
  // functions (including recursion) remain distinguishable and the tree can be reconstructed.
  void AppendNode(Json& rows, Json& node, int parent, unsigned depth) {
    const int id = static_cast<int>(rows.size());
    Json row(jsoncons::json_object_arg);
    row.insert_or_assign("id", id);
    row.insert_or_assign("parent", parent < 0 ? Json::null() : Json(parent));
    row.insert_or_assign("depth", depth);
    row.insert_or_assign("name", std::move(node.at("name")));
    row.insert_or_assign("samples", std::move(node.at("samples")));
    row.insert_or_assign("self", std::move(node.at("self")));
    rows.push_back(std::move(row));
    if (node.contains("children")) {
      for (Json& child : node.at("children").array_range()) AppendNode(rows, child, id, depth + 1);
    }
  }

  Json Query(const char* name, Json args) {
    const std::string_view id(name);
    if (id == "frames" || id == "history") {
      if (args.contains("count") && args.at("count").as<std::uint64_t>() > 2000) throw std::invalid_argument("count must be at most 2000");
      return Records(Report(name, args), id == "frames");
    }
    if (id == "flamegraph" || id == "capture_detail") {
      Json report = Report(name, args);
      Json rows(jsoncons::json_array_arg);
      AppendNode(rows, report.at("root"), -1, 0);
      return rows;
    }
    if (id == "summary" || id == "network") {
      Json rows(jsoncons::json_array_arg);
      rows.push_back(Report(name, args));
      return rows;
    }
    if (id == "zones") return std::move(Report("summary", args).at("zones"));
    if (id == "triggers") return std::move(Report("trigger_list", args).at("triggers"));
    // Request the reports' full ranked lists; paging and sorting belong to GameControl.
    args.insert_or_assign("limit", 500);
    Json report = Report(name, args);
    return std::move(report.at(id == "hotspots" ? "functions" : name));
  }

  template <bool Dataset>
  const char* Invoke(CGameMode&, const char* id, const char* arguments, bool* success) {
    try {
      Json args = Json::parse(arguments);
      if (args.contains("hz") && args.at("hz").as<std::uint64_t>() > MaxSampleRate) throw std::invalid_argument("hz must be 0 to 4000");
      if (!Dataset && args.contains("seconds") && args.at("seconds").as<std::uint64_t>() > 3600) throw std::invalid_argument("seconds must be 0 to 3600");
      *success = true;
      // Never use the server's blocking capture on the game thread. set_sample_rate starts a timed
      // interval immediately and returns its bounds; the sampler restores the configured rate.
      return Encode(Dataset ? Query(id, std::move(args)) : Report(id, args));
    } catch (const std::exception& error) {
      static std::string message;
      message = error.what();
      *success = false;
      return message.c_str();
    }
  }

  constexpr gamecontrol::Parameter seconds{"seconds", "integer", "Look back this many seconds (1 to 600).", true};
  constexpr gamecontrol::Parameter thread{"thread", "integer", "Thread id from threads. Defaults to the main game thread.", true};
  constexpr gamecontrol::Parameter focus{"focus", "string", "Root the graph at this exact function name.", true};
  constexpr gamecontrol::Parameter depth{"depth", "integer", "Maximum depth, 1 to 128; default 64.", true};
  constexpr gamecontrol::Parameter minimum{"min_pct", "integer", "Hide branches below this percent of the root. Default 0.5%; 0 shows all.", true};
  constexpr const char* nodeFields = "id,parent,depth,name,samples,self";

  constexpr gamecontrol::Operation actions[] = {
    {"set_sample_rate", "Set the live sample rate without saving. Returns t_s and until_s immediately. Armed triggers can impose a higher floor.",
     {{"hz", "integer", "Main thread samples per second, 0 to 4000; 0 stops sampling."},
      {"seconds", "integer", "Restore the configured rate after 1 to 3600 seconds. Omit or use 0 for an indefinite override.", true}}, &Invoke<false>, nullptr},
    {"set_zones", "Choose timed functions for this session.", {{"detail", "string", "basic or fine (adds actor, effect and model timings)."}}, &Invoke<false>, nullptr},
    {"trigger_set", "Arm or replace a named capture condition. Query captures for matching frames and capture_detail for their flame graphs.",
     {{"name", "string", "Trigger name."}, {"when", "string", "Frame condition, e.g. frame_ms >= 20 and actors > 10, or zone_ms(\"Actors\") > 5."},
      {"before_frames", "integer", "Frames before the match (0 to 300, default 2).", true},
      {"after_frames", "integer", "Frames after the match (0 to 300, default 2).", true},
      {"cooldown_s", "integer", "Seconds to ignore further matches (0 to 3600).", true},
      {"max_fires", "integer", "Stop after this many captures. Default 0: unlimited.", true},
      {"hz", "integer", "Minimum sampling rate while armed (0 to 4000).", true}}, &Invoke<false>, nullptr},
    {"trigger_clear", "Disarm triggers without discarding captures.", {{"name", "string", "Omit to clear all triggers.", true}}, &Invoke<false>, nullptr},
  };

  constexpr gamecontrol::Operation datasets[] = {
    {"summary", "Live performance, scene, process, network and renderer statistics. Default 5 seconds.", {seconds}, &Invoke<true>,
     "now_s,from_s,to_s,window_s,mode,fps,updates_s,frame_ms,updates_low_s,work_ms,zones,measuring_cost,scene,process,network,renderer,sample_rate_hz"},
    {"zones", "Time per frame by function group, excluding children unless noted. Default 5 seconds.", {seconds}, &Invoke<true>,
     "name,function,in,ms,pct,with_children_ms,calls"},
    {"history", "One record per completed second, oldest first.", {{"seconds", "integer", "1 to 4000, default 120.", true}}, &Invoke<true>,
     "t_s,fps,p50_ms,p99_ms,max_ms,cpu_pct,private_mb,ping_ms,rtt_ms,in_bytes,out_bytes,low_1pct_s,submitted_frames_s,presents_s,queue_ms,present_ms"},
    {"frames", "Recent frames with exclusive zone times, oldest first.", {{"count", "integer", "1 to 2000 frames, default 600.", true}}, &Invoke<true>,
     "t_s,frame_ms,work_ms,actors,zones_ms,slowest_message"},
    {"hitches", "Worst 100 slow frames with causes and sampled functions. Default 60 seconds.",
     {seconds, {"min_ms", "integer", "Minimum duration in ms. Omit for a threshold based on the median.", true}}, &Invoke<true>,
     "t_s,frame_ms,work_ms,between_frames_ms,actors,slowest_message,zones,slow_calls,samples,sampled_in,sampled_game_code"},
    {"threads", "Current threads by CPU usage, as a percentage of one core.", {}, &Invoke<true>, "id,name,entry,cpu_pct,cpu_s,priority,sampled"},
    {"hotspots", "Top 500 functions by exclusive and inclusive samples. Default 30 seconds.", {seconds, thread}, &Invoke<true>,
     "function,self_pct,total_pct,self_samples,total_samples"},
    {"flamegraph", "Sampled call tree, default 30 seconds. Parent is the caller id; samples includes children, self excludes them.",
     {seconds, thread, focus, depth, minimum}, &Invoke<true>, nodeFields},
    {"windows", "Top 500 UI window classes by cost per rendered frame.", {{"seconds", "integer", "1 to 30, default 5.", true}}, &Invoke<true>,
     "window,in,id,ms,paints_per_frame,update_ms,uploads_per_frame,upload_ms,texture_creates_per_frame,instances_per_frame,kilopixels_per_upload"},
    {"network", "Ping history, TCP statistics, five-second rates and packet totals by type.",
     {{"seconds", "integer", "Ping history in seconds, 1 to 3600, default 120.", true}}, &Invoke<true>, "now_s,ping,tcp,rate,received_total,received,sent_total,sent"},
    {"triggers", "Frame capture conditions and fire counts.", {}, &Invoke<true>, "name,when,before_frames,after_frames,cooldown_s,max_fires,fires,hz"},
    {"captures", "Kept frame captures, worst first. Frame 0 is the match.", {{"trigger", "string", "Only captures for this trigger.", true}}, &Invoke<true>,
     "id,trigger,when,t_s,matched,samples,samples_complete,from_s,to_s,frames"},
    {"capture_detail", "Flame graph of a kept capture. Parent is the caller id; samples includes children, self excludes them.",
     {{"id", "integer", "Capture id from captures."}, {"frame", "signed", "Frame offset from match, or omit for the entire capture.", true}, focus, depth, minimum},
     &Invoke<true>, nodeFields},
  };

  constexpr gamecontrol::ExtensionV2 extension{actions, std::size(actions), datasets, std::size(datasets), &Status};
}

RO_PLUGIN_EXPORT const gamecontrol::ExtensionV2* GameControl_GetExtensionV2() {
  return &extension;
}
