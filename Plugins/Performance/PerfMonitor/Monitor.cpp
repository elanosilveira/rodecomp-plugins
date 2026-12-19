#include "Monitor.h"

#include "Renderer.h"
#include "Trigger.h"
#include "WindowStats.h"

#include <ws2tcpip.h>
#include <mstcpip.h>
#include <psapi.h>

#include <cstring>

namespace perf {
  Ring<SecondRecord, 4096> g_seconds;

  namespace {
    constexpr int MaxFrames = 96;
    constexpr int MaxSampled = 8;
    // Two generations of samples: the full one is kept while the other fills, so between one and two of them are
    // always there. A generation holds at least 30 s of the main thread at the rate in use (about 40 words a sample
    // on a usual stack, other threads included): 1 Mi words (4 MB, a few minutes at 250 Hz) up to 5 Mi words (20 MB)
    // at 4000 Hz. It grows when the rate goes up and keeps its size after.
    constexpr std::size_t MinGenerationWords = 1u << 20;
    constexpr std::size_t WordsPerSecondPerHz = 30 * 44;
    std::size_t g_generationWords = MinGenerationWords;

    struct Thread {
      DWORD id;
      HANDLE handle;
      const NT_TIB* tib;  // its stack bounds; nullptr when unknown, and the thread is then not sampled
      std::uint32_t start;
      std::uint64_t cycles;
      float cpu;
      int priority;
      bool own;
      bool seen;
      char name[64];
    };

    struct Range {
      std::uintptr_t begin, end;
    };

    struct Named {
      DWORD id;
      char name[64];
    };

    SRWLOCK g_lock = SRWLOCK_INIT;  // what the server threads read: g_threads, g_samples, g_process, g_tcp
    std::vector<Thread> g_threads;
    std::vector<std::uint32_t> g_samples[2];
    int g_generation;
    std::uint64_t g_mainSamples;
    ProcessStats g_process;
    TcpStats g_tcp;

    std::vector<Range> g_code;  // the loaded modules, sorted; the monitor thread's own
    std::atomic<int> g_configuredRate;  // the setting, or what the GameControl panel chose since
    std::atomic<int> g_rate;
    std::atomic<std::uint64_t> g_rateUntil;  // ticks; 0: the setting is in use
    std::atomic<int> g_rateFloor;
    std::atomic<int> g_achieved;
    bool g_highResolution;
    HANDLE g_wake;  // set when the rate changes, so the monitor thread stops waiting at the old one

    SRWLOCK g_namesLock = SRWLOCK_INIT;
    Named g_names[128];
    unsigned g_nameCount;
    std::atomic<DWORD> g_own[8];

    using QueryThread = LONG(NTAPI*)(HANDLE, ULONG, void*, ULONG, ULONG*);
    using NextThread = LONG(NTAPI*)(HANDLE, HANDLE, ACCESS_MASK, ULONG, ULONG, HANDLE*);
    using ThreadDescription = HRESULT(WINAPI*)(HANDLE, PWSTR*);
    QueryThread g_queryThread;
    NextThread g_nextThread;
    ThreadDescription g_threadDescription;

    void SetName(DWORD id, const char* name) {
      AcquireSRWLockExclusive(&g_namesLock);
      unsigned index = 0;
      while (index < g_nameCount && g_names[index].id != id) {
        ++index;
      }
      if (index == g_nameCount && g_nameCount < std::size(g_names)) {
        ++g_nameCount;
      }
      if (index < g_nameCount) {
        g_names[index].id = id;
        strncpy_s(g_names[index].name, name, _TRUNCATE);
      }
      ReleaseSRWLockExclusive(&g_namesLock);
    }

    bool GetName(DWORD id, char (&name)[64]) {
      bool found = false;
      AcquireSRWLockShared(&g_namesLock);
      for (unsigned index = 0; index < g_nameCount && !found; ++index) {
        if (g_names[index].id == id) {
          std::memcpy(name, g_names[index].name, sizeof(name));
          found = true;
        }
      }
      ReleaseSRWLockShared(&g_namesLock);
      return found;
    }

