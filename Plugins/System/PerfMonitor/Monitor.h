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
    std::uint32_t gdiObjects;
  };

  // Windows' own figures for the game connection (SIO_TCP_INFO).
  struct TcpStats {
    bool valid;
    float rtt, minRtt;  // milliseconds
    std::uint32_t retransmittedBytes, timeouts;
  };

  void StartMonitor(int samplesPerSecond);
  int SampleRate();
  // Names the calling thread and keeps it out of the samples (the plugin's own threads).
  void AdoptThread(const char* name);

  std::vector<ThreadRow> Threads();
  ProcessStats Process();
  TcpStats Tcp();
  // Every stack still kept, oldest first, as records of SampleHeader words {frame count, thread id, ticks low,
  // ticks high} followed by the frames' addresses, innermost first. Callers' frames are return addresses.
  void CopySamples(std::vector<std::uint32_t>& out);
  constexpr std::uint32_t SampleHeader = 4;
}

#endif
