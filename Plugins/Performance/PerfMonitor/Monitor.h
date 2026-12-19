// The monitor thread: once a second it measures the clock, the process, its threads and the game connection, and
// closes a SecondRecord; SampleRate times a second it records where the busy threads are (their call stacks).
#ifndef RAGEXE_PLUGIN_PERFMONITOR_MONITOR_H
#define RAGEXE_PLUGIN_PERFMONITOR_MONITOR_H

#include "Recorder.h"

#include <string>

namespace perf {
  // One second of the run; a negative ping or rtt means "none".
  struct SecondRecord {
    std::uint64_t time;
    float fps, p50, p99, worst;  // frame times in milliseconds
    float low1;                  // 1% low: updates a second at the 99th-percentile frame time
    float submitted, presented;  // the plugin renderer's frames handed to it and presents a second; -1 without one
    float queueMs, presentMs;    // its CPU time per frame queueing and presenting; -1 without one
    float cpu;                   // percent of one core, all threads
    float privateMb;
    float ping, rtt;             // milliseconds
    std::uint32_t bytesIn, bytesOut;
  };
  extern Ring<SecondRecord, 4096> g_seconds;

  struct ThreadRow {
    DWORD id;
    std::string name;     // empty when the thread never got one
    std::uint32_t start;  // its start address
    float cpu;            // percent of one core over the last second
    double cpuSeconds;
    int priority;
    bool sampled;
  };

  struct ProcessStats {
    float cpu;
    float monitorCpu;     // of which this plugin's own threads
    float privateMb;
    float freeAddressMb;  // address space left to this 32-bit process
    float totalAddressMb; // address space this process can use (2 GB, or 4 GB when large-address-aware)
    std::uint32_t gdiObjects;
  };

  // Windows' own figures for the game connection (SIO_TCP_INFO).
  struct TcpStats {
    bool valid;
    float rtt, minRtt;  // milliseconds
    std::uint32_t retransmittedBytes, timeouts;
  };

  constexpr int MaxSampleRate = 4000;

  void StartMonitor(int samplesPerSecond);
  // The rate the main thread is sampled at now: the setting, or what SetSampleRate asked for.
  int SampleRate();
  // The SampleRate setting, or what the GameControl panel chose since.
  int ConfiguredSampleRate();
  // Makes `hz` the rate the sampler runs at, and returns to after a SetSampleRate with seconds. A rate asked for a
  // while keeps running until its end. Any thread.
  void SetConfiguredSampleRate(int hz);
  // Main-thread samples recorded since startup, including those no longer in the ring.
  std::uint64_t MainSamples();
  // Main-thread samples taken over the last whole second.
  int AchievedSampleRate();
  // Whether the sampler waits on a high-resolution timer; without one it can't go much above the system tick (64 Hz
  // unless something raised it).
  bool HighResolutionTimer();
  // Samples the main thread `hz` times a second (0 stops) from now on; after `seconds` (> 0), back to the setting.
  // The monitor thread applies it at once. Any thread.
  void SetSampleRate(int hz, double seconds);
  // The tick at which the rate returns to the setting; 0 when it is the setting.
  std::uint64_t SampleRateUntil();
  // A rate the sampler never goes below, whatever SetSampleRate asked (armed triggers); 0 for none.
  void SetSampleRateFloor(int hz);
  // Names the calling thread and keeps it out of the samples (the plugin's own threads).
  void AdoptThread(const char* name);

  std::vector<ThreadRow> Threads();
  ProcessStats Process();
  TcpStats Tcp();
  // The stacks of `thread` still kept that were taken in the ticks `from` .. `to`, oldest first, as records of
  // SampleHeader words {frame count, thread id, ticks low, ticks high} followed by the frames' addresses, innermost
  // first. Callers' frames are return addresses.
  void CopySamples(DWORD thread, std::uint64_t from, std::uint64_t to, std::vector<std::uint32_t>& out);
  // The same into `out`, whole records only, at most `capacity` words; returns the words written. `truncated` is set
  // when some did not fit.
  std::size_t CopySamples(DWORD thread, std::uint64_t from, std::uint64_t to, std::uint32_t* out, std::size_t capacity, bool& truncated);
  // The tick of the oldest sample still kept (any thread); ~0 when none.
  std::uint64_t OldestSample();
  // Words kept per generation now (grows with the rate) and the bytes reserved for both.
  std::size_t SampleBytes();
  constexpr std::uint32_t SampleHeader = 4;
}

#endif
