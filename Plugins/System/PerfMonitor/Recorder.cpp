#include "Recorder.h"

#include <cstring>

namespace perf {
  const ZoneInfo kZones[ZoneCount] = {
    {"Window messages", "PumpApplicationMessages"},
    {"Packets", "CGameMode::ProcessIncomingPackets, CLoginMode::PollNetworkStatus"},
    {"Scheduler", "CTimeScheduler::Process"},
    {"Input", "CGameMode::ProcessInput"},
    {"Sound", "CSoundMgr::Update"},
    {"Effects", "EffectLists::Update"},
    {"Actors", "CWorld::OnProcess"},
    {"Camera", "CView::Update"},
    {"Scene", "CView::Render"},
    {"Minimap", "CGameMode::DrawMiniMap"},
    {"Interface", "UIWindowMgr::DrawWindows"},
    {"Render (other)", "from CMode::DrawFadeIn to CMode::TakeScreenshot, outside Draw and Present"},
    {"Draw", "CRendererDX9::Draw, CRendererDX7::Draw"},
    {"Present", "CRendererDX9::Present, CRendererDX7::Present"},
    {"Resource lookups", "ResourceMgr::Load"},
  };

  Clock g_clock;
  Recorder g_recorder;

  namespace {
    long long Counter() {
      LARGE_INTEGER value;
      QueryPerformanceCounter(&value);
      return value.QuadPart;
    }

    PacketStat& Slot(PacketStat* table, std::uint32_t id) {
      std::uint32_t index = (id * 2654435761u) >> 21;
      for (std::uint32_t probes = 0; probes < PacketSlots - 1; ++probes, index = (index + 1) & (PacketSlots - 1)) {
        PacketStat& stat = table[index];
        if (stat.key == id + 1) {
          return stat;
        }
        if (stat.key == 0) {
          stat.key = id + 1;
          return stat;
        }
      }
      return table[index];  // more distinct ids than slots: they share the last one
    }
  }

  void InitRecorder() {
    LARGE_INTEGER frequency;
    QueryPerformanceFrequency(&frequency);
    g_clock.counterFrequency = frequency.QuadPart;
    g_clock.startCounter = Counter();
    g_clock.startTicks = __rdtsc();
    g_recorder.mainThread = GetCurrentThreadId();
  }

  void Calibrate() {
    const long long counter = Counter() - g_clock.startCounter;
    const std::uint64_t ticks = __rdtsc() - g_clock.startTicks;
    if (counter > 0 && ticks > 0) {
      const double microseconds = static_cast<double>(counter) * 1e6 / static_cast<double>(g_clock.counterFrequency);
      g_clock.microsecondsPerTick.store(static_cast<float>(microseconds / static_cast<double>(static_cast<std::int64_t>(ticks))),
                                        std::memory_order_relaxed);
    }
  }

  bool BeginFrame() {
    Recorder& r = g_recorder;
    if (r.inFrame || !OnMainThread()) {
      return false;
    }
    std::memset(r.self, 0, sizeof(r.self));
    std::memset(r.total, 0, sizeof(r.total));
    std::memset(r.calls, 0, sizeof(r.calls));
    std::memset(r.nested, 0, sizeof(r.nested));
    r.depth = 0;
    r.flushOpen = false;
    r.rendered = false;
    r.primitives = r.packetsIn = r.bytesIn = r.packetsOut = r.bytesOut = 0;
    r.inFrame = true;
    r.frameBegin = __rdtsc();
    return true;
  }

  void EndFrame(const FrameCounters& counters) {
    Recorder& r = g_recorder;
    if (r.flushOpen) {
      while (r.depth > 0) {
        Leave();
      }
      r.flushOpen = false;
    }
    const std::uint64_t end = __rdtsc();
    if (UsPerTick() > 0) {
      FrameRecord& frame = r.frames.Next();
      frame.begin = r.frameBegin;
      frame.work = static_cast<float>(Microseconds(end - r.frameBegin));
      frame.gap = r.skipGap || r.previousEnd == 0 ? 0.0f : static_cast<float>(Microseconds(r.frameBegin - r.previousEnd));
      for (int zone = 0; zone < ZoneCount; ++zone) {
        frame.self[zone] = static_cast<float>(Microseconds(r.self[zone]));
        frame.total[zone] = static_cast<float>(Microseconds(r.total[zone]));
        frame.calls[zone] = static_cast<std::uint16_t>(std::min<std::uint32_t>(r.calls[zone], 0xFFFF));
      }
      frame.primitives = r.primitives;
      frame.actors = counters.actors;
      frame.objects = counters.objects;
      frame.items = counters.items;
      frame.skills = counters.skills;
      frame.packetsIn = r.packetsIn;
      frame.bytesIn = r.bytesIn;
      frame.packetsOut = r.packetsOut;
      frame.bytesOut = r.bytesOut;
      frame.mode = counters.mode;
      frame.rendered = r.rendered;
      r.frames.Publish();
    }
    r.previousEnd = end;
    r.skipGap = false;
    r.inFrame = false;
  }

