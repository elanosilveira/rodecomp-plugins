// Every client computes the same hour from UTC. RealTime follows daylight in a fixed time zone; Cycle counts
// DayMinutes-long days from 1970-01-01. The sun's elevation sets the light, sky and shadows together.
// Skylight adds weather-dependent scattering through the same GraphicsCore sky callback.
#include "GraphicsCoreApi.h"
#include "../../System/GameControl/GameControlApi.h"
#include "RoPlugin.h"

#include "Client/Mode/CGameMode.h"
#include "Client/Mode/ModeMgr.h"

#include <windows.h>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <type_traits>

namespace daynight {
  namespace {
    using enhanced::DayLook;
    constexpr const char* kName = "DayNightCycle";
    constexpr float kPi = 3.14159265f;
    constexpr float kDegree = kPi / 180.0f;

    enum class SummerTime { None, Europe, NorthAmerica };

    struct {
      bool realTime;
      int dayMinutes;
      int fixedMinutes = -1;  // Fixed: the visual hour never moves
      bool manual;            // ManualSun: light from azimuth/elevation instead of the hour's sun
      int azimuth, elevation;
      float utcOffset;  // hours
      SummerTime summer;
      float latitude, longitude;  // degrees: where RealTime's sunrise and sunset are taken
    } g_config;

    static_assert(std::is_trivially_copyable_v<DayLook> && sizeof(DayLook) % sizeof(float) == 0);
    constexpr int kLookFloats = sizeof(DayLook) / sizeof(float);

    struct DayKey {
      float elevation;  // degrees
      DayLook look;
    };

    // The key moments. Warmth goes into the highlights while the sun is low; the shade stays cooler than the light,
    // blue-grey rather than violet; the evening is more orange than the pinker morning; the night is silvery, with
    // its blue in the dark tones; the day is a little under the game's light.
    constexpr DayLook kNight{{.41f, .485f, .565f}, {1, 1, 1}, .91f, -.06f, 1, {.47f, .50f, .55f}, {.50f, .51f, .53f}, .16f,
                             .11f, {.10f, .15f, .21f}, 0, .5f, {.12f, .19f, .27f}, {.62f, .73f, .84f}};
    constexpr DayLook kBlueHour{{.53f, .59f, .68f}, {1, 1, 1}, .91f, -.03f, 1, {.47f, .50f, .56f}, {.52f, .50f, .53f}, .14f,
                                .11f, {.20f, .24f, .33f}, 0, .5f, {.27f, .32f, .44f}, {.66f, .68f, .77f}};
    constexpr DayLook kDawn{{.64f, .60f, .68f}, {1.0f, .96f, .98f}, .88f, .06f, 1.03f, {.44f, .46f, .58f}, {.66f, .54f, .56f}, .30f,
                            .12f, {.80f, .62f, .66f}, .20f, .16f, {.70f, .55f, .60f}, {1.0f, .70f, .65f}};
    constexpr DayLook kTwilight{{.58f, .54f, .64f}, {.98f, .94f, 1.0f}, .85f, .08f, 1.04f, {.44f, .42f, .58f}, {.62f, .50f, .52f}, .30f,
                                .12f, {.45f, .30f, .45f}, 0, .84f, {.45f, .32f, .48f}, {.80f, .50f, .50f}};
    // Blue skylight fills the shade; reserve amber for the sun and the bright end of the grade.
    constexpr DayLook kDusk{{.64f, .68f, .78f}, {1.0f, 1.0f, 1.0f}, .98f, .09f, 1.0f, {.39f, .51f, .66f}, {.70f, .60f, .42f}, .40f,
                            .08f, {.62f, .69f, .84f}, .38f, .84f, {.49f, .65f, .89f}, {1.0f, .74f, .40f}};
    constexpr DayLook kLowMorning{{.81f, .72f, .66f}, {1.02f, .99f, .97f}, 1.0f, .12f, 1.0f, {.42f, .44f, .56f}, {.72f, .58f, .50f}, .40f,
                                  .10f, {1.0f, .80f, .65f}, .80f, .16f, {.95f, .72f, .60f}, {1.0f, .78f, .60f}};
    constexpr DayLook kLowEvening{{.85f, .83f, .80f}, {1.02f, 1.f, .98f}, 1.04f, .12f, 1.0f, {.39f, .51f, .63f}, {.74f, .62f, .39f}, .43f,
                                  .08f, {.78f, .76f, .74f}, .58f, .84f, {.60f, .74f, .91f}, {1.0f, .79f, .48f}};
    constexpr DayLook kGoldenMorning{{.88f, .84f, .79f}, {1.02f, 1.0f, .97f}, 1.05f, .12f, .99f, {.44f, .48f, .54f}, {.62f, .56f, .48f}, .25f,
                                     .05f, {1.0f, .90f, .80f}, .30f, .16f, {.75f, .80f, .90f}, {1.0f, .88f, .72f}};
    constexpr DayLook kGoldenEvening{{1.0f, .95f, .88f}, {1.04f, 1.0f, .94f}, 1.10f, .14f, .98f, {.44f, .46f, .54f}, {.66f, .56f, .44f}, .30f,
                                     .06f, {1.0f, .80f, .60f}, .40f, .84f, {.80f, .78f, .80f}, {1.0f, .85f, .65f}};
    constexpr DayLook kDay{{.96f, .96f, .96f}, {1, 1, 1}, 1.05f, .08f, 1.0f, {.5f, .5f, .5f}, {.5f, .5f, .5f}, 0,
                           0, {0, 0, 0}, 0, .5f, {.62f, .78f, .95f}, {1, .95f, .85f}};

