#pragma once

#include <windows.h>

namespace recorder {
  enum class ToolbarAction { Record, Pause, Cancel, Select, Delay, Audio, Cursor, Settings, Close };
  void ToolbarCommand(ToolbarAction action, int value = 0);

  // Game thread. screenArea is the capture rectangle in desktop coordinates.
  void SyncToolbar(HWND game, RECT screenArea, bool recording, bool paused, int countdown, int delay, bool audio, bool cursor);
  void CloseToolbar();
}