    // The debugger's thread-naming exception, which the game raises for its own threads (NThread::Start): the name
    // is read on its way to the game's handler, which swallows it as before.
    LONG CALLBACK ThreadNameHandler(EXCEPTION_POINTERS* info) {
      const EXCEPTION_RECORD* record = info->ExceptionRecord;
      if (record->ExceptionCode == 0x406D1388 && record->NumberParameters >= 3 && record->ExceptionInformation[0] == 0x1000) {
        char name[64] = {};
        __try {
          strncpy_s(name, reinterpret_cast<const char*>(record->ExceptionInformation[1]), _TRUNCATE);
        } __except (EXCEPTION_EXECUTE_HANDLER) {
          name[0] = '\0';
        }
        const DWORD id = static_cast<DWORD>(record->ExceptionInformation[2]);
        if (name[0] != '\0') {
          SetName(id == static_cast<DWORD>(-1) ? GetCurrentThreadId() : id, name);
        }
      }
      return EXCEPTION_CONTINUE_SEARCH;
    }

    bool IsOwn(DWORD id) {
      for (const std::atomic<DWORD>& own : g_own) {
        if (own.load(std::memory_order_relaxed) == id) {
          return true;
        }
      }
      return false;
    }

    bool InCode(std::uintptr_t address) {
      std::size_t low = 0, high = g_code.size();
      while (low < high) {
        const std::size_t middle = (low + high) / 2;
        if (g_code[middle].begin <= address) {
          low = middle + 1;
        } else {
          high = middle;
        }
      }
      return low > 0 && address < g_code[low - 1].end;
    }

    const std::uintptr_t* Slots(std::uintptr_t address) {
      return reinterpret_cast<const std::uintptr_t*>(address);
    }

    // Whether `address` can be a return address: in a module, right after a call instruction (E8 rel32, or one of
    // the FF /2 forms). Stacks hold many other pointers into code (function pointers, stale slots).
    bool AfterCall(std::uintptr_t address) {
      if (!InCode(address) || !InCode(address - 7)) {
        return false;
      }
      const std::uint8_t* code = reinterpret_cast<const std::uint8_t*>(address);
      const auto indirect = [code](int size) { return code[-size] == 0xFF && (code[1 - size] & 0x38) == 0x10; };
      return code[-5] == 0xE8 || indirect(2) || indirect(3) || indirect(6) || indirect(7);
    }

    // The lowest stack slot at or above `from` that looks like a frame: a saved frame pointer further up the stack,
    // followed by a return address. Used where the frame-pointer chain is broken (a function built without one,
    // mostly in drivers and codecs); a slot left by an earlier call can pass, so frames found this way are a guess.
    std::uintptr_t FindFrame(std::uintptr_t from, std::uintptr_t high) {
      from = (from + 3) & ~static_cast<std::uintptr_t>(3);
      for (int slot = 0; slot < 256 && from + 8 <= high; ++slot, from += 4) {
        const std::uintptr_t saved = Slots(from)[0];
        if (saved > from && saved + 8 <= high && (saved & 3) == 0 && AfterCall(Slots(from)[1])) {
          return from;
        }
      }
      return 0;
    }

