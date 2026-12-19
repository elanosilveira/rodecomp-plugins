#pragma once

#include <windows.h>

namespace recorder {
  struct Area;

  // Game thread. The recorder owns the configured area; a clip can temporarily override it.
  void SetArea(Area area);
  void SelectArea(HWND game, int width, int height, const Area& area);
  void SyncAreaOverlay(HWND game, int width, int height, const Area& area, bool recording);
  bool Selecting();
  bool OutlineBounds(RECT& screenArea);
  void CloseAreaOverlay();
}
