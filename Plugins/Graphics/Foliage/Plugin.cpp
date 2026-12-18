// Shared state for the plugins that draw plants (FoliageApi.h): one wind, one clock, and what the current map is like
// (open sky, grass, flowers, the time of day). Hooks nothing: the map's name is read from the game mode when asked.
// Setting: Wind (the grass leans the shared wind's way; off by default).
#include "RoPlugin.h"
#include "FoliageApi.h"
#include "../../System/GameControl/GameControlApi.h"

#include "Client/Mode/CGameMode.h"
#include "Client/Mode/ModeMgr.h"

#include <windows.h>

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstring>
#include <ctime>
#include <cwchar>
#include <iterator>
#include <string>

namespace {
  constexpr const char* kName = "Foliage";
  bool g_sharedWind, g_startupWind;
  int g_windScale = 100;  // GameControl: the wind's strength, percent
  LARGE_INTEGER g_start, g_frequency;
  std::string g_map;

  bool StartsWith(const std::string& s, const char* p) { return s.compare(0, std::strlen(p), p) == 0; }
  bool Has(const std::string& s, const char* p) { return s.find(p) != std::string::npos; }
  template <size_t N>
  bool StartsWithAny(const std::string& s, const char* const (&list)[N]) {
    for (const char* p : list)
      if (StartsWith(s, p)) return true;
    return false;
  }

  bool Town(const std::string& map) {
    static const char* const kTowns[] = {"prontera", "geffen", "payon", "morocc", "alberta", "izlude", "aldebaran",
                                         "umbala", "yuno", "amatsu", "gonryun", "louyang", "ayothaya",
                                         "einbroch", "einbech", "lighthalzen", "hugel", "rachel", "veins", "xmas",
                                         "niflheim", "moscovia", "brasilis", "dewata", "malangdo", "malaya", "eclage",
                                         "splendide", "manuk", "mora", "dicastes01", "lasagna", "rockridge",
                                         "harboro1", "pay_arche", "mid_camp"};
    for (const char* t : kTowns)
      if (map == t) return true;
    return false;
  }

  // Under the open sky, by the map's name: fields and towns, and green open maps whose names read like rooms.
  bool Outdoors(const std::string& map) {
    if (map.empty()) return false;
    if (map == "new_zone02") return false;  // the novice academy's hall
    if (map == "comodo") return false;      // the town lies in a cave
    static const char* const kOpenPrefixes[] = {"mjolnir_", "new_zone0"};
    if (StartsWithAny(map, kOpenPrefixes)) return true;
    if (map.size() == 7 && map.compare(0, 4, "new_") == 0 && map[5] == '-' && (map[6] == '2' || map[6] == '3'))
      return true;  // the novice grounds new_N-2, new_N-3
    static const char* const kOpen[] = {
      "alb2trea", "glast_01",  "jawaii",    "izlu2dun",  "arug_que01", "mosk_dun01", "mosk_dun02", "mosk_dun03",
      "pay_gld",  "alde_gld",  "prt_gld",   "sch_gld",   "te_alde_gld", "te_prt_gld", "odin_tem01",
      "odin_tem02", "odin_tem03", "prt_monk", "job_monk", "tur_dun03", "yggdrasil01", "pvp_y_1-3", "pvp_y_2-3",
      "pvp_y_3-3", "pvp_y_4-3", "pvp_y_5-3", "pvp_y_6-3", "pvp_y_7-3", "pvp_y_8-3", "pvp_flo", "poring_w01",
      "poring_w02", "p_track01", "p_track02"};
    for (const char* o : kOpen)
      if (map == o) return true;
    static const char* const kIndoors[] = {"_in", "dun", "@", "cas", "gld", "tower", "pvp", "arena", "que_", "job",
                                           "evt", "sec_", "bat_", "guild", "room", "prison", "maze", "campin"};
    for (const char* k : kIndoors)
      if (Has(map, k)) return false;
    if (Has(map, "fild")) return true;
    return Town(map);
  }

  bool CastleGrounds(const std::string& map) {
    static const char* const kCastles[] = {"prtg_cas", "payg_cas", "gefg_cas", "aldeg_cas", "schg_cas", "arug_cas", "nguild_"};
    return StartsWithAny(map, kCastles);
  }

  const std::string& Map() {
    const CGameMode* mode = g_modeMgr.GetGameMode();
    if (!mode) {
      g_map.clear();
      return g_map;
    }
    const char* name = mode->mapName;
    const size_t length = strnlen(name, sizeof(mode->mapName));
    if (g_map.size() + 4 == length && std::strncmp(g_map.c_str(), name, g_map.size()) == 0) return g_map;
    g_map.assign(name, length);
    if (g_map.size() >= 4 && _stricmp(g_map.c_str() + g_map.size() - 4, ".rsw") == 0) g_map.resize(g_map.size() - 4);
    for (char& c : g_map) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return g_map;
  }
}