    // The stack of a thread, innermost first: where it is, then the return address of each frame. The exe keeps
    // frame pointers (/Oy-), so the chain is walked directly. Nothing here may allocate or take a lock: the
    // suspended thread may hold the heap's.
    int CaptureStack(HANDLE thread, const NT_TIB* tib, std::uint32_t* frames) {
      if (SuspendThread(thread) == static_cast<DWORD>(-1)) {
        return 0;
      }
      int count = 0;
      __try {
        CONTEXT context;
        context.ContextFlags = CONTEXT_CONTROL;
        if (GetThreadContext(thread, &context)) {
          frames[count++] = context.Eip;
          const std::uintptr_t high = reinterpret_cast<std::uintptr_t>(tib->StackBase);
          std::uintptr_t floor = context.Esp;
          if (floor >= reinterpret_cast<std::uintptr_t>(tib->StackLimit) && floor < high) {
            std::uintptr_t frame = context.Ebp;
            while (count < MaxFrames) {
              if (!(frame >= floor && frame + 8 <= high && (frame & 3) == 0 && AfterCall(Slots(frame)[1]))) {
                frame = FindFrame(floor, high);
                if (frame == 0) {
                  break;
                }
              }
              frames[count++] = Slots(frame)[1];
              floor = frame + 8;
              frame = Slots(frame)[0];
              if (frame == 0) {
                break;
              }
            }
          }
        }
      } __except (EXCEPTION_EXECUTE_HANDLER) {
        count = std::min(count, 1);
      }
      ResumeThread(thread);
      return count;
    }

    float g_ownCpu;  // the plugin's own threads over the last second; the monitor thread's

    // The main thread always; another one while it does real work. Suspending a thread costs tens of microseconds of
    // this thread's time, so the others are looked at a quarter as often, and never more than 250 times a second:
    // a burst on the main thread doesn't multiply the cost by the number of busy threads.
    constexpr double OtherThreadsHz = 250.0 / 4;
    bool Sampled(const Thread& thread) {
      return !thread.own && thread.tib != nullptr && (thread.id == g_recorder.mainThread || thread.cpu >= 2.0f);
    }

    // Returns the main-thread samples taken (0 or 1).
    int SampleThreads(bool others) {
      struct Capture {
        DWORD id;
        int count;
        std::uint64_t time;
        std::uint32_t frames[MaxFrames];
      };
      static Capture captures[MaxSampled];
      int captured = 0;
      int main = 0;
      for (const Thread& thread : g_threads) {
        if (captured == MaxSampled) {
          break;
        }
        if (!Sampled(thread) || (!others && thread.id != g_recorder.mainThread)) {
          continue;
        }
        Capture& capture = captures[captured];
        capture.time = __rdtsc();
        capture.count = CaptureStack(thread.handle, thread.tib, capture.frames);
        if (capture.count > 0) {
          capture.id = thread.id;
          main += thread.id == g_recorder.mainThread;
          ++captured;
        }
      }
      AcquireSRWLockExclusive(&g_lock);
      for (int index = 0; index < captured; ++index) {
        const Capture& capture = captures[index];
        if (g_samples[g_generation].size() + SampleHeader + capture.count > g_generationWords) {
          g_generation ^= 1;
          g_samples[g_generation].clear();
          g_samples[g_generation].reserve(g_generationWords);
        }
        std::vector<std::uint32_t>& words = g_samples[g_generation];
        words.push_back(static_cast<std::uint32_t>(capture.count));
        words.push_back(capture.id);
        words.push_back(static_cast<std::uint32_t>(capture.time));
        words.push_back(static_cast<std::uint32_t>(capture.time >> 32));
        words.insert(words.end(), capture.frames, capture.frames + capture.count);
      }
      g_mainSamples += main;
      ReleaseSRWLockExclusive(&g_lock);
      return main;
    }

    // Grows the generations for `rate` before samples arrive at it; the monitor thread's.
    void SizeGenerations(int rate) {
      const std::size_t words = std::max(MinGenerationWords, static_cast<std::size_t>(rate) * WordsPerSecondPerHz);
      if (words <= g_generationWords) {
        return;
      }
      AcquireSRWLockExclusive(&g_lock);
      g_generationWords = words;
      g_samples[0].reserve(words);
      g_samples[1].reserve(words);
      ReleaseSRWLockExclusive(&g_lock);
    }

