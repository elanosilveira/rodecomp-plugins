#pragma once
// Standalone build: ReShade's DLL resources are not shipped. Only the id of the mipmap-generation compute shader is
// referenced (d3d12_impl_device.cpp), which dll_resources.cpp answers with an empty resource.
#define IDR_MIPMAP_CS 0
