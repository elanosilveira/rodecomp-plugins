#pragma once

#include <algorithm>
#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

namespace shop {
inline bool number(std::string_view text, unsigned limit, unsigned& out) {
  out = 0;
  if (text.empty()) return false;
  for (char c : text) {
    if (c < '0' || c > '9' || out > limit / 10 ||
        (out == limit / 10 && unsigned(c - '0') > limit % 10)) return false;
    out = out * 10 + (c - '0');
  }
  return true;
}

inline bool validOrder(const std::vector<long long>& order) {
  if (order.empty() || order.size() > 10) return false;
  unsigned used = 0;
  for (auto id : order) {
    if (id < 0 || id >= 10 || (used & (1u << id))) return false;
    used |= 1u << id;
  }
  return true;
}

inline int tabWidth(int count) { return count == 10 ? 50 : 56; }
inline int tabX(int index, int count) {
  return count == 1 ? 240 : 8 + (520 - tabWidth(count)) * index / (count - 1);
}
} // namespace shop