    // The address ranges of the loaded modules, read again only when the set of modules changed: asking Windows
    // for each module's size walks the loader's list once per module.
    void RefreshCode() {
      static HMODULE known[1024];
      static DWORD knownBytes;
      HMODULE modules[1024];
      DWORD bytes = 0;
      if (!EnumProcessModules(GetCurrentProcess(), modules, sizeof(modules), &bytes)) {
        return;
      }
      bytes = std::min<DWORD>(bytes, sizeof(modules));
      if (bytes == knownBytes && std::memcmp(modules, known, bytes) == 0) {
        return;
      }
      std::memcpy(known, modules, bytes);
      knownBytes = bytes;
      g_code.clear();
      for (std::size_t index = 0; index < bytes / sizeof(HMODULE); ++index) {
        MODULEINFO info;
        if (GetModuleInformation(GetCurrentProcess(), modules[index], &info, sizeof(info))) {
          const std::uintptr_t begin = reinterpret_cast<std::uintptr_t>(info.lpBaseOfDll);
          g_code.push_back({begin, begin + info.SizeOfImage});
        }
      }
      std::sort(g_code.begin(), g_code.end(), [](const Range& a, const Range& b) { return a.begin < b.begin; });
    }

    // `thread.handle` is open.
    void ReadThreadInfo(Thread& thread) {
      if (g_queryThread == nullptr) {
        return;
      }
      struct {
        LONG exitStatus;
        void* teb;
        void* process;
        void* thread;
        ULONG_PTR affinity;
        LONG priority;
        LONG basePriority;
      } basic;
      if (g_queryThread(thread.handle, 0 /* ThreadBasicInformation */, &basic, sizeof(basic), nullptr) >= 0) {
        thread.tib = static_cast<const NT_TIB*>(basic.teb);
      }
      void* start = nullptr;
      if (g_queryThread(thread.handle, 9 /* ThreadQuerySetWin32StartAddress */, &start, sizeof(start), nullptr) >= 0) {
        thread.start = static_cast<std::uint32_t>(reinterpret_cast<std::uintptr_t>(start));
      }
    }

    void RefreshName(Thread& thread) {
      if (GetName(thread.id, thread.name) || g_threadDescription == nullptr) {
        return;
      }
      PWSTR description = nullptr;
      if (SUCCEEDED(g_threadDescription(thread.handle, &description)) && description != nullptr) {
        WideCharToMultiByte(CP_UTF8, 0, description, -1, thread.name, sizeof(thread.name), nullptr, nullptr);
        thread.name[sizeof(thread.name) - 1] = '\0';
        LocalFree(description);
      }
    }

    // `ticks` is the TSC time since the last poll: thread cycle counts are in the same unit.
    float PollThreads(std::uint64_t ticks) {
      for (Thread& thread : g_threads) {
        thread.seen = false;
      }
      // NtGetNextThread walks this process's threads only; a toolhelp snapshot lists every thread of the system,
      // which takes tens of milliseconds on a busy machine.
      std::vector<Thread> added;
      HANDLE current = nullptr;
      bool kept = true;  // `current` is nothing to close: null, or now a Thread's handle
      while (g_nextThread != nullptr) {
        HANDLE next = nullptr;
        const LONG status = g_nextThread(GetCurrentProcess(), current, THREAD_QUERY_INFORMATION | THREAD_SUSPEND_RESUME | THREAD_GET_CONTEXT, 0, 0, &next);
        if (!kept) {
          CloseHandle(current);
        }
        if (status < 0) {
          break;
        }
        current = next;
        const DWORD id = GetThreadId(current);
        const auto known = std::find_if(g_threads.begin(), g_threads.end(), [&](const Thread& t) { return t.id == id; });
        kept = known == g_threads.end();
        if (kept) {
          Thread thread = {};
          thread.id = id;
          thread.handle = current;
          thread.seen = true;
          ReadThreadInfo(thread);
          added.push_back(thread);
        } else {
          known->seen = true;
        }
      }

      float total = 0;
      g_ownCpu = 0;
      AcquireSRWLockExclusive(&g_lock);
      for (auto thread = g_threads.begin(); thread != g_threads.end();) {
        if (thread->seen) {
          ++thread;
        } else {
          CloseHandle(thread->handle);
          thread = g_threads.erase(thread);
        }
      }
      g_threads.insert(g_threads.end(), added.begin(), added.end());
      for (Thread& thread : g_threads) {
        thread.own = IsOwn(thread.id);
        RefreshName(thread);
        ULONG64 cycles = 0;
        if (QueryThreadCycleTime(thread.handle, &cycles)) {
          thread.cpu = thread.cycles != 0 && ticks > 0
                         ? static_cast<float>(100.0 * static_cast<double>(static_cast<std::int64_t>(cycles - thread.cycles)) /
                                              static_cast<double>(static_cast<std::int64_t>(ticks)))
                         : 0.0f;
          thread.cycles = cycles;
          thread.priority = GetThreadPriority(thread.handle);
          total += thread.cpu;
          if (thread.own) {
            g_ownCpu += thread.cpu;
          }
        }
      }
      ReleaseSRWLockExclusive(&g_lock);
      return total;
    }

