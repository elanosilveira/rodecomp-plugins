#pragma once
#include "GraphicsCoreApi.h"

namespace enhanced {
  // One callback per visible STR animation, at its world anchor, before frame publication.
  using SpellCallback = void (*)(int effect, float x, float y, float z, float opacity);
  extern "C" GRAPHICSCORE_API bool GraphicsCore_RegisterSpell(SpellCallback callback);
}
