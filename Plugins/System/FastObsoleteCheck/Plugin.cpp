// Hooks myGPack::CGPakUpdate::RemoveObsoleteEntries, run once at startup on data.grf (Launcher: CGPakUpdate::Open,
// Commit). The original compares each of its 388 obsolete names, all minimap images
// (data\texture\<UI folder>\map\*.bmp), with every entry of the archive through strcmp: on a full kRO data.grf that
// is hundreds of millions of comparisons, several seconds before the window appears. The detour hands the original
// only the entries that can match (a name containing "\map\" and ending in ".bmp"), so it still decides what is
// obsolete with its own list, then removes the ones it erased from the full table, keeping its order.
#include "RoPlugin.h"

#include "Archive/GPakUpdate.h"

#include <cstring>
#include <utility>
#include <vector>

namespace {
  constexpr const char* kName = "FastObsoleteCheck";

  bool (myGPack::CGPakUpdate::*g_original)();

  bool MayBeObsolete(const char* name) {
    const std::size_t length = std::strlen(name);
    return length >= 4 && std::strcmp(name + length - 4, ".bmp") == 0 && std::strstr(name, "\\map\\") != nullptr;
  }

  struct UpdateHook : myGPack::CGPakUpdate {
    bool RemoveObsoleteEntriesDetour() {
      std::vector<myGPack::PakEntry> candidates;
      for (const myGPack::PakEntry& entry : this->m_entries) {
        if (MayBeObsolete(entry.name.m_name)) {
          candidates.push_back(entry);
        }
      }
      std::swap(this->m_entries, candidates);
      const bool removed = (this->*g_original)();
      std::swap(this->m_entries, candidates);  // m_entries: the full table again; candidates: those the original kept
      if (!removed) {
        return false;
      }
      // The kept candidates are in table order, so one pass pairs each with its entry.
      auto kept = candidates.begin();
      auto out = this->m_entries.begin();
      for (auto entry = this->m_entries.begin(); entry != this->m_entries.end(); ++entry) {
        if (MayBeObsolete(entry->name.m_name)) {
          if (kept == candidates.end() || std::strcmp(kept->name.m_name, entry->name.m_name) != 0) {
            continue;  // erased by the original
          }
          ++kept;
        }
        *out++ = *entry;
      }
      this->m_entries.erase(out, this->m_entries.end());
      return true;
    }
  };
}

RO_PLUGIN_EXPORT bool RoPlugin_Init(const RoHostApi* host) {
  return ro::Hook(host, &myGPack::CGPakUpdate::RemoveObsoleteEntries, &UpdateHook::RemoveObsoleteEntriesDetour, g_original, kName);
}
