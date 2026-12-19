#include "Settings.h"
#include "Sun.h"
#include "RoPlugin.h"
#include "../../System/GameControl/GameControlApi.h"

#include <algorithm>
#include <cstring>
#include <cmath>
#include <cwchar>
#include <string>
#include <utility>
#include <vector>

namespace enhanced {
  Settings g_settings;
  const RoHostApi* g_host;
  unsigned g_settingsRevision;
  int kSettingCount;
  SettingInfo kSettingInfo[kMaxSettings];
  const char* g_settingPlugins[kMaxSettings];

  namespace {
    struct Binding {
      void (*set)(int, float);
      int localIndex;
      float value, persistent, startup;
    } g_bindings[kMaxSettings];
    float (*g_gray)(const CView&, bool, double);

    float InitialValue(const char* plugin, const SettingInfo& info) {
      if (info.kind == Kind::Amount) return static_cast<float>(g_host->SettingFloat(plugin, info.key));
      if (info.kind == Kind::Toggle) return g_host->SettingBool(plugin, info.key) ? 1.0f : 0.0f;
      const char* value = g_host->SettingString(plugin, info.key);
      for (int i = 0; i < info.count; ++i) {
        if (std::strcmp(value, info.names[i]) == 0) return static_cast<float>(i);
      }
      return 0;
    }
  }

  bool GraphicsCore_RegisterSettings(const char* plugin, const SettingInfo* settings, int count, void (*set)(int, float)) {
    if (!plugin || !settings || !set || count <= 0 || count > kMaxSettings - kSettingCount) return false;
    for (int i = 0; i < kSettingCount; ++i) {
      if (std::strcmp(g_settingPlugins[i], plugin) == 0) return false;
    }
    for (int i = 0; i < count; ++i) {
      const int index = kSettingCount++;
      kSettingInfo[index] = settings[i];
      g_settingPlugins[index] = plugin;
      g_bindings[index] = {set, i};
      SetSetting(index, InitialValue(plugin, settings[i]));
      g_bindings[index].startup = g_savedSettings[index] = GetSetting(index);
    }
    return true;
  }

  float GetSetting(int index) {
    return g_bindings[index].value;
  }

  // /graphics saves all dirty settings together. Never include a GameControl preview in that batch.
  float PersistentSetting(int index) {
    return g_bindings[index].persistent;
  }

  static void PreviewSetting(int index, float value) {
    const SettingInfo& info = kSettingInfo[index];
    const float limit = info.kind == Kind::Amount ? info.max : info.kind == Kind::Choice ? static_cast<float>(info.count - 1) : 1.0f;
    Binding& binding = g_bindings[index];
    binding.value = std::clamp(value, 0.0f, limit);
    binding.set(binding.localIndex, binding.value);
  }

  void SetSetting(int index, float value) {
    PreviewSetting(index, value);
    g_bindings[index].persistent = GetSetting(index);
  }

  namespace {
    using namespace gamecontrol;

    // Bind each registry slot to plain function pointers without changing the panel ABI.
    template<size_t I>
    PanelControl MakeControl() {
      const auto& info = kSettingInfo[I];
      static std::wstring label;
      label.assign(info.label, info.label + std::strlen(info.label));
      PanelControl control{nullptr, ControlKind::Toggle, nullptr, 0, 1,
        [](CGameMode&) { return int(std::round(GetSetting(I) * (kSettingInfo[I].kind == Kind::Amount ? 100 : 1))); },
        [](CGameMode&, int v) { PreviewSetting(I, kSettingInfo[I].kind == Kind::Amount ? v / 100.f : float(v)); }};
      if (info.kind == Kind::Amount) {
        label += L" (%)";
        control.kind = ControlKind::Range;
        control.maximum = int(std::round(info.max * 100));
      } else if (info.kind == Kind::Choice) {
        static std::vector<std::wstring> names(info.count);
        static std::vector<const wchar_t*> choices(info.count);
        for (int j = 0; j < info.count; ++j) {
          names[j].assign(info.names[j], info.names[j] + std::strlen(info.names[j]));
          choices[j] = names[j].c_str();
        }
        control.kind = ControlKind::Choice;
        control.choices = choices.data();
        control.maximum = info.count - 1;
      }
      control.label = label.c_str();
      return control;
    }

    template<size_t... I>
    ExtensionPanel BuildPanel(std::index_sequence<I...>) {
      static PanelControl controls[kMaxSettings + 1];
      constexpr PanelControl (*make[])() = {MakeControl<I>...};
      for (int i = 0; i < kSettingCount; ++i) controls[i] = make[i]();
      controls[kSettingCount] = {L"Restore startup values", ControlKind::Action, nullptr, 0, 0, nullptr,
        [](CGameMode&, int) {
          for (int i = 0; i < kSettingCount; ++i) PreviewSetting(i, g_bindings[i].startup);
        }};
      return {L"Graphics", L"Session previews of /graphics effects. Use /graphics for saved changes.",
              controls, unsigned(kSettingCount + 1), [](CGameMode&, wchar_t* text, unsigned size) {
                int changed = 0;
                for (int i = 0; i < kSettingCount; ++i) changed += GetSetting(i) != PersistentSetting(i);
                swprintf_s(text, size, L"%d effects and settings  |  %d preview overrides", kSettingCount, changed);
              }};
    }
  }

  bool GraphicsCore_RegisterGray(float (*measure)(const CView&, bool, double)) {
    if (g_gray || !measure) return false;
    g_gray = measure;
    return true;
  }

  float MeasureGray(const CView& view, bool continuous, double dt) {
    return g_gray ? g_gray(view, continuous, dt) : 0.0f;
  }

  Weather GraphicsCore_Weather() { return g_settings.weather; }
  float GraphicsCore_WeatherStrength() { return g_settings.weatherStrength; }

  void GraphicsCore_SetWeather(Weather mode, float strength) {
    g_settings.weather = mode;
    g_settings.weatherStrength = strength;
    ++g_settingsRevision;
  }

  bool Settings::PostProcessing() const {
    return sharpen > 0 || diffusion > 0 || vignette > 0 || tiltShift > 0 || gradeMix.active || weatherMix.active || SkyActive();
  }

  bool Settings::Bloom(bool skyRays) const {
    return diffusion > 0 || weatherMix.weight[int(Weather::Sunrise)] > 0 || weatherMix.weight[int(Weather::Sunset)] > 0 || skyRays;
  }

  bool HasGrayProvider() { return g_gray != nullptr; }
}

// Route each preview through its registering plugin's page without moving its MCP binding.
RO_PLUGIN_EXPORT const char* GameControl_ControlOwnerV1(unsigned index) {
  return index < unsigned(enhanced::kSettingCount) ? enhanced::g_settingPlugins[index] : nullptr;
}

RO_PLUGIN_EXPORT void GameControl_RestoreControlV1(unsigned index) {
  using namespace enhanced;
  if (index < unsigned(kSettingCount)) PreviewSetting(index, g_bindings[index].startup);
}

RO_PLUGIN_EXPORT const gamecontrol::ExtensionPanel* GameControl_GetPanelV1() {
  using namespace enhanced;
  if (!kSettingCount) return nullptr;
  static const auto panel = BuildPanel(std::make_index_sequence<kMaxSettings>{});
  return &panel;
}
