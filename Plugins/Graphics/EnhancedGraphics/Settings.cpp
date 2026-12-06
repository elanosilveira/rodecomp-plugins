#include "Settings.h"

#include "RoPlugin.h"

#include <algorithm>
#include <cstring>

namespace enhanced {
  Settings g_settings;
  const RoHostApi* g_host;
  unsigned g_settingsRevision;

  namespace {
    const char* const kGrades[] = {"Off", "Cinematic", "Vivid", "Warm", "Cold", "Noir", "Vintage"};
    const char* const kWeathers[] = {"Off", "Sunny", "Sunrise", "Sunset", "Overcast", "Fog", "Rain", "Snow", "Night", "Moonlight"};
    const char* const kGrays[] = {"Off", "Always", "WhenDead"};

    enum Index { kGrade = 4, kWeather = 6, kGray = 8, kSmoothAnimations = 12, kSmoothSprites = 13 };

    // The Amount settings' fields, by index.
    float Settings::* const kAmounts[kSettingCount] = {
      &Settings::sharpen, &Settings::diffusion,       &Settings::vignette, &Settings::tiltShift, nullptr,
      &Settings::gradeStrength, nullptr,             &Settings::weatherStrength, nullptr, &Settings::shadows,
      &Settings::shadowSoftness, &Settings::water,   nullptr,             nullptr,
    };
  }

  const SettingInfo kSettingInfo[kSettingCount] = {
    {"Sharpen", "Sharpening", Kind::Amount, 1.0f, 0.05f, nullptr, 0},
    {"LightDiffusion", "Light diffusion", Kind::Amount, 1.0f, 0.05f, nullptr, 0},
    {"Vignette", "Vignette", Kind::Amount, 1.0f, 0.05f, nullptr, 0},
    {"TiltShift", "Tilt-shift", Kind::Amount, 1.0f, 0.05f, nullptr, 0},
    {"Grade", "Colour grade", Kind::Choice, 0.0f, 0.0f, kGrades, 7},
    {"GradeStrength", "Colour grade strength", Kind::Amount, 1.0f, 0.05f, nullptr, 0},
    {"Weather", "Weather / time of day", Kind::Choice, 0.0f, 0.0f, kWeathers, 10},
    {"WeatherStrength", "Weather strength", Kind::Amount, 1.0f, 0.05f, nullptr, 0},
    {"Gray", "Grey screen", Kind::Choice, 0.0f, 0.0f, kGrays, 3},
    {"Shadows", "Shadows", Kind::Amount, 1.0f, 0.05f, nullptr, 0},
    {"ShadowSoftness", "Shadow softness", Kind::Amount, 2.0f, 0.1f, nullptr, 0},
    {"Water", "Water", Kind::Amount, 1.0f, 0.05f, nullptr, 0},
    {"SmoothAnimations", "Smooth map animations", Kind::Toggle, 0.0f, 0.0f, nullptr, 0},
    {"SmoothSprites", "Smooth monster animations", Kind::Toggle, 0.0f, 0.0f, nullptr, 0},
  };

  float GetSetting(const Settings& s, int index) {
    if (kAmounts[index]) return s.*kAmounts[index];
    switch (index) {
      case kGrade: return static_cast<float>(s.grade);
      case kWeather: return static_cast<float>(s.weather);
      case kGray: return static_cast<float>(s.gray);
      case kSmoothAnimations: return s.smoothAnimations ? 1.0f : 0.0f;
      default: return s.smoothSprites ? 1.0f : 0.0f;
    }
  }

  void SetSetting(Settings& s, int index, float value) {
    const SettingInfo& info = kSettingInfo[index];
    if (kAmounts[index]) {
      s.*kAmounts[index] = std::clamp(value, 0.0f, info.max);
      return;
    }
    const int choice = info.kind == Kind::Choice ? std::clamp(static_cast<int>(value + 0.5f), 0, info.count - 1) : 0;
    switch (index) {
      case kGrade: s.grade = static_cast<Grade>(choice); break;
      case kWeather: s.weather = static_cast<Weather>(choice); break;
      case kGray: s.gray = static_cast<Gray>(choice); break;
      case kSmoothAnimations: s.smoothAnimations = value >= 0.5f; break;
      default: s.smoothSprites = value >= 0.5f; break;
    }
  }

  bool Settings::PostProcessing() const {
    return sharpen > 0.0f || diffusion > 0.0f || vignette > 0.0f || tiltShift > 0.0f || (grade != Grade::Off && gradeStrength > 0.0f) ||
           (weather != Weather::Off && weatherStrength > 0.0f) || gray != Gray::Off;
  }

  bool Settings::Bloom() const {
    return diffusion > 0.0f || (weatherStrength > 0.0f && (weather == Weather::Sunrise || weather == Weather::Sunset));
  }

  void ReadSettings(const RoHostApi* host) {
    g_host = host;
    for (int i = 0; i < kSettingCount; ++i) {
      const SettingInfo& info = kSettingInfo[i];
      float value = 0.0f;
      if (info.kind == Kind::Amount) {
        value = static_cast<float>(host->SettingFloat(kName, info.key));
      } else if (info.kind == Kind::Toggle) {
        value = host->SettingBool(kName, info.key) ? 1.0f : 0.0f;
      } else {
        const char* name = host->SettingString(kName, info.key);
        for (int choice = 0; choice < info.count; ++choice) {
          if (std::strcmp(name, info.names[choice]) == 0) value = static_cast<float>(choice);
        }
      }
      SetSetting(g_settings, i, value);
    }
  }

  void LogSettings() {
    const Settings& s = g_settings;
    g_host->Log("%s: sharpen %.2f, diffusion %.2f, vignette %.2f, tilt-shift %.2f, grade %s, weather %s, gray %s, shadows %.2f "
                "(softness %.2f), water %.2f, smooth animations %s, smooth sprites %s",
                kName, s.sharpen, s.diffusion, s.vignette, s.tiltShift, kGrades[static_cast<int>(s.grade)],
                kWeathers[static_cast<int>(s.weather)], kGrays[static_cast<int>(s.gray)], s.shadows, s.shadowSoftness, s.water,
                s.smoothAnimations ? "on" : "off", s.smoothSprites ? "on" : "off");
  }
}