    // Morning and evening differ near the horizon and meet at noon and midnight, where their keys are the same.
    constexpr DayKey kMorning[] = {{-90, kNight}, {-12, kNight}, {-6, kBlueHour}, {-1, kDawn}, {4, kLowMorning},
                                   {14, kGoldenMorning}, {28, kDay}, {90, kDay}};
    constexpr DayKey kEvening[] = {{-90, kNight}, {-12, kNight}, {-6, kBlueHour}, {-2.5f, kTwilight}, {1, kDusk}, {5, kLowEvening},
                                   {14, kGoldenEvening}, {28, kDay}, {90, kDay}};

    float Smooth(float edge0, float edge1, float x) {
      const float t = std::clamp((x - edge0) / (edge1 - edge0), 0.0f, 1.0f);
      return t * t * (3.0f - 2.0f * t);
    }

    void Lerp(DayLook& out, const DayLook& a, const DayLook& b, float t) {
      const auto* fa = reinterpret_cast<const float*>(&a);
      const auto* fb = reinterpret_cast<const float*>(&b);
      auto* fo = reinterpret_cast<float*>(&out);
      for (int i = 0; i < kLookFloats; ++i) fo[i] = fa[i] + (fb[i] - fa[i]) * t;
    }

    template <std::size_t N>
    DayLook Blend(const DayKey (&keys)[N], float elevation) {
      std::size_t k = 1;
      while (k + 1 < N && elevation > keys[k].elevation) ++k;
      DayLook out;
      Lerp(out, keys[k - 1].look, keys[k].look, Smooth(keys[k - 1].elevation, keys[k].elevation, elevation));
      return out;
    }

    // Days since 1970-01-01 of a proleptic Gregorian date (Howard Hinnant's days_from_civil).
    long long DaysFromCivil(long long y, unsigned m, unsigned d) {
      y -= m <= 2;
      const long long era = (y >= 0 ? y : y - 399) / 400;
      const unsigned yoe = static_cast<unsigned>(y - era * 400);
      const unsigned doy = (153 * (m + (m > 2 ? -3 : 9)) + 2) / 5 + d - 1;
      const unsigned doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
      return era * 146097 + static_cast<long long>(doe) - 719468;
    }