  void OpenFlush(std::uint32_t primitives) {
    Recorder& r = g_recorder;
    if (!r.inFrame || r.flushOpen || r.depth != 0 || !OnMainThread()) {
      return;
    }
    r.primitives = primitives;
    r.rendered = true;
    r.flushOpen = true;
    Enter(ZoneFlush);
  }

  void CloseFlush() {
    Recorder& r = g_recorder;
    if (r.flushOpen && r.depth == 1 && OnMainThread()) {
      Leave();
      r.flushOpen = false;
    }
  }

  void AddEvent(EventKind kind, std::uint64_t start, std::uint64_t elapsed, std::uint32_t value, const char* text) {
    EventRecord& event = g_recorder.events.Next();
    event.time = start;
    event.duration = static_cast<float>(Microseconds(elapsed));
    event.value = value;
    event.kind = kind;
    strncpy_s(event.text, text ? text : "", _TRUNCATE);
    g_recorder.events.Publish();
  }

  void SlowLoad(std::uint64_t start, const char* name) {
    const std::uint64_t elapsed = __rdtsc() - start;
    // Outside a frame the game is loading a map: that is one EventMapLoad, not hundreds of these.
    if (g_recorder.inFrame && Microseconds(elapsed) >= SlowMicroseconds) {
      AddEvent(EventSlowLoad, start, elapsed, 0, name);
    }
  }

  void PacketBoundary() {
    Recorder& r = g_recorder;
    if (!r.packetOpen) {
      return;
    }
    r.packetOpen = false;
    const std::uint64_t elapsed = __rdtsc() - r.packetStart;
    PacketStat& stat = Slot(r.received, r.packetId);
    stat.ticks += elapsed;
    stat.worst = std::max(stat.worst, elapsed);
    if (r.inFrame && Microseconds(elapsed) >= SlowMicroseconds) {
      AddEvent(EventSlowPacket, r.packetStart, elapsed, r.packetId, "");
    }
  }

  void PacketRead(std::uint32_t id, std::uint32_t bytes, std::uintptr_t socket) {
    Recorder& r = g_recorder;
    PacketStat& stat = Slot(r.received, id);
    ++stat.count;
    stat.bytes += bytes;
    ++r.packetsIn;
    r.bytesIn += bytes;
    r.socket.store(socket, std::memory_order_relaxed);
    r.packetId = id;
    r.packetOpen = true;
    r.packetStart = __rdtsc();
  }

  void PacketSent(std::uint32_t id, std::uint32_t bytes, std::uintptr_t socket) {
    Recorder& r = g_recorder;
    PacketStat& stat = Slot(r.sent, id);
    ++stat.count;
    stat.bytes += bytes;
    ++r.packetsOut;
    r.bytesOut += bytes;
    r.socket.store(socket, std::memory_order_relaxed);
  }

  void AddPing(std::uint32_t milliseconds) {
    PingRecord& ping = g_recorder.pings.Next();
    ping.time = __rdtsc();
    ping.milliseconds = milliseconds;
    g_recorder.pings.Publish();
  }

  std::vector<PacketStat> CopyPackets(const PacketStat* table) {
    std::vector<PacketStat> first(table, table + PacketSlots);
    for (int attempt = 0; attempt < 4; ++attempt) {
      std::vector<PacketStat> second(table, table + PacketSlots);
      const bool same = std::memcmp(first.data(), second.data(), PacketSlots * sizeof(PacketStat)) == 0;
      first.swap(second);
      if (same) {
        break;
      }
    }
    first.erase(std::remove_if(first.begin(), first.end(), [](const PacketStat& stat) { return stat.key == 0; }), first.end());
    return first;
  }
}
