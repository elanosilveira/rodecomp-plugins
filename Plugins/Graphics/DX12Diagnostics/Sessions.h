// Hold the marker open so simultaneous clients cannot prune one another's reports.
HANDLE sessionMarker = INVALID_HANDLE_VALUE;
std::atomic<unsigned> sequence{0};
void MakeReportPath(wchar_t* out, size_t cap, const wchar_t* prefix, const wchar_t* ext) {
  swprintf_s(out, cap, L"%s\\%s-%06u.%s", g_state.reportDir, prefix, ++sequence, ext);
}

void Prune(const std::wstring& root, unsigned keep) {
  if (!keep) return;
  WIN32_FIND_DATAW entry;
  HANDLE search = FindFirstFileW((root + L"\\session-*").c_str(), &entry);
  if (search == INVALID_HANDLE_VALUE) return;
  std::vector<std::wstring> previous;
  do {
    if ((entry.dwFileAttributes & (FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_REPARSE_POINT)) != FILE_ATTRIBUTE_DIRECTORY) continue;
    auto dir = root + L"\\" + entry.cFileName;
    if (dir == g_state.reportDir) continue;
    HANDLE marker = CreateFileW((dir + L"\\session.state").c_str(), GENERIC_READ, 0, nullptr, OPEN_EXISTING,
                                FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
    if (marker == INVALID_HANDLE_VALUE) continue;
    char text[64] = {};
    DWORD n;
    if (ReadFile(marker, text, sizeof(text)-1, &n, nullptr) && !strncmp(text, "DX12Diagnostics ", 16)) {
      previous.push_back(dir);
      if (strstr(text, "running")) g_state.host->Log("%s: no clean shutdown recorded for %s", kName, Narrow(dir.c_str()).c_str());
    }
    CloseHandle(marker);
  } while (FindNextFileW(search, &entry));
  FindClose(search);
  std::sort(previous.begin(), previous.end());
  for (size_t i = 0; i + keep <= previous.size(); ++i) {
    const auto& dir = previous[i];
    search = FindFirstFileW((dir + L"\\*").c_str(), &entry);
    if (search == INVALID_HANDLE_VALUE) continue;
    do {
      if (entry.dwFileAttributes & (FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_REPARSE_POINT)) continue;
      const wchar_t* name = entry.cFileName;
      for (auto prefix : {L"session-", L"init-failed-", L"closing-", L"crash-", L"hang-", L"device-lost-", L"emergency-"}) {
        if (wcsncmp(name, prefix, wcslen(prefix))) continue;
        const auto* digits = name + wcslen(prefix);
        const auto* ext = digits + wcsspn(digits, L"0123456789");
        if (ext != digits && (!wcscmp(ext,L".txt") || !wcscmp(ext,L".dmp"))) DeleteFileW((dir + L"\\" + name).c_str());
      }
    } while (FindNextFileW(search, &entry));
    FindClose(search);
    DeleteFileW((dir + L"\\session.state").c_str());
    RemoveDirectoryW(dir.c_str());
  }
}

bool OpenSession(const wchar_t* base) {
  std::wstring root = std::wstring(base) + L"DX12Diagnostics";
  if (root.size() + 80 >= MAX_PATH) return false;
  if (!CreateDirectoryW(root.c_str(), nullptr) && GetLastError() != ERROR_ALREADY_EXISTS) return false;
  SYSTEMTIME t;
  GetSystemTime(&t);
  swprintf_s(g_state.reportDir, L"%s\\session-%04u%02u%02u-%02u%02u%02u-%03u-%lu", root.c_str(),
             t.wYear,t.wMonth,t.wDay,t.wHour,t.wMinute,t.wSecond,t.wMilliseconds,GetCurrentProcessId());
  if (!CreateDirectoryW(g_state.reportDir, nullptr)) return false;
  std::wstring path = std::wstring(g_state.reportDir) + L"\\session.state";
  sessionMarker = CreateFileW(path.c_str(), GENERIC_WRITE, FILE_SHARE_READ, nullptr, CREATE_NEW, FILE_ATTRIBUTE_NORMAL, nullptr);
  if (sessionMarker == INVALID_HANDLE_VALUE) return false;
  Writer marker(sessionMarker);
  marker.Line("DX12Diagnostics running");
  if (!marker.Valid()) { CloseHandle(sessionMarker); return false; }
  Prune(root, g_state.settings.keep);
  return true;
}

bool InitPaths() {
  const DWORD length = GetModuleFileNameW(nullptr, g_state.exePath, MAX_PATH);
  if (length && length < MAX_PATH) {
    wcscpy_s(g_state.exeDir, g_state.exePath);
    if (auto* slash = wcsrchr(g_state.exeDir, L'\\')) {
      slash[1] = 0;
      if (OpenSession(g_state.exeDir)) return true;
    }
  }
  wchar_t temp[MAX_PATH];
  const DWORD n = GetTempPathW(MAX_PATH, temp);
  return n && n < MAX_PATH && OpenSession(temp);
}
