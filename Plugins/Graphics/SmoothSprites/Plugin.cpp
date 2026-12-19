#include "RoPlugin.h"
#include "GraphicsCoreApi.h"
#include "SpriteInterpolation.h"

namespace enhanced {
  bool g_smoothSprites;
}

RO_PLUGIN_EXPORT bool RoPlugin_Init(const RoHostApi* host) {
  using namespace enhanced;
  static constexpr SettingInfo setting{"SmoothSprites", "Smooth character and monster animations", Kind::Toggle, 0.0f, 0.0f, nullptr, 0};
  return InstallSpriteInterpolation(host) && GraphicsCore_RegisterCleanup(ForgetSpriteInterpolation) &&
         GraphicsCore_RegisterSettings(kName, &setting, 1, [](int, float value) { g_smoothSprites = value >= 0.5f; });
}