extern "C" {
  FOLIAGE_API FoliageWind Foliage_WindAt(double seconds) {
    const double t = seconds;
    const double angle = 0.35 + 0.9 * std::sin(t / 400.0) + 0.3 * std::sin(t / 97.0 + 1.3);
    FoliageWind w;
    w.x = static_cast<float>(std::cos(angle));
    w.z = static_cast<float>(std::sin(angle));
    w.strength = static_cast<float>(std::clamp(0.55 + 0.25 * std::sin(t / 53.0) + 0.15 * std::sin(t / 17.3 + 0.7), 0.2, 1.0) *
                                    g_windScale / 100.0);
    return w;
  }

  FOLIAGE_API double Foliage_Seconds() {
    LARGE_INTEGER now;
    QueryPerformanceCounter(&now);
    return static_cast<double>(now.QuadPart - g_start.QuadPart) / static_cast<double>(g_frequency.QuadPart);
  }

  FOLIAGE_API float Foliage_ShaderTime() {
    const double seconds = Foliage_Seconds();
    return static_cast<float>(seconds - 3600.0 * static_cast<double>(static_cast<long long>(seconds / 3600.0)));
  }

  FOLIAGE_API bool Foliage_SharedWind() { return g_sharedWind; }

  FOLIAGE_API const char* Foliage_MapName() { return Map().c_str(); }

  FOLIAGE_API bool Foliage_Outdoors() { return Outdoors(Map()); }

  FOLIAGE_API bool Foliage_GrassGrows() {
    const std::string& map = Map();
    return Outdoors(map) || CastleGrounds(map);
  }

  FOLIAGE_API FoliagePlace Foliage_Place(bool autumn) {
    const std::string& map = Map();
    FoliagePlace p{};
    p.flowers = -1;
    if (map.empty()) return p;
    const bool outdoors = Outdoors(map);
    static const char* const kSand[] = {"moc_fild", "morocc", "moc_ruins", "ve_fild", "veins", "cmd_fild07"};
    static const char* const kSnow[] = {"xmas", "ice_dun", "ra_fild12"};
    static const char* const kUnder[] = {"iz_dun", "iz_ac2", "dew_dun"};
    static const char* const kDry[] = {"moc_pryd", "alde_dun", "c_tower", "lhz_dun", "thor_v", "mag_dun", "ice_dun",
                                       "moc_", "tha_", "kh_", "jupe"};
    static const char* const kSwamp[] = {"um_fild", "bra_fild", "bra_dun", "dew_fild", "ma_fild"};
    p.sand = StartsWithAny(map, kSand);
    p.snow = StartsWithAny(map, kSnow);
    p.underwater = StartsWithAny(map, kUnder);
    p.cave = !p.underwater && !outdoors &&
             (Has(map, "dun") || Has(map, "sew") || StartsWith(map, "anthell") || StartsWith(map, "orcsdun") ||
              StartsWith(map, "abyss") || StartsWith(map, "bossnia_")) &&
             !StartsWithAny(map, kDry);
    p.swamp = StartsWithAny(map, kSwamp);
    if (outdoors && !p.sand && !p.snow) {
      static const char* const kPayon[] = {"pay", "hu_fild", "gon"};
      static const char* const kAmatsu[] = {"ama", "lou"};
      static const char* const kTropics[] = {"um_", "umbala", "bra", "dew", "mal", "ayo", "cmd", "comodo"};
      p.flowers = StartsWithAny(map, kPayon) ? 1 : StartsWithAny(map, kAmatsu) ? 2 : StartsWithAny(map, kTropics) ? 3 : 0;
      static const char* const kBare[] = {"nif", "niflheim", "gl_", "glast", "ein", "lhz", "lighthalzen"};
      if (StartsWithAny(map, kBare)) p.flowers = -1;
      p.wildlife = p.flowers >= 0;
      p.insects = p.wildlife;
    }
    p.leaves = StartsWith(map, "ama") ? 2 : autumn ? 1 : 0;
    return p;
  }

  FOLIAGE_API int Foliage_LocalMinute() {
    const std::time_t now = std::time(nullptr);
    std::tm t;
    return localtime_s(&t, &now) == 0 ? t.tm_hour * 60 + t.tm_min : 12 * 60;
  }
}

namespace {
  void Restore(CGameMode&, int) {
    g_sharedWind = g_startupWind;
    g_windScale = 100;
  }
  const gamecontrol::PanelControl controls[] = {
    {L"Wind", gamecontrol::ControlKind::Toggle, nullptr, 0, 1, [](CGameMode&) { return g_sharedWind ? 1 : 0; },
     [](CGameMode&, int v) { g_sharedWind = v != 0; }},
    {L"Wind strength (%)", gamecontrol::ControlKind::Range, nullptr, 0, 200, [](CGameMode&) { return g_windScale; },
     [](CGameMode&, int v) { g_windScale = v; }},
    {L"Restore startup values", gamecontrol::ControlKind::Action, nullptr, 0, 0, nullptr, Restore},
  };
  const gamecontrol::ExtensionPanel panel = {
    L"Wind", L"The shared wind grass and critters lean with, for this session.", controls, unsigned(std::size(controls)),
    [](CGameMode&, wchar_t* text, unsigned size) {
      if (!g_sharedWind) return (void)swprintf_s(text, size, L"Wind off");
      const FoliageWind w = Foliage_WindAt(Foliage_ShaderTime());
      swprintf_s(text, size, L"Wind now: strength %.2f toward (%.2f, %.2f)", w.strength, w.x, w.z);
    }};
}

RO_PLUGIN_EXPORT const wchar_t* GameControl_PageV1() { return L"Vegetation"; }

RO_PLUGIN_EXPORT const gamecontrol::ExtensionPanel* GameControl_GetPanelV1() { return &panel; }

RO_PLUGIN_EXPORT bool RoPlugin_Init(const RoHostApi* host) {
  if (host->version < 6) return false;
  QueryPerformanceFrequency(&g_frequency);
  QueryPerformanceCounter(&g_start);
  g_sharedWind = g_startupWind = host->SettingBool(kName, "Wind");
  host->Log("%s: shared wind %s", kName, g_sharedWind ? "on" : "off");
  return true;
}