    void PollProcess(float cpu) {
      ProcessStats stats = {};
      stats.cpu = cpu;
      stats.monitorCpu = g_ownCpu;
      PROCESS_MEMORY_COUNTERS_EX memory = {};
      memory.cb = sizeof(memory);
      if (GetProcessMemoryInfo(GetCurrentProcess(), reinterpret_cast<PROCESS_MEMORY_COUNTERS*>(&memory), sizeof(memory))) {
        stats.privateMb = static_cast<float>(memory.PrivateUsage / (1024.0 * 1024.0));
      }
      MEMORYSTATUSEX status = {};
      status.dwLength = sizeof(status);
      if (GlobalMemoryStatusEx(&status)) {
        stats.freeAddressMb = static_cast<float>(status.ullAvailVirtual / (1024.0 * 1024.0));
        stats.totalAddressMb = static_cast<float>(status.ullTotalVirtual / (1024.0 * 1024.0));
      }
      stats.gdiObjects = GetGuiResources(GetCurrentProcess(), GR_GDIOBJECTS);

      TcpStats tcp = {};
      const SOCKET socket = g_recorder.socket.load(std::memory_order_relaxed);
      if (socket != 0 && socket != INVALID_SOCKET) {
        DWORD version = 0;
        DWORD bytes = 0;
        TCP_INFO_v0 info = {};
        if (WSAIoctl(socket, SIO_TCP_INFO, &version, sizeof(version), &info, sizeof(info), &bytes, nullptr, nullptr) == 0) {
          tcp.valid = true;
          tcp.rtt = info.RttUs / 1000.0f;
          tcp.minRtt = info.MinRttUs / 1000.0f;
          tcp.retransmittedBytes = info.BytesRetrans;
          tcp.timeouts = info.TimeoutEpisodes;
        }
      }
      AcquireSRWLockExclusive(&g_lock);
      g_process = stats;
      g_tcp = tcp;
      ReleaseSRWLockExclusive(&g_lock);
    }

    void CloseSecond(std::uint64_t now, std::uint64_t ticks) {
      static std::uint32_t lastHead;
      static std::vector<FrameRecord> frames;
      static std::vector<float> times;
      const std::uint32_t head = g_recorder.frames.Head();
      g_recorder.frames.Read(head - lastHead, frames);
      lastHead = head;

      SecondRecord& second = g_seconds.Next();
      second = {};
      second.time = now;
      times.clear();
      std::size_t drawn = 0;
      for (const FrameRecord& frame : frames) {
        times.push_back((frame.gap + frame.work) / 1000.0f);
        drawn += frame.rendered;
        second.bytesIn += frame.bytesIn;
        second.bytesOut += frame.bytesOut;
      }
      if (!times.empty()) {
        std::sort(times.begin(), times.end());
        second.fps = static_cast<float>(drawn * 1e6 / Microseconds(ticks));
        second.p50 = times[times.size() / 2];
        second.p99 = times[std::min(times.size() - 1, times.size() * 99 / 100)];
        second.worst = times.back();
        second.low1 = second.p99 > 0 ? 1000.0f / second.p99 : 0.0f;
      }
      const RendererSecond renderer = Renderer();
      second.submitted = second.presented = second.queueMs = second.presentMs = -1.0f;
      if (renderer.core) {
        second.submitted = static_cast<float>(renderer.frame.frames / renderer.frame.seconds);
        second.presented = static_cast<float>(renderer.frame.presents / renderer.frame.seconds);
        second.queueMs = static_cast<float>(renderer.frame.queueUs / 1000.0);
        second.presentMs = static_cast<float>(renderer.frame.presentUs / 1000.0);
      }
      second.cpu = g_process.cpu;
      second.privateMb = g_process.privateMb;
      second.rtt = g_tcp.valid ? g_tcp.rtt : -1.0f;
      second.ping = -1.0f;
      static std::vector<PingRecord> pings;
      g_recorder.pings.Read(1, pings);
      // The game asks every 12 seconds: an older answer is from a connection that is gone.
      if (!pings.empty() && Microseconds(now - pings[0].time) < 30e6) {
        second.ping = static_cast<float>(pings[0].milliseconds);
      }
      g_seconds.Publish();
    }

