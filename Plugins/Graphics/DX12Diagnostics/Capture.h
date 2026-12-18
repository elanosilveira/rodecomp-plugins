// All DbgHelp use is serialized on this worker. Never wait indefinitely for the loader, heap or driver.
HANDLE crashEvent, crashDone;
CONTEXT faultContext;
EXCEPTION_RECORD faultRecord;
const char* faultTrigger;
std::atomic<bool> shuttingDown{false};

void WriteDump(const wchar_t* report, EXCEPTION_POINTERS* ep) {
  if (!g_state.settings.writeMiniDump) return;
  wchar_t path[MAX_PATH];
  wcscpy_s(path, report);
  wcscpy_s(path + wcslen(path) - 3, 4, L"dmp");
  auto dump = g_state.dbgHelp.miniDumpWriteDump;
  if (!dump) { g_state.host->Log("%s: MiniDumpWriteDump unavailable", kName); return; }
  HANDLE file = CreateFileW(path, GENERIC_WRITE, 0, nullptr, CREATE_NEW, FILE_ATTRIBUTE_NORMAL, nullptr);
  if (file == INVALID_HANDLE_VALUE) { ReportError(path, GetLastError()); return; }
  MINIDUMP_EXCEPTION_INFORMATION mei{ep ? faultThread : 0, ep, FALSE};
  const auto type = MINIDUMP_TYPE(MiniDumpNormal | MiniDumpWithIndirectlyReferencedMemory | MiniDumpWithThreadInfo |
                                  MiniDumpWithHandleData | MiniDumpWithUnloadedModules);
  const BOOL ok = dump(GetCurrentProcess(), GetCurrentProcessId(), file, type, ep ? &mei : nullptr, nullptr, nullptr);
  DWORD error = ok ? ERROR_SUCCESS : GetLastError();
  if (!CloseHandle(file) && !error) error = GetLastError();
  if (!ok || error) { DeleteFileW(path); ReportError(path, error); }
  else LogPath("minidump", path);
}

bool Stalled() {
  if (!g_state.settings.watchdog || !TryAcquireSRWLockExclusive(&historyLock)) return false;
  const auto elapsed = GetTickCount64() - g_state.startTick;
  bool stalled = false;
  for (auto& item : active) {
    if (item.thread && !item.reported && elapsed - item.start.elapsedMs >= 1000ull * g_state.settings.timeout) {
      item.reported = true;
      stalled = true;
    }
  }
  ReleaseSRWLockExclusive(&historyLock);
  return stalled;
}

DWORD WINAPI ReportWorker(void*) {
  while (!shuttingDown.load()) {
    DWORD result = WaitForSingleObject(crashEvent, g_state.settings.watchdog ? 1000 : INFINITE);
    if (shuttingDown.load() || result == WAIT_FAILED) break;
    const bool crash = result == WAIT_OBJECT_0;
    if (!crash && !Stalled()) continue;
    wchar_t path[MAX_PATH];
    MakeReportPath(path, MAX_PATH, crash ? L"crash" : L"hang", L"txt");
    EXCEPTION_POINTERS ep{&faultRecord, &faultContext};
    WriteDump(path, crash ? &ep : nullptr);
    WriteFullReport(path, crash ? faultTrigger : "Hang", crash ? E_FAIL : HRESULT_FROM_WIN32(ERROR_TIMEOUT),
                    nullptr, crash ? &ep : nullptr, true);
    if (crash) {
      SetEvent(crashDone);
    }
  }
  return 0;
}

