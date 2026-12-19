#pragma once
#include "GameControlApi.h"

namespace gamecontrol {
  // Export GameControl_GetExtensionV2 alongside the panel getter. Descriptors and strings live for the
  // process lifetime. Callbacks run on the game thread. Return UTF-8 JSON valid until the next call,
  // or set success=false and return plain error text. No allocator-owned objects cross the DLL boundary.
  struct Operation {
    const char* id;
    const char* description;
    Parameter parameters[12];
    const char* (*invoke)(CGameMode&, const char* id, const char* arguments, bool* success);
    const char* fields; // comma-separated columns for datasets, nullptr for actions
  };
  struct ExtensionV2 {
    const Operation* actions;
    unsigned actionCount;
    const Operation* datasets; // arrays of records, or one detail object when given an index
    unsigned datasetCount;
    const char* (*status)(CGameMode&);
  };
  using GetExtensionV2 = const ExtensionV2* (*)();
}
