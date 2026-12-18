#include "RoPlugin.h"

#include "Precipitation.h"

#include <iterator>

RO_PLUGIN_EXPORT const wchar_t* GameControl_PageV1() { return L"Sky & Weather"; }

namespace enhanced {
  Weather g_weather = Weather::Off;
  float g_weatherStrength;

  namespace {
    constexpr const char* kName = "WeatherEffects";
    constexpr const char* kWeathers[] = {"Off", "Sunny", "Sunrise", "Sunset", "Overcast", "Fog", "Rain", "Snow", "Night", "Moonlight"};
    constexpr SettingInfo kSettings[] = {
      {"Weather", "Weather / time of day", Kind::Choice, 0.0f, 0.0f, kWeathers, std::size(kWeathers)},
      {"WeatherStrength", "Weather strength", Kind::Amount, 1.0f, 0.05f, nullptr, 0},
    };

    void SetWeather(int index, float value) {
      if (index == 0) g_weather = static_cast<Weather>(static_cast<int>(value));
      else g_weatherStrength = value;
      GraphicsCore_SetWeather(g_weather, g_weatherStrength);
    }
  }
}

RO_PLUGIN_EXPORT bool RoPlugin_Init(const RoHostApi*) {
  using namespace enhanced;
  return GraphicsCore_RegisterCleanup(ForgetPrecipitation) && GraphicsCore_RegisterWeather(DrawPrecipitation) &&
         GraphicsCore_RegisterSettings(kName, kSettings, std::size(kSettings), SetWeather);
}