    void CivilFromDays(long long z, int& y, unsigned& m, unsigned& d) {
      z += 719468;
      const long long era = (z >= 0 ? z : z - 146096) / 146097;
      const unsigned doe = static_cast<unsigned>(z - era * 146097);
      const unsigned yoe = (doe - doe / 1460 + doe / 36524 - doe / 146096) / 365;
      const unsigned doy = doe - (365 * yoe + yoe / 4 - yoe / 100);
      const unsigned mp = (5 * doy + 2) / 153;
      d = doy - (153 * mp + 2) / 5 + 1;
      m = mp < 10 ? mp + 3 : mp - 9;
      y = static_cast<int>(yoe + era * 400 + (m <= 2));
    }

    // Day (days since 1970) of the n-th (1-based; 5 = last) given weekday (0 Sunday) of a month.
    long long NthWeekday(int year, unsigned month, int n, int weekday) {
      if (n == 5) {
        const long long last = DaysFromCivil(month == 12 ? year + 1 : year, month == 12 ? 1 : month + 1, 1) - 1;
        const int lastWeekday = static_cast<int>(((last + 4) % 7 + 7) % 7);  // 1970-01-01 was a Thursday
        return last - ((lastWeekday - weekday + 7) % 7);
      }
      const long long first = DaysFromCivil(year, month, 1);
      const int firstWeekday = static_cast<int>(((first + 4) % 7 + 7) % 7);
      return first + (weekday - firstWeekday + 7) % 7 + (n - 1) * 7;
    }

    double UtcSeconds() {
      FILETIME time;
      GetSystemTimeAsFileTime(&time);
      const unsigned long long ticks = (static_cast<unsigned long long>(time.dwHighDateTime) << 32) | time.dwLowDateTime;
      return static_cast<double>(ticks - 116444736000000000ull) / 1e7;
    }

    // The time zone's offset from UTC at `utc`, summer time included, in hours.
    double ZoneOffset(double utc) {
      double offset = g_config.utcOffset;
      if (g_config.summer == SummerTime::None) return offset;
      int year;
      unsigned month, day;
      CivilFromDays(static_cast<long long>(std::floor(utc / 86400.0)), year, month, day);
      double start, end;  // UTC seconds
      if (g_config.summer == SummerTime::Europe) {
        // Last Sunday of March to last Sunday of October, 01:00 UTC.
        start = NthWeekday(year, 3, 5, 0) * 86400.0 + 3600.0;
        end = NthWeekday(year, 10, 5, 0) * 86400.0 + 3600.0;
      } else {
        // Second Sunday of March to first Sunday of November, 02:00 local time.
        start = NthWeekday(year, 3, 2, 0) * 86400.0 + (2.0 - offset) * 3600.0;
        end = NthWeekday(year, 11, 1, 0) * 86400.0 + (1.0 - offset) * 3600.0;
      }
      return utc >= start && utc < end ? offset + 1.0 : offset;
    }

    // RealTime: the hour on the zone's clock, with today's real daylight span mapped onto the look's summer day
    // (sunrise about 05:00, sunset about 19:00), so a December evening is night at 18:00 and a June evening still
    // dusk at 21:30.
    float RealHour(double utc) {
      const double zone = ZoneOffset(utc);
      const double local = utc + zone * 3600.0;
      const double hour = std::fmod(local, 86400.0) / 3600.0;
      int year;
      unsigned month, day;
      CivilFromDays(static_cast<long long>(std::floor(local / 86400.0)), year, month, day);
      const double dayOfYear = static_cast<double>(DaysFromCivil(year, month, day) - DaysFromCivil(year, 1, 1) + 1);
      const double declination = 23.44 * kDegree * std::sin(2.0 * kPi * (284.0 + dayOfYear) / 365.0);
      const double latitude = g_config.latitude * kDegree;
      const double cosH = (std::sin(-0.833 * kDegree) - std::sin(latitude) * std::sin(declination)) / (std::cos(latitude) * std::cos(declination));
      const double halfDay = std::acos(std::clamp(cosH, -1.0, 1.0)) / kDegree / 15.0;  // hours
      const double noon = 12.0 + zone - g_config.longitude / 15.0;
      const double sunrise = noon - halfDay, sunset = noon + halfDay;
      // Hours since sunrise, onto 05:00-19:00 by day and 19:00-05:00 by night.
      double since = std::fmod(hour - sunrise + 48.0, 24.0);
      const double daylight = sunset - sunrise;
      double visual;
      if (daylight >= 24.0) {
        visual = 5.0 + since * 14.0 / 24.0;
      } else if (daylight <= 0.0) {
        visual = 19.0 + since * 10.0 / 24.0;
      } else if (since < daylight) {
        visual = 5.0 + since * 14.0 / daylight;
      } else {
        visual = 19.0 + (since - daylight) * 10.0 / (24.0 - daylight);
      }
      return static_cast<float>(std::fmod(visual, 24.0));
    }

