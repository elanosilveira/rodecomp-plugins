#pragma once
#include "RoPlugin.h"

namespace impact {
  constexpr const char* kName = "CombatImpact";
  bool InstallSpells(const RoHostApi* host);
  void AddSpell(float x, float y, float z, float radius, float opacity);
}
