// The answers the server gives, as JSON: one function per question, shared by the dashboard (GET /api/<name>) and
// the MCP tools (perf_<name>). Times are milliseconds unless the field says otherwise; `t_s` and `now_s` are seconds
// since the client started, so answers of different questions line up.
#ifndef RAGEXE_PLUGIN_PERFMONITOR_REPORT_H
#define RAGEXE_PLUGIN_PERFMONITOR_REPORT_H

#include <jsoncons/json.hpp>

#include <string>

namespace perf {
  // `name`: summary, history, frames, hitches, hotspots, flamegraph, threads, network. `parameters` is an object;
  // numbers may come as text. Throws std::exception with a message for the caller.
  jsoncons::ojson Report(const std::string& name, const jsoncons::ojson& parameters);
}

#endif