    float CurrentHour() {
      if (g_config.fixedMinutes >= 0) return g_config.fixedMinutes / 60.0f;
      const double utc = UtcSeconds();
      if (g_config.realTime) return RealHour(utc);
      const double day = g_config.dayMinutes * 60.0;
      return static_cast<float>(std::fmod(utc, day) / day * 24.0);
    }

    // Towards the sun at `hour` (the moon, opposite, below the horizon); returns sin(elevation).
    float SunAt(float hour, float towards[3]) {
      // A fixed summer sky: latitude 45, declination 15, so the noon sun stands about 60 degrees up. The noon sun is
      // where the map's own light comes from, so each map keeps its designed light at midday.
      constexpr float latitude = 45.0f * kDegree, declination = 15.0f * kDegree;
      float south[2] = {towards[0], towards[2]};
      float length = std::sqrt(south[0] * south[0] + south[1] * south[1]);
      if (length < 1e-4f) south[0] = 0.0f, south[1] = 1.0f, length = 1.0f;
      south[0] /= length, south[1] /= length;
      const float west[2] = {south[1], -south[0]};
      const float angle = (hour - 12.0f) / 24.0f * 2.0f * kPi;
      const float up = std::cos(latitude) * std::cos(declination) * std::cos(angle) + std::sin(latitude) * std::sin(declination);
      const float toSouth = std::sin(latitude) * std::cos(declination) * std::cos(angle) - std::cos(latitude) * std::sin(declination);
      const float toWest = std::cos(declination) * std::sin(angle);
      const float sign = up >= 0.0f ? 1.0f : -1.0f;
      towards[0] = sign * (south[0] * toSouth + west[0] * toWest);
      towards[1] = -sign * up;
      towards[2] = sign * (south[1] * toSouth + west[1] * toWest);
      return up;
    }

    // Scattered light outlasts the direct sun. Keep reflected sky and the distant veil on the same
    // palette, but let the upper sky go blue before the last warm light leaves the horizon.
    void Scatter(enhanced::SkyFrame& sky, float elevation, float hour, float amount) {
      using namespace enhanced;
      float cloud = 0.0f;
      switch (GraphicsCore_Weather()) {
        case Weather::Rain: case Weather::Fog: case Weather::Overcast: case Weather::Snow:
          cloud = std::clamp(GraphicsCore_WeatherStrength(), 0.0f, 1.0f);
          break;
        default: break;
      }
      const float daylight = Smooth(-6, 12, elevation);
      const float horizon = Smooth(-9, 0, elevation) * (1 - Smooth(2, 22, elevation)) * (1 - cloud);
      const float blue = Smooth(-15, -6, elevation) * (1 - Smooth(-5, 6, elevation));
      const float warmth = hour < 12 ? 0.75f : 1.0f;
      const float glow = horizon * warmth;
      const float air[] = {0.11f + 0.60f * daylight + 0.58f * glow,
                           0.18f + 0.66f * daylight + 0.16f * glow + 0.06f * blue,
                           0.32f + 0.64f * daylight + 0.21f * blue};
      auto& look = sky.look;
      for (int i = 0; i < 3; ++i) {
        const float haze = std::min(1.0f, air[i]);
        look.veilColor[i] += amount * 0.55f * (haze - look.veilColor[i]);
        look.sky[i] += amount * 0.42f * (haze - look.sky[i]);
        look.sun[i] += amount * cloud * 0.6f * (look.sky[i] - look.sun[i]);
        look.splitShadows[i] += amount * 0.16f * (look.sky[i] - 0.5f) * (1.f - horizon);
      }
      look.light[0] += amount * (0.055f * glow - 0.025f * blue);
      look.light[1] += amount * 0.018f * blue;
      look.light[2] += amount * (0.065f * blue + 0.022f * daylight);
      look.split += amount * (0.10f + 0.10f * blue);
      look.veil += amount * (0.035f * daylight + 0.055f * horizon + 0.025f * blue);
      look.rays *= 1 - amount * cloud;
      sky.shadowScale *= 1 - amount * cloud * 0.64f;
    }