void HandleCrash(const char* trigger, EXCEPTION_POINTERS* ep) {
  if (shuttingDown.load() || InterlockedCompareExchange(&g_state.handlingCrash, 1, 0)) return;
  faultThread = GetCurrentThreadId();
  faultTrigger = trigger;
  if (ep) {
    faultContext = *ep->ContextRecord;
    faultRecord = *ep->ExceptionRecord;
    faultRecord.ExceptionRecord = nullptr;
  } else {
    RtlCaptureContext(&faultContext);
    faultRecord = {};
    faultRecord.ExceptionAddress = reinterpret_cast<void*>(faultContext.Eip);
  }
  wchar_t path[MAX_PATH];
  MakeReportPath(path, MAX_PATH, L"emergency", L"txt");
  HANDLE file = CreateFileW(path, GENERIC_WRITE, FILE_SHARE_READ, nullptr, CREATE_NEW, FILE_ATTRIBUTE_NORMAL, nullptr);
  if (file != INVALID_HANDLE_VALUE) {
    Writer w(file);
    w.Printf("%s thread=%lu exception=%08lX EIP=%08lX ESP=%08lX EBP=%08lX\r\n", trigger, faultThread,
             faultRecord.ExceptionCode, faultContext.Eip, faultContext.Esp, faultContext.Ebp);
    CloseHandle(file);
  }
  ResetEvent(crashDone);
  SetEvent(crashEvent);
  if (WaitForSingleObject(crashDone, 10000) == WAIT_OBJECT_0) InterlockedExchange(&g_state.handlingCrash, 0);
}

  LONG WINAPI OnUnhandledException(EXCEPTION_POINTERS* ep) {
    HandleCrash("UnhandledException", ep);
    return g_state.prevExceptionFilter ? g_state.prevExceptionFilter(ep) : EXCEPTION_CONTINUE_SEARCH;
  }

  void TerminateHandler() {
    HandleCrash("std::terminate", nullptr);
    if (g_state.prevTerminate) g_state.prevTerminate();
    std::abort();
  }

  void InvalidParameterHandler(const wchar_t* expr, const wchar_t* fn, const wchar_t* file, unsigned int line, uintptr_t reserved) {
    HandleCrash("CRT invalid parameter", nullptr);
    if (g_state.prevInvalidParam) g_state.prevInvalidParam(expr, fn, file, line, reserved);
  }

  void PurecallHandler() {
    HandleCrash("CRT pure virtual call", nullptr);
    if (g_state.prevPurecall) g_state.prevPurecall();
  }

decltype(&InitUnhandledExceptionHandler) originalInit;
decltype(&CleanupUnhandledExceptionHandler) originalCleanup;
void InstallFilters() {
  auto seh = SetUnhandledExceptionFilter(OnUnhandledException);
  if (seh != OnUnhandledException) g_state.prevExceptionFilter = seh;
  auto terminate = std::set_terminate(TerminateHandler);
  if (terminate != TerminateHandler) g_state.prevTerminate = terminate;
  auto invalid = _set_invalid_parameter_handler(InvalidParameterHandler);
  if (invalid != InvalidParameterHandler) g_state.prevInvalidParam = invalid;
  auto pure = _set_purecall_handler(PurecallHandler);
  if (pure != PurecallHandler) g_state.prevPurecall = pure;
}
bool InitFilters(int (*callback)()) {
  const bool result = originalInit(callback);
  InstallFilters();
  return result;
}
void FinishSession() {
  originalCleanup();
  shuttingDown.store(true);
  SetEvent(crashEvent);
  SetFilePointer(sessionMarker, 0, nullptr, FILE_BEGIN);
  Writer marker(sessionMarker);
  marker.Line("DX12Diagnostics clean shutdown");
  CloseHandle(sessionMarker);
}
bool StartReporting(const RoHostApi* host) {
  g_state.dbgHelp.Load();
  crashEvent = CreateEventW(nullptr, FALSE, FALSE, nullptr);
  crashDone = CreateEventW(nullptr, FALSE, FALSE, nullptr);
  if (!crashEvent || !crashDone) return false;
  HANDLE worker = CreateThread(nullptr, 0, ReportWorker, nullptr, 0, nullptr);
  if (!worker) return false;
  CloseHandle(worker);
  if (!ro::Hook(host, &InitUnhandledExceptionHandler, &InitFilters, originalInit, kName)) {
    shuttingDown.store(true);
    SetEvent(crashEvent);
    return false;
  }
  if (!ro::Hook(host, &CleanupUnhandledExceptionHandler, &FinishSession, originalCleanup, kName))
    host->Log("%s: clean shutdown tracking unavailable", kName);
  InstallFilters();
  return true;
}
