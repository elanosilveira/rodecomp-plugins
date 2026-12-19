#pragma once
// Frame capture for each renderer. The game's own DirectX 9 and DirectX 7 renderers are read in their Present (the
// finished back buffer, interface included); plugin renderers (DirectX 12, Vulkan, OpenGL) after it, in Plugin.cpp.
#include "RoPlugin.h"

namespace recorder {
  // Set by the native Present hooks when they presented a frame; Plugin.cpp clears it once per frame, so it knows the
  // frame came from a native renderer and needs no plugin renderer readback.
  extern bool g_nativePresented;

  bool InstallCaptureDX9(const RoHostApi* host);
  // DirectX 9 copies the back buffer on the GPU and reads it back two frames later: before a recording stops, the
  // frames still on the way are read (game thread).
  void FlushDX9();

  bool InstallCaptureDX7(const RoHostApi* host);
}
