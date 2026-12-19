#pragma once
// Standalone build: ReShade's DLL resources are not shipped. Only the ids of the mipmap-generation compute shaders are
// referenced (d3d12_impl_device.cpp, opengl_impl_device.cpp), which ReShadeGlue.cpp answers.
#define IDR_MIPMAP_CS 0
#define IDR_MIPMAP_CS_GLSL 1
