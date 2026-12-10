// Gravity's WinMain loads one archive: g_pakRegistry.Add("data.grf"), its first PakRegistry::Add call. The detour
// replaces that one call with the chosen source and lets every later Add (e.g. event.grf) through:
// - DataIni (WARP GRFsFromIni): keys 9 down to 0 of section [Data] in .\DATA.INI, as WARP's loader read them; if none
//   is set it writes 2=data.grf and reads again. Later adds take priority, so key 0 wins.
// - List (WARP GrfsEmbedded): the Archives setting, in order; later entries take priority.
// - DataGrf: the game's own data.grf only (no hook).
// An archive that does not exist is skipped and logged: PakRegistry::Add keeps the archive in its list even when
// CGPak::Open fails, and the first lookup through that unopened archive crashes the client. A missing "<name>.grf"
// whose "<name>.kafra" exists is kept: KafraArchives opens the .kafra in its place.
// The game opens archives with CreateFileA, so a listed archive is handed to it in the ANSI code page or, when its
// path has a character that code page lacks, as its 8.3 short name; an archive with neither is skipped and logged.
#include "RoPlugin.h"

#include "Archive/PakRegistry.h"

#include <windows.h>

#include <cstdio>
#include <cstring>
#include <string>

namespace {
  constexpr const char* kName = "GrfsEmbedded";
  constexpr const char* kDataIni = ".\\DATA.INI";

  const RoHostApi* g_host;
  bool (PakRegistry::*g_add)(const char*);
  bool g_fromIni;
  bool g_replaced;

  // Adds `file` unless it does not exist (nor, for a .grf, the .kafra that KafraArchives opens in its place).
  bool AddArchive(PakRegistry& registry, const char* file) {
    if (GetFileAttributesA(file) == INVALID_FILE_ATTRIBUTES) {
      const std::string name(file);
      const std::size_t stem = name.size() > 4 && _stricmp(name.c_str() + name.size() - 4, ".grf") == 0 ? name.size() - 4 : 0;
      if (stem == 0 || GetFileAttributesA((name.substr(0, stem) + ".kafra").c_str()) == INVALID_FILE_ATTRIBUTES) {
        g_host->Log("%s: %s not found, skipped", kName, file);
        return false;
      }
    }
    return (registry.*g_add)(file);
  }

  // `wide` in the ANSI code page, or "" when a character has no exact equivalent there.
  std::string Ansi(const std::wstring& wide) {
    const int size = static_cast<int>(wide.size());
    std::string text(WideCharToMultiByte(CP_ACP, WC_NO_BEST_FIT_CHARS, wide.data(), size, nullptr, 0, nullptr, nullptr), '\0');
    BOOL lossy = FALSE;
    WideCharToMultiByte(CP_ACP, WC_NO_BEST_FIT_CHARS, wide.data(), size, text.data(), static_cast<int>(text.size()), nullptr, &lossy);
    return lossy ? std::string() : text;
  }

  // Adds item `index` of Archives unless it does not exist or the game cannot open it by name.
  void AddListed(PakRegistry& registry, int index) {
    const std::wstring path = g_host->SettingPathItem(kName, "Archives", index);
    const char* name = g_host->SettingItem(kName, "Archives", index);  // UTF-8, for the log
    if (GetFileAttributesW(path.c_str()) == INVALID_FILE_ATTRIBUTES) {
      g_host->Log("%s: %s not found, skipped", kName, name);
      return;
    }
    std::string ansi = Ansi(path);
    if (ansi.empty()) {
      std::wstring shortPath(GetShortPathNameW(path.c_str(), nullptr, 0), L'\0');
      shortPath.resize(GetShortPathNameW(path.c_str(), shortPath.data(), static_cast<DWORD>(shortPath.size())));
      ansi = shortPath.empty() ? std::string() : Ansi(shortPath);
    }
    if (ansi.empty()) {
      g_host->Log("%s: %s has characters the game cannot open and no short name, skipped", kName, name);
      return;
    }
    (registry.*g_add)(ansi.c_str());
  }

  int AddFromIni(PakRegistry& registry) {
    int added = 0;
    for (int key = 9; key >= 0; --key) {
      char name[2] = {static_cast<char>('0' + key), 0};
      char file[MAX_PATH] = {};
      if (GetPrivateProfileStringA("Data", name, "", file, sizeof(file), kDataIni) > 0) {
        g_host->Log("%s: DATA.INI %d=%s", kName, key, file);
        AddArchive(registry, file);
        ++added;
      }
    }
    return added;
  }

  struct PakRegistryHook : PakRegistry {
    bool Add(const char* filename) {
      if (g_replaced || filename == nullptr || _stricmp(filename, "data.grf") != 0) {
        return (this->*g_add)(filename);
      }
      g_replaced = true;
      if (g_fromIni) {
        if (AddFromIni(*this) == 0 && WritePrivateProfileStringA("Data", "2", "data.grf", kDataIni)) {
          AddFromIni(*this);
        }
        return true;
      }
      const int count = g_host->SettingCount(kName, "Archives");
      for (int index = 0; index < count; ++index) {
        AddListed(*this, index);
      }
      return true;
    }
  };
}

RO_PLUGIN_EXPORT bool RoPlugin_Init(const RoHostApi* host) {
  g_host = host;
  if (host->version < 7) {
    host->Log("%s: needs RoPluginHost API 7 for path settings, found %u", kName, host->version);
    return false;
  }
  const char* source = host->SettingString(kName, "Source");
  if (std::strcmp(source, "DataGrf") == 0) {
    host->Log("%s: Source is DataGrf, the game loads data.grf only", kName);
    return true;
  }
  g_fromIni = std::strcmp(source, "List") != 0;
  if (!g_fromIni) {
    const int count = host->SettingCount(kName, "Archives");
    if (count == 0) {
      host->Log("%s: Source is List but Archives is empty, the game loads data.grf only", kName);
      return true;
    }
    for (int index = 0; index < count; ++index) {
      host->Log("%s: archive %d: %s", kName, index, host->SettingItem(kName, "Archives", index));
    }
  }
  return ro::Hook(host, &PakRegistry::Add, &PakRegistryHook::Add, g_add, kName);
}