    DWORD WINAPI MonitorThread(void*) {
      AdoptThread("PerfMonitor sampler");
      // High-resolution timers are not aligned to the system tick, which the game's own Sleep(1) is: a sampler
      // woken on the tick would always find the frame at the same point. They also wake within tens of
      // microseconds, which a rate of thousands a second needs; a standard timer wakes on the system tick.
      HANDLE timer = CreateWaitableTimerExW(nullptr, nullptr, CREATE_WAITABLE_TIMER_HIGH_RESOLUTION, TIMER_ALL_ACCESS);
      g_highResolution = timer != nullptr;
      if (timer == nullptr) {
        timer = CreateWaitableTimerExW(nullptr, nullptr, 0, TIMER_ALL_ACCESS);
      }
      // Above normal: at thousands of samples a second a late wake-up is a lost sample. It only ever waits or samples.
      SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_ABOVE_NORMAL);
      Sleep(20);
      Calibrate();
      std::uint64_t lastSecond = __rdtsc();
      PollThreads(0);
      RefreshCode();
      std::uint32_t random = 0x9E3779B9u ^ GetCurrentThreadId();
      int samplesThisSecond = 0;
      int rate = -1;
      std::uint64_t nextSample = 0, lastOthers = 0;
      for (;;) {
        std::uint64_t now = __rdtsc();
        const std::uint64_t until = g_rateUntil.load(std::memory_order_acquire);
        if (until != 0 && now >= until) {
          std::uint64_t expected = until;
          if (g_rateUntil.compare_exchange_strong(expected, 0)) {
            g_rate.store(g_configuredRate.load(std::memory_order_acquire), std::memory_order_release);
          }
        }
        const int wanted = SampleRate();
        if (wanted != rate) {
          rate = wanted;
          SizeGenerations(rate);
          nextSample = now;
        }
        double untilSecond = 1e6 - Microseconds(now - lastSecond);
        if (untilSecond <= 0) {
          Calibrate();
          RefreshCode();
          PollProcess(PollThreads(now - lastSecond));
          PollRenderer();
          CloseSecond(now, now - lastSecond);
          SnapshotWindows(now);
          g_achieved.store(static_cast<int>(samplesThisSecond / (Microseconds(now - lastSecond) / 1e6) + 0.5), std::memory_order_relaxed);
          samplesThisSecond = 0;
          lastSecond = now;
          untilSecond = 1e6;
          now = __rdtsc();
        }
        EvaluateTriggers();
        double wait = untilSecond;
        if (rate > 0) {
          if (now >= nextSample) {
            const bool others = Microseconds(now - lastOthers) >= 1e6 / OtherThreadsHz;
            if (others) {
              lastOthers = now;
            }
            samplesThisSecond += SampleThreads(others);
            // Between half and one and a half periods, so that samples never lock onto anything periodic. The next
            // one is due from when this one was, not from now: the time a capture takes doesn't lower the rate. A
            // sampler that fell behind (the machine was busy) starts again from now rather than catching up.
            random ^= random << 13;
            random ^= random >> 17;
            random ^= random << 5;
            nextSample += TicksOfMicroseconds(1e6 / rate * (0.5 + random / 4294967296.0));
            now = __rdtsc();
            if (nextSample < now) {
              nextSample = now;
            }
          }
          wait = std::min(wait, Microseconds(nextSample - now));
        }
        if (wait < 20) {
          continue;  // closer than a timer can wake: sample now
        }
        LARGE_INTEGER due;
        due.QuadPart = -static_cast<long long>(wait * 10.0);
        if (timer != nullptr && SetWaitableTimer(timer, &due, 0, nullptr, nullptr, FALSE)) {
          const HANDLE handles[2] = {timer, g_wake};
          WaitForMultipleObjects(2, handles, FALSE, INFINITE);
        } else {
          WaitForSingleObject(g_wake, static_cast<DWORD>(std::max(wait / 1000.0, 1.0)));
        }
      }
    }
  }

  void StartMonitor(int samplesPerSecond) {
    g_configuredRate.store(samplesPerSecond);
    g_rate.store(samplesPerSecond);
    g_wake = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    g_generationWords = std::max(MinGenerationWords, static_cast<std::size_t>(samplesPerSecond) * WordsPerSecondPerHz);
    g_samples[0].reserve(g_generationWords);
    g_samples[1].reserve(g_generationWords);
    g_code.reserve(1024);
    if (const HMODULE ntdll = GetModuleHandleA("ntdll.dll")) {
      g_queryThread = reinterpret_cast<QueryThread>(GetProcAddress(ntdll, "NtQueryInformationThread"));
      g_nextThread = reinterpret_cast<NextThread>(GetProcAddress(ntdll, "NtGetNextThread"));
    }
    if (const HMODULE kernel = GetModuleHandleA("kernelbase.dll")) {
      g_threadDescription = reinterpret_cast<ThreadDescription>(GetProcAddress(kernel, "GetThreadDescription"));
    }
    SetName(g_recorder.mainThread, "Main thread");
    AddVectoredExceptionHandler(1, &ThreadNameHandler);
    if (const HANDLE thread = CreateThread(nullptr, 0, &MonitorThread, nullptr, 0, nullptr)) {
      CloseHandle(thread);
    }
  }

  int SampleRate() {
    return std::max(g_rate.load(std::memory_order_acquire), g_rateFloor.load(std::memory_order_acquire));
  }

  void SetSampleRateFloor(int hz) {
    g_rateFloor.store(std::clamp(hz, 0, MaxSampleRate), std::memory_order_release);
    SetEvent(g_wake);
  }

  int ConfiguredSampleRate() {
    return g_configuredRate.load(std::memory_order_acquire);
  }

  void SetConfiguredSampleRate(int hz) {
    hz = std::clamp(hz, 0, MaxSampleRate);
    g_configuredRate.store(hz, std::memory_order_release);
    // A rate asked for a while keeps running; it ends at the new setting.
    if (g_rateUntil.load(std::memory_order_acquire) == 0) {
      SetSampleRate(hz, 0);
    }
  }

  std::uint64_t MainSamples() {
    AcquireSRWLockShared(&g_lock);
    const auto count = g_mainSamples;
    ReleaseSRWLockShared(&g_lock);
    return count;
  }

  int AchievedSampleRate() {
    return g_achieved.load(std::memory_order_relaxed);
  }

  bool HighResolutionTimer() {
    return g_highResolution;
  }

  void SetSampleRate(int hz, double seconds) {
    hz = std::clamp(hz, 0, MaxSampleRate);
    // The end first: the monitor thread may read the new rate as soon as it is stored.
    g_rateUntil.store(seconds > 0 ? __rdtsc() + TicksOfMicroseconds(seconds * 1e6) : 0, std::memory_order_release);
    g_rate.store(hz, std::memory_order_release);
    SetEvent(g_wake);
  }

  std::uint64_t SampleRateUntil() {
    return g_rateUntil.load(std::memory_order_acquire);
  }

  std::size_t SampleBytes() {
    AcquireSRWLockShared(&g_lock);
    const std::size_t bytes = (g_samples[0].capacity() + g_samples[1].capacity()) * sizeof(std::uint32_t);
    ReleaseSRWLockShared(&g_lock);
    return bytes;
  }

  void AdoptThread(const char* name) {
    const DWORD id = GetCurrentThreadId();
    SetName(id, name);
    for (std::atomic<DWORD>& own : g_own) {
      DWORD expected = 0;
      if (own.compare_exchange_strong(expected, id)) {
        break;
      }
    }
  }

  std::vector<ThreadRow> Threads() {
    std::vector<ThreadRow> rows;
    const double scale = UsPerTick();
    AcquireSRWLockShared(&g_lock);
    rows.reserve(g_threads.size());
    for (const Thread& thread : g_threads) {
      rows.push_back({thread.id, thread.name, thread.start, thread.cpu,
                      static_cast<double>(static_cast<std::int64_t>(thread.cycles)) * scale / 1e6, thread.priority,
                      SampleRate() > 0 && Sampled(thread)});
    }
    ReleaseSRWLockShared(&g_lock);
    return rows;
  }

  ProcessStats Process() {
    AcquireSRWLockShared(&g_lock);
    const ProcessStats stats = g_process;
    ReleaseSRWLockShared(&g_lock);
    return stats;
  }

  TcpStats Tcp() {
    AcquireSRWLockShared(&g_lock);
    const TcpStats stats = g_tcp;
    ReleaseSRWLockShared(&g_lock);
    return stats;
  }

  void CopySamples(DWORD thread, std::uint64_t from, std::uint64_t to, std::vector<std::uint32_t>& out) {
    out.clear();
    AcquireSRWLockShared(&g_lock);
    for (const std::vector<std::uint32_t>* words : {&g_samples[g_generation ^ 1], &g_samples[g_generation]}) {
      for (std::size_t at = 0; at + SampleHeader <= words->size();) {
        const std::uint32_t* record = words->data() + at;
        const std::uint64_t time = record[2] | static_cast<std::uint64_t>(record[3]) << 32;
        const std::size_t size = SampleHeader + record[0];
        if (record[1] == thread && time >= from && time <= to) {
          out.insert(out.end(), record, record + size);
        }
        at += size;
      }
    }
    ReleaseSRWLockShared(&g_lock);
  }

  std::size_t CopySamples(DWORD thread, std::uint64_t from, std::uint64_t to, std::uint32_t* out, std::size_t capacity, bool& truncated) {
    std::size_t written = 0;
    AcquireSRWLockShared(&g_lock);
    for (const std::vector<std::uint32_t>* words : {&g_samples[g_generation ^ 1], &g_samples[g_generation]}) {
      for (std::size_t at = 0; at + SampleHeader <= words->size();) {
        const std::uint32_t* record = words->data() + at;
        const std::uint64_t time = record[2] | static_cast<std::uint64_t>(record[3]) << 32;
        const std::size_t size = SampleHeader + record[0];
        if (record[1] == thread && time >= from && time <= to) {
          if (written + size > capacity) {
            truncated = true;
          } else {
            std::memcpy(out + written, record, size * sizeof(std::uint32_t));
            written += size;
          }
        }
        at += size;
      }
    }
    ReleaseSRWLockShared(&g_lock);
    return written;
  }

  std::uint64_t OldestSample() {
    std::uint64_t oldest = ~0ull;
    AcquireSRWLockShared(&g_lock);
    for (const std::vector<std::uint32_t>* words : {&g_samples[g_generation ^ 1], &g_samples[g_generation]}) {
      if (words->size() >= SampleHeader) {
        oldest = std::min(oldest, (*words)[2] | static_cast<std::uint64_t>((*words)[3]) << 32);
      }
    }
    ReleaseSRWLockShared(&g_lock);
    return oldest;
  }
}
