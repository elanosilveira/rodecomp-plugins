// Loads the DLLs listed in the Dlls setting into the game, in order (WARP CustomDLL adds them to the import table).
// RoPlugin_Init runs before the CRT, so the list is only read there; the DLLs are loaded when CModeMgr::Run first
// starts (right after WinMain's initialisation), where any DllMain sees a fully started process. A DLL that fails to
// load is logged with its Windows error and the rest still load.
#include "RoPlugin.h"

#include "Client/Mode/ModeMgr.h"

#include <windows.h>

#include <string>
#include <vector>

namespace {
  constexpr const char* kName = "ExtraDlls";

  const RoHostApi* g_host;
  std::vector<std::wstring> g_dlls;
  void (CModeMgr::*g_run)(int, const char*);

  struct ModeMgrHook : CModeMgr {
    void RunDetour(int mode, const char* map) {
      for (std::size_t i = 0; i < g_dlls.size(); ++i) {
        const char* name = g_host->SettingItem(kName, "Dlls", static_cast<int>(i));  // UTF-8, for the log
        if (LoadLibraryExW(g_dlls[i].c_str(), nullptr, LOAD_WITH_ALTERED_SEARCH_PATH) != nullptr) {
          g_host->Log("%s: loaded %s", kName, name);
        } else {
          g_host->Log("%s: failed to load %s (%lu)", kName, name, GetLastError());
        }
      }
      g_dlls.clear();
      (this->*g_run)(mode, map);
    }
  };
}

RO_PLUGIN_EXPORT bool RoPlugin_Init(const RoHostApi* host) {
  if (host->version < 7) {
    host->Log("%s: needs RoPluginHost API 7 for path settings, found %u", kName, host->version);
    return false;
  }
  g_host = host;
  const int count = host->SettingCount(kName, "Dlls");
  for (int i = 0; i < count; ++i) {
    g_dlls.emplace_back(host->SettingPathItem(kName, "Dlls", i));
  }
  if (g_dlls.empty()) {
    host->Log("%s: no DLL listed, nothing to do", kName);
    return true;
  }
  return ro::Hook(host, &CModeMgr::Run, &ModeMgrHook::RunDetour, g_run, kName);
}
