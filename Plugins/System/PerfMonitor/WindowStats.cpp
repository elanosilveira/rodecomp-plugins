#include "WindowStats.h"

#include "Recorder.h"

#include <cstring>
#include <unordered_map>

namespace perf {
  namespace {
    constexpr std::uint32_t Slots = 1024;
    constexpr int MaxNesting = 64;

    // Written by the main thread only; a reader copies it until two copies agree (as the packet tables).
    WindowStat g_stats[Slots];

    struct Open {
      WindowStat* stat;
      std::uint64_t start;
      std::uint64_t children;
    };
    Open g_stack[MaxNesting];
    int g_depth;     // Updates running, one inside the other
    std::uint32_t g_root;

    // Which window a surface belongs to, learnt as the windows update: every visible window does, each frame.
    std::unordered_map<const void*, WindowStat*> g_owners;

    WindowStat& Slot(std::uint32_t type, std::uint32_t root) {
      std::uint32_t index = ((type ^ (root * 31u)) * 2654435761u) >> 22;
      for (std::uint32_t probes = 0; probes < Slots - 1; ++probes, index = (index + 1) & (Slots - 1)) {
        WindowStat& stat = g_stats[index];
        if (stat.type == type && stat.root == root) {
          return stat;
        }
        if (stat.type == 0) {
          stat.root = root;
          stat.type = type;
          return stat;
        }
      }
      return g_stats[index];  // more kinds of window than slots: they share the last one
    }

    constexpr int Kept = WindowHistorySeconds + 1;
    struct Snapshot {
      std::uint64_t time;
      std::vector<WindowStat> stats;
    };
    SRWLOCK g_lock = SRWLOCK_INIT;
    Snapshot g_snapshots[Kept];
    std::uint32_t g_taken;  // snapshot i is g_snapshots[i % Kept], valid while g_taken - i <= Kept
  }

  void BeginWindowUpdate(std::uint32_t type, std::int32_t id, const void* surface, bool invalidated) {
    if (g_depth == 0) {
      g_root = type;
    }
    const int depth = g_depth++;
    if (depth >= MaxNesting) {
      return;
    }
    WindowStat& stat = Slot(type, g_root);
    stat.id = id;
    ++stat.updates;
    if (invalidated) {
      ++stat.paints;
    }
    if (surface != nullptr) {
      // A freed surface's address can come back as another window's: bounded, and each update corrects its own.
      if (g_owners.size() > 8192) {
        g_owners.clear();
      }
      g_owners[surface] = &stat;
    }
    Open& open = g_stack[depth];
    open.stat = &stat;
    open.children = 0;
    open.start = __rdtsc();
  }

  void EndWindowUpdate() {
    const std::uint64_t now = __rdtsc();
    const int depth = --g_depth;
    if (depth >= MaxNesting) {
      return;
    }
    const Open& open = g_stack[depth];
    const std::uint64_t elapsed = now - open.start;
    open.stat->updateTicks += elapsed - open.children;
    if (depth > 0) {
      g_stack[depth - 1].children += elapsed;
    }
  }

  void WindowUpload(const void* surface, std::uint64_t ticks, std::uint32_t pixels, bool created) {
    const auto owner = g_owners.find(surface);
    WindowStat& stat = owner != g_owners.end() ? *owner->second : Slot(NotAWindow, NotAWindow);
    ++stat.uploads;
    if (created) {
      ++stat.creates;
    }
    stat.uploadTicks += ticks;
    stat.pixels += pixels;
    // The upload runs inside the window manager's drawing, after the updates: not inside an Update's own time.
  }

  void SnapshotWindows(std::uint64_t now) {
    std::vector<WindowStat> copy(g_stats, g_stats + Slots);
    for (int attempt = 0; attempt < 4; ++attempt) {
      std::vector<WindowStat> again(g_stats, g_stats + Slots);
      const bool same = std::memcmp(copy.data(), again.data(), Slots * sizeof(WindowStat)) == 0;
      copy.swap(again);
      if (same) {
        break;
      }
    }
    copy.erase(std::remove_if(copy.begin(), copy.end(), [](const WindowStat& stat) { return stat.type == 0; }), copy.end());
    AcquireSRWLockExclusive(&g_lock);
    Snapshot& snapshot = g_snapshots[g_taken % Kept];
    snapshot.time = now;
    snapshot.stats.swap(copy);
    ++g_taken;
    ReleaseSRWLockExclusive(&g_lock);
  }

  bool WindowHistory(int seconds, std::vector<WindowStat>& older, std::uint64_t& olderTime, std::vector<WindowStat>& newer,
                     std::uint64_t& newerTime) {
    bool found = false;
    AcquireSRWLockShared(&g_lock);
    if (g_taken >= 2) {
      const std::uint32_t back = std::min<std::uint32_t>({static_cast<std::uint32_t>(std::max(seconds, 1)), g_taken - 1, Kept - 1});
      const Snapshot& last = g_snapshots[(g_taken - 1) % Kept];
      const Snapshot& first = g_snapshots[(g_taken - 1 - back) % Kept];
      newer = last.stats;
      newerTime = last.time;
      older = first.stats;
      olderTime = first.time;
      found = true;
    }
    ReleaseSRWLockShared(&g_lock);
    return found;
  }
}