    // The panel's preview. preset 0 follows the configured mode; manual starts as configured.
    struct Preview {
      int preset = 0, minutes = 720, azimuth = 0, elevation = 30;
      bool manual = false;
      int skylight = 0;
    } preview, saved;
    bool configured;
    float visualHour;
    constexpr const wchar_t* presets[] = {L"Configured",L"Dawn",L"Noon",L"Sunset",L"Night",L"Custom"};
    constexpr int hours[] = {0,5,12,19,0};
    using gamecontrol::ControlKind;
    const gamecontrol::PanelControl controls[] = {
      {L"Outdoor light",ControlKind::Choice,presets,0,5,
       [](CGameMode&){return preview.preset;}, [](CGameMode&,int i){
         preview.preset=i;
         preview.manual=false;
         if(i>0 && i<5) preview.minutes=60*hours[i];
       }},
      {L"Time of day",ControlKind::Time,nullptr,0,1439,
       [](CGameMode&){return preview.preset || !configured?preview.minutes:int(visualHour*60)%1440;},
       [](CGameMode&,int v){preview.preset=5;preview.minutes=v;}},
      {L"Atmospheric light (%)",ControlKind::Range,nullptr,0,100,
       [](CGameMode&){return preview.skylight;}, [](CGameMode&,int v){preview.skylight=v;}},
      {L"Manual light direction",ControlKind::Toggle,nullptr,0,1,
       [](CGameMode&){return int(preview.manual);}, [](CGameMode&,int v){preview.manual=v!=0;}},
      {L"Azimuth (degrees from +Z)",ControlKind::Range,nullptr,0,359,
       [](CGameMode&){return preview.azimuth;}, [](CGameMode&,int v){preview.azimuth=v;preview.manual=true;}},
      {L"Elevation (degrees)",ControlKind::Range,nullptr,1,89,
       [](CGameMode&){return preview.elevation;}, [](CGameMode&,int v){preview.elevation=v;preview.manual=true;}},
      {L"Restore saved sky",ControlKind::Action,nullptr,0,0,nullptr,[](CGameMode&,int){preview=saved;}},
    };
    const gamecontrol::ExtensionPanel panel={L"Sky",L"Outdoor maps. Changes fade in; Save keeps the time, light and atmosphere.",controls,unsigned(std::size(controls)),
      [](CGameMode& game,wchar_t* text,unsigned size){
        if(!game.canRotateView) swprintf_s(text,size,L"Indoor map: original lighting");
        else if(!configured && !preview.preset && !preview.manual) swprintf_s(text,size,L"Map lighting");
        else {
          float light[3]; enhanced::GraphicsCore_SunTowards(light,-0.55f);
          const int minutes=preview.preset?preview.minutes:int(visualHour*60)%1440;
          swprintf_s(text,size,L"%02d:%02d  |  Shadow direction %.2f, %.2f, %.2f",minutes/60,minutes%60,light[0],light[1],light[2]);
        }
      }};

    // Shown values ease towards the target over about half a second, so a preset or a slider fades instead of
    // jumping. A frame after a gap (another map, indoors, the first one) starts at the target.
    struct {
      enhanced::SkyFrame frame;
      ULONGLONG at;
    } g_shown;

