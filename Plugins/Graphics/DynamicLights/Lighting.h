#pragma once
#include "RoPlugin.h"

namespace lighting {
  inline constexpr const char* kName = "DynamicLights";
  bool InstallActors(const RoHostApi* host);
  bool InstallSpells(const RoHostApi* host);
  void AddActor(float x, float y, float z, float halfWidth, float height);
  void AddLight(float x, float y, float z, float radius, float red, float green, float blue);
}
