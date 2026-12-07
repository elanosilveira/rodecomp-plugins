// What the interface costs, window by window: how often each kind of window repaints, what updating it takes, and
// how often and for how long its surface is uploaded to a texture.
// A window is known by its class (its vtable address, which Symbols.h names) and the class of the top-level window it
// is in. The counters only grow; the monitor thread keeps a copy of them per second, so a report is the difference
// between two copies: rates over the last seconds, not totals since the game started.
#ifndef RAGEXE_PLUGIN_PERFMONITOR_WINDOWSTATS_H
#define RAGEXE_PLUGIN_PERFMONITOR_WINDOWSTATS_H

#include <cstdint>
#include <vector>

namespace perf {
  struct WindowStat {
    std::uint32_t type;         // the window's vtable address; 0: a free slot, NotAWindow: a surface no window owns
    std::uint32_t root;         // the vtable address of the top-level window it is in (its own when it is one)
    std::int32_t id;            // the last window id seen (WID_...; 0 for most child controls)
    std::uint32_t updates;      // calls of Update
    std::uint32_t paints;       // of which found the window invalidated, and so painted it
    std::uint32_t uploads;      // times its surface went to a texture
    std::uint32_t creates;      // of which had to create the texture first
    std::uint64_t updateTicks;  // in Update, without the windows inside it
    std::uint64_t uploadTicks;
    std::uint64_t pixels;       // uploaded
  };
  constexpr std::uint32_t NotAWindow = 1;

  // Main thread only. Between the two, the window's Update runs.
  void BeginWindowUpdate(std::uint32_t type, std::int32_t id, const void* surface, bool invalidated);
  void EndWindowUpdate();
  // Main thread only: `surface` was uploaded.
  void WindowUpload(const void* surface, std::uint64_t ticks, std::uint32_t pixels, bool created);

  // Monitor thread, once a second: keeps a copy of the counters as they are at `now`.
  void SnapshotWindows(std::uint64_t now);
  // The newest copy and the one about `seconds` older (the oldest kept, when there is none that old), with their
  // times. False while fewer than two copies exist.
  bool WindowHistory(int seconds, std::vector<WindowStat>& older, std::uint64_t& olderTime, std::vector<WindowStat>& newer,
                     std::uint64_t& newerTime);
  constexpr int WindowHistorySeconds = 30;
}

#endif
