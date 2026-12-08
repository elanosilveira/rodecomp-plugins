#pragma once
// Standalone build: ReShade's log sink replaced by a no-op with the same call shape.
#include <cassert>
#include <cinttypes>
#include <string>
namespace reshade::log {
  enum class level { error = 1, warning = 2, info = 3, debug = 4 };
  inline void message(level, const char*, ...) {}
  template <class T> inline std::string iid_to_string(const T&) { return {}; }
  inline std::string hr_to_string(long) { return {}; }
}
