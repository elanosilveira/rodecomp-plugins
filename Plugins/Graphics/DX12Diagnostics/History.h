// Included inside Plugin.cpp's private namespace. Renderer event names are static literals.
template<size_t N> struct History {
  Breadcrumb entries[N] = {};
  UINT64 count = 0;
  void Add(const Breadcrumb& b) { entries[count++ % N] = b; }
};
History<64> lifecycle;
History<512> runtime;
History<4096> resources;
SRWLOCK historyLock = SRWLOCK_INIT;
struct Work {
  DWORD thread;
  unsigned depth;
  Breadcrumb start;
  bool reported;
};
Work active[16] = {};
Breadcrumb lastPresent = {};
UINT64 frameNumber, signaled, completed;

void RecordBreadcrumb(const char* name, unsigned code, UINT64 value) {
  Breadcrumb b{name ? name : "?", code, value, GetCurrentThreadId(), GetTickCount64() - g_state.startTick};
  AcquireSRWLockExclusive(&historyLock);
  if (!strncmp(b.name, "Resource:", 9)) resources.Add(b);
  else if (!strncmp(b.name, "Runtime:", 8)) {
    if (!strcmp(b.name, "Runtime:BeginFrame")) ++frameNumber;
    else if (!strcmp(b.name, "Runtime:CompletedFence")) completed = value;
    else if (!strcmp(b.name, "Runtime:SignaledFence")) signaled = value;
    else if (!strcmp(b.name, "Runtime:PresentResult") && !code) lastPresent = b;
    runtime.Add(b);
  } else if (!strncmp(b.name, "Work", 4)) {
    const bool begin = b.name[4] == ':';
    Work* freeSlot = nullptr;
    for (auto& item : active) {
      if (!item.thread) freeSlot = &item;
      if (item.thread != b.threadId) continue;
      if (begin) ++item.depth;
      else if (!--item.depth) item = {};
      freeSlot = nullptr;
      break;
    }
    if (begin) {
      if (freeSlot) *freeSlot = {b.threadId, 1, b, false};
      runtime.Add(b);
    }
  } else lifecycle.Add(b);
  ReleaseSRWLockExclusive(&historyLock);
}

template<size_t N> void PrintHistory(Writer& w, const char* title, const History<N>& history) {
  w.Printf("--- %s (%llu events, latest %zu retained) ---\r\n", title, history.count, N);
  for (UINT64 i = history.count > N ? history.count - N : 0; i < history.count; ++i) {
    const auto& b = history.entries[i % N];
    w.Printf("[%llu ms] tid=%lu %-32s code=0x%08X value=0x%016llX (%llu)\r\n",
             b.elapsedMs, b.threadId, b.name, b.code, b.value, b.value);
  }
}

void WriteBreadcrumbs(Writer& w) {
  // Copy before formatting: never block submitters on file I/O or wait on a crashed producer.
  auto life = std::make_unique<History<64>>();
  auto frames = std::make_unique<History<512>>();
  auto tracked = g_state.settings.track ? std::make_unique<History<4096>>() : nullptr;
  Work outstanding[16];
  if (!TryAcquireSRWLockShared(&historyLock)) { w.Line("History busy"); return; }
  *life = lifecycle;
  *frames = runtime;
  if (tracked) *tracked = resources;
  std::memcpy(outstanding, active, sizeof(active));
  const auto present = lastPresent;
  const UINT64 frame = frameNumber, submitted = signaled, done = completed;
  ReleaseSRWLockShared(&historyLock);
  w.Printf("Frame=%llu last signaled fence=%llu last observed completed fence=%llu\r\n", frame, submitted, done);
  if (present.name) w.Printf("Last successful Present: %llu ms tid=%lu fence=%llu\r\n", present.elapsedMs, present.threadId, present.value);
  for (const auto& item : outstanding) if (item.thread)
    w.Printf("In progress tid=%lu %s since %llu ms depth=%u\r\n", item.thread, item.start.name, item.start.elapsedMs, item.depth);
  PrintHistory(w, "DX12 lifecycle", *life);
  PrintHistory(w, "DX12 runtime", *frames);
  if (tracked) PrintHistory(w, "Resources (code=object address, Use/Retire=next fence, pairs high/low)", *tracked);
}
