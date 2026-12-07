// The local server: the dashboard page, the reports as JSON, and the same reports as MCP tools.
//   GET  /                 the dashboard
//   GET  /api/<report>?k=v a report (Report.h) as JSON
//   POST /mcp              Model Context Protocol, Streamable HTTP transport: JSON-RPC in, JSON out
// It listens on 127.0.0.1 only and answers only requests addressed to this computer by name (Host) and, from a
// browser, made by its own page (Origin), so no web site can read it.
#ifndef RAGEXE_PLUGIN_PERFMONITOR_SERVER_H
#define RAGEXE_PLUGIN_PERFMONITOR_SERVER_H

struct RoHostApi;

namespace perf {
  // Listens on the first free port of `port` .. `port + 9` and logs the address; false (logged) when none is free.
  bool StartServer(int port, const RoHostApi* host, const char* plugin, const char* version);
}

#endif
