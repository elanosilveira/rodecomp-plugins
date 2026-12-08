#pragma once
// Standalone build: ReShade's hooking layer is not used (RESHADE_ADDON == 0). Nothing in this process is hooked by
// it, so every function is "not hooked" and is called directly.
namespace reshade::hooks {
  template <class T> inline bool is_hooked(T) { return false; }
  template <class T, class U> inline T call(U, T original) { return original; }
}
