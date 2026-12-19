#pragma once

#include "Filters.h"
#include <windows.h>
#include <shlwapi.h>
#include <optional>
#include <string_view>
#include <unordered_set>

namespace shop {
// Descriptions also contain skill levels and conditional bonuses. Only accept
// complete requirement lines, never an arbitrary number in the prose.
inline int displayedMinimum(const std::vector<const char*>& lines) {
  int result = -1;
  bool heading = false;
  for (const char* text : lines) {
    std::string_view line(text);
    if (line == "^0000CCRequirement:^000000" || line == "Requirement:") {
      if (heading || result >= 0) return -1;
      heading = true;
      continue;
    }
    if (heading) {
      constexpr std::string_view prefix = "Base Level ";
      if (line.substr(0, prefix.size()) != prefix) return -1;
      line.remove_prefix(prefix.size());
      heading = false;
    } else {
      constexpr std::string_view colored = "^0000CCLevel Requirement:^000000 ";
      constexpr std::string_view plain = "Level Requirement: ";
      if (line.substr(0, colored.size()) == colored) line.remove_prefix(colored.size());
      else if (line.substr(0, plain.size()) == plain) line.remove_prefix(plain.size());
      else {
        if (result >= 0 && line.substr(0, 11) == "Base Level ") return -1;
        continue;
      }
    }
    if (result >= 0) return -1;
    if (line.size() >= 7 && line.substr(line.size() - 7) == "^000000") line.remove_suffix(7);
    unsigned value;
    if (!number(line, 65535, value)) return -1;
    result = static_cast<int>(value);
  }
  return result;
}

struct Query {
  std::string name;
  int tab; // -1 searches all ordinary tabs, plus special offers if requested.
  int job;
  int level;
  bool ignoreCase;
  bool includeOffers;
};

// Catalog lists belong to the session and can be replaced by a server update.
// Keep positions, never iterators or pointers. Only copy the displayed page.
struct Match {
  int tab;
  unsigned position;
  unsigned id;
};
struct Page {
  int context;
  size_t first;
  size_t count;
};
struct Results {
  std::vector<Match> matches;
  std::vector<Page> pages;

  template<class Catalog, class Eligible>
  void collect(const Query& query, const Catalog& catalog, Eligible eligible) {
    matches.clear();
    pages.clear();
    std::unordered_set<unsigned> seen;
    const int last = query.tab >= 0 ? query.tab : query.includeOffers ? CASHSHOP_TAB_ACCOUNT_LIMITED : CASHSHOP_TAB_ETC;
    for (int tab = std::max(query.tab, 0); tab <= last; ++tab) {
      const bool ordinary = query.tab < 0 && tab <= CASHSHOP_TAB_ETC;
      const int context = ordinary ? CASHSHOP_TAB_SEARCH : tab;
      const size_t capacity = context == CASHSHOP_TAB_ACCOUNT_LIMITED ? 6 : 9;
      unsigned pos = 0;
      for (const auto& item : catalog[tab]) {
        const unsigned index = pos++;
        if (!item.itemIndex || (tab == CASHSHOP_TAB_BARGAIN && item.bindOnEquip == 0xffff)) continue;
        if (!query.name.empty() && !(query.ignoreCase ? StrStrIA(item.displayName.c_str(), query.name.c_str()) != nullptr
                                                      : item.displayName.find(query.name) != std::string::npos)) continue;
        const auto id = static_cast<unsigned>(item.GetItemId());
        if (!id || !eligible(id, item) || (ordinary && !seen.insert(id).second)) continue;
        if (pages.empty() || pages.back().context != context || pages.back().count == capacity)
          pages.push_back({context, matches.size(), 0});
        matches.push_back({tab, index, id});
        ++pages.back().count;
      }
    }
  }

  template<class Catalog, class List>
  bool materialize(const Catalog& catalog, int index, List& items) const {
    items.clear();
    const auto& page = pages[index];
    for (size_t n = page.first; n < page.first + page.count;) {
      const int tab = matches[n].tab;
      auto it = catalog[tab].begin();
      unsigned pos = 0;
      do {
        const auto& match = matches[n++];
        if (match.position >= catalog[tab].size()) return false;
        std::advance(it, match.position - pos);
        pos = match.position;
        if (static_cast<unsigned>(it->GetItemId()) != match.id) return false;
        items.push_back(*it);
      } while (n < page.first + page.count && matches[n].tab == tab);
    }
    return true;
  }
};
} // namespace shop