    void Ease(enhanced::SkyFrame& sky) {
      const ULONGLONG now = GetTickCount64();
      const ULONGLONG gap = now - g_shown.at;
      g_shown.at = now;
      if (gap > 1000) {
        g_shown.frame = sky;
        return;
      }
      const float k = 1.0f - std::exp(-static_cast<float>(gap) / 180.0f);
      auto& shown = g_shown.frame;
      const auto* to = reinterpret_cast<const float*>(&sky.look);
      auto* look = reinterpret_cast<float*>(&shown.look);
      for (int i = 0; i < kLookFloats; ++i) look[i] += (to[i] - look[i]) * k;
      // Nearly opposite directions cannot be eased by normalizing the running average: it can
      // stick at the old horizon. Exchange sun and moon while their shadow is faded out.
      if (shown.towards[0] * sky.towards[0] + shown.towards[1] * sky.towards[1] +
          shown.towards[2] * sky.towards[2] < -0.98f && !preview.manual) {
        std::copy_n(sky.towards, 3, shown.towards);
        shown.shadowScale = 0;
      }
      float length = 0;
      for (int i = 0; i < 3; ++i) {
        shown.towards[i] += (sky.towards[i] - shown.towards[i]) * k;
        length += shown.towards[i] * shown.towards[i];
      }
      length = std::sqrt(length);
      if (length > 1e-4f) for (float& v : shown.towards) v /= length;
      else std::copy_n(sky.towards, 3, shown.towards);
      shown.shadowScale += (sky.shadowScale - shown.shadowScale) * k;
      shown.night += (sky.night - shown.night) * k;
      sky = shown;
    }

    bool UpdateSky(enhanced::SkyFrame& sky) {
      // Indoor maps (the fixed camera) keep their light.
      const CGameMode* mode = g_modeMgr.GetGameMode();
      if (!mode || !mode->canRotateView) return false;

      if (!configured && !preview.preset && !preview.manual) return false;
      const float hour = preview.preset ? preview.minutes/60.f : configured ? CurrentHour() : 12.f;
      visualHour = hour;
      const float up = SunAt(hour, sky.towards);
      if (preview.manual) {
        const float a=preview.azimuth*kDegree, e=preview.elevation*kDegree;
        sky.towards[0]=std::sin(a)*std::cos(e);
        sky.towards[1]=-std::sin(e);
        sky.towards[2]=std::cos(a)*std::cos(e);
      }
      const float elevation = std::asin(std::clamp(up, -1.0f, 1.0f)) / kDegree;
      const float lit = preview.manual ? float(preview.elevation) : std::fabs(elevation);
      sky.shadowScale = preview.manual || up >= 0.0f ? 0.35f + 0.65f * Smooth(0.0f, 20.0f, lit) : 0.22f;
      if (!preview.manual) sky.shadowScale *= Smooth(0, up >= 0 ? 2.5f : 6.0f, lit);
      sky.night = 1.0f - Smooth(-0.06f, 0.12f, up);
      sky.look = hour < 12.0f ? Blend(kMorning, elevation) : Blend(kEvening, elevation);
      if (preview.skylight) Scatter(sky, elevation, hour, preview.skylight / 100.0f);
      Ease(sky);
      return true;
    }
  }
}

// (2.3.0) The hour the sky shows, in minutes after midnight (0-1439), or -1 when no time of day is set. Other plugins
// look it up with GetProcAddress so that their own time-of-day effects follow the sky rather than the computer's clock.
RO_PLUGIN_EXPORT int DayNightCycle_Minute() {
  using namespace daynight;
  if (preview.preset) return preview.minutes;
  if (!configured) return -1;
  return static_cast<int>(visualHour * 60.0f) % 1440;
}

RO_PLUGIN_EXPORT const wchar_t* GameControl_PageV1() { return L"Sky & Weather"; }

RO_PLUGIN_EXPORT const gamecontrol::ExtensionPanel* GameControl_GetPanelV1() { return &daynight::panel; }

