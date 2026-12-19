#pragma once
#ifdef GAMECONTROL_EXPORTS
#define GAMECONTROL_API __declspec(dllexport)
#else
#define GAMECONTROL_API __declspec(dllimport)
#endif

#include <cmath>

class CGameMode;
namespace gamecontrol {
  struct Parameter {
    const char* name;
    const char* type; // integer (nonnegative), signed, boolean, string, array or object
    const char* description;
    bool optional = false;
  };


  // Process-lifetime UTF-16 descriptors, registered at init. Callbacks run on
  // the game thread only, with a ready world. No UI or JSON objects cross DLLs.
  enum class ControlKind { Choice, Toggle, Range, Action, Time }; // Time: minutes 0..1439
  struct PanelControl {
    const wchar_t* label;
    ControlKind kind;
    const wchar_t* const* choices; // Choice: values 0..maximum, inclusive
    int minimum, maximum;
    int (*read)(CGameMode&);
    void (*apply)(CGameMode&, int);
  };
  struct ExtensionPanel {
    const wchar_t* title;
    const wchar_t* description;
    const PanelControl* controls;
    unsigned count;
    void (*status)(CGameMode&, wchar_t* buffer, unsigned capacity);
  };
  extern "C" GAMECONTROL_API bool GameControl_RegisterPanel(const ExtensionPanel* panel);
  extern "C" GAMECONTROL_API bool GameControl_PanelVisible(const ExtensionPanel* panel);
  // Game thread: show the palette on the provider's page, without activating a second window.
  extern "C" GAMECONTROL_API bool GameControl_ShowPanel(const ExtensionPanel* panel);

  // Optional providers export this getter instead of importing GameControl.
  // Called on first open, after plugin initialisation, regardless of load order.
  using GetPanel = const ExtensionPanel* (*)();
  inline constexpr char kPanelExport[] = "GameControl_GetPanelV1";

  // Optional, exported by the module that owns a panel. saved=false: a UTF-8 JSON
  // object of plugin.toml setting keys to values ("{}" for nothing to keep); the
  // text stays valid until the next call. saved=true: those values were written.
  using PanelSettings = const char* (*)(bool saved);
  inline constexpr char kSettingsExport[] = "GameControl_PanelSettingsV1";

  // Header only. Call once per frame on the thread that uses the value: it
  // approaches `target` exponentially (95% after 3 * tau) and snaps on first use.
  struct Eased {
    float value = 0;
    unsigned long long at = 0;
    float Step(float target, unsigned long long nowMs, float tau = 0.25f) {
      if (!at) { at = nowMs; return value = target; }
      const float dt = static_cast<float>(nowMs - at) * 0.001f;
      at = nowMs;
      value += (target - value) * (1.0f - std::exp(-dt / tau));
      if (std::fabs(target - value) < 1e-4f) value = target;
      return value;
    }
  };
}
