// DirectX 7 part of VSync: d3d.h (DirectX 7) and d3d9.h cannot share a file.
#ifndef RAGEXE_PLUGIN_VSYNC_VSYNCDX7_H
#define RAGEXE_PLUGIN_VSYNC_VSYNCDX7_H

struct RoHostApi;

// Hooks DeviceOwnerDX7::Present so it never waits for the vertical blank.
bool InstallVSyncOffDX7(const RoHostApi* host, const char* plugin);

#endif