// A preset or a moved time becomes the Fixed time of day; Configured keeps the mode. The light direction is kept
// either way.
RO_PLUGIN_EXPORT const char* GameControl_PanelSettingsV1(bool written) {
  using namespace daynight;
  static char text[192];
  if (written) {
    if (preview.preset) {
      g_config.realTime = false;
      g_config.dayMinutes = 0;
      g_config.fixedMinutes = preview.minutes;
      configured = true;
    }
    preview.preset = 0;
    saved = preview;
    return text;
  }
  int used = 0;
  if (preview.preset) used = std::snprintf(text, sizeof(text), "{\"TimeOfDay\":\"Fixed\",\"FixedTime\":%d,", preview.minutes);
  else used = std::snprintf(text, sizeof(text), "{");
  std::snprintf(text + used, sizeof(text) - used, "\"ManualSun\":%s,\"SunAzimuth\":%d,\"SunElevation\":%d,\"Skylight\":%.2f}",
                preview.manual ? "true" : "false", preview.azimuth, preview.elevation, preview.skylight / 100.0);
  return text;
}

RO_PLUGIN_EXPORT bool RoPlugin_Init(const RoHostApi* host) {
  using namespace daynight;
  if (host->version < 6) {
    host->Log("%s: needs RoPluginHost API 6 for settings, found %u", kName, host->version);
    return false;
  }
  const char* mode = host->SettingString(kName, "TimeOfDay");
  g_config.realTime = std::strcmp(mode, "RealTime") == 0;
  if (g_config.realTime) {
    g_config.utcOffset = static_cast<float>(std::clamp(host->SettingFloat(kName, "UtcOffset"), -12.0, 14.0));
    const char* summer = host->SettingString(kName, "SummerTime");
    g_config.summer = std::strcmp(summer, "Europe") == 0 ? SummerTime::Europe
                      : std::strcmp(summer, "NorthAmerica") == 0 ? SummerTime::NorthAmerica
                                                                 : SummerTime::None;
    g_config.latitude = static_cast<float>(std::clamp(host->SettingFloat(kName, "Latitude"), -66.0, 66.0));
    g_config.longitude = static_cast<float>(std::clamp(host->SettingFloat(kName, "Longitude"), -180.0, 180.0));
    host->Log("%s: time of day: real time, UTC%+.1f, summer time %s, daylight at latitude %.2f longitude %.2f", kName,
              g_config.utcOffset, summer, g_config.latitude, g_config.longitude);
  } else if (std::strcmp(mode, "Cycle") == 0) {
    g_config.dayMinutes = static_cast<int>(std::clamp(host->SettingInt(kName, "DayMinutes"), 1ll, 1440ll));
    host->Log("%s: time of day: a %d-minute day, the same on every client", kName, g_config.dayMinutes);
  } else if (std::strcmp(mode, "Fixed") == 0) {
    g_config.fixedMinutes = static_cast<int>(std::clamp(host->SettingInt(kName, "FixedTime"), 0ll, 1439ll));
    host->Log("%s: time of day: always %02d:%02d", kName, g_config.fixedMinutes / 60, g_config.fixedMinutes % 60);
  } else {
    host->Log("%s: time of day off", kName);
  }
  g_config.manual = host->SettingBool(kName, "ManualSun");
  g_config.azimuth = static_cast<int>(std::clamp(host->SettingInt(kName, "SunAzimuth"), 0ll, 359ll));
  g_config.elevation = static_cast<int>(std::clamp(host->SettingInt(kName, "SunElevation"), 1ll, 89ll));
  if (g_config.manual) host->Log("%s: light from azimuth %d, elevation %d", kName, g_config.azimuth, g_config.elevation);
  // The panel's hour starts at FixedTime (the plugin manager's default) when no mode drives the sky.
  saved.minutes = static_cast<int>(std::clamp(host->SettingInt(kName, "FixedTime"), 0ll, 1439ll));
  saved.skylight = static_cast<int>(std::round(host->SettingFloat(kName, "Skylight") * 100));
  saved.manual = g_config.manual;
  saved.azimuth = g_config.azimuth;
  saved.elevation = g_config.elevation;
  preview = saved;
  configured = g_config.realTime || g_config.dayMinutes > 0 || g_config.fixedMinutes >= 0;
  if (!enhanced::GraphicsCore_RegisterSky(UpdateSky)) {
    host->Log("%s: another sky provider is already registered", kName);
    return false;
  }
  return true;
}
