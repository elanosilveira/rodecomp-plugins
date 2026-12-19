#include "RoPlugin.h"
#include "GraphicsCoreApi.h"
#include "Animation.h"

namespace enhanced {
  bool g_smoothAnimations;
}

RO_PLUGIN_EXPORT bool RoPlugin_Init(const RoHostApi* host) {
  using namespace enhanced;
  static constexpr SettingInfo setting{"SmoothAnimations", "Smooth map animations", Kind::Toggle, 0.0f, 0.0f, nullptr, 0};
  return InstallAnimation(host) &&
         GraphicsCore_RegisterSettings(kName, &setting, 1, [](int, float value) { g_smoothAnimations = value >= 0.5f; });
}
