// Hooks CGameMode::ReceivePetAct, the ZC_PET_ACT handler and the only pet caller of CSession::FormatMonsterSpeech,
// to scope a FormatMonsterSpeech hook. After the original composed "<name> : <line>" into `output`, the marker is
// inserted after (or before) the name. The output buffer is 256 bytes; a line that would overflow is left alone.
// Like WARP, the marker also shows in the pet's speech bubble (the same buffer feeds both).
#include "RoPlugin.h"

#include "Client/Mode/CGameMode.h"
#include "Client/Session/Session.h"
#include "../../System/GameControl/GameControlApi.h"

#include <cstdio>
#include <cstring>
#include <cwchar>
#include <iterator>
#include <string>

namespace {
  constexpr const char* kName = "PetTalkMarker";
  constexpr std::size_t kBuffer = 256;

  std::string g_text;
  std::string g_marker;
  int g_brackets;  // 0 round, 1 square, 2 angled, 3 none
  bool g_before;
  bool g_marked = true;
  bool g_inPetAct;
  int g_startupBrackets;
  bool g_startupBefore;

  void BuildMarker() {
    static constexpr const char* open[] = {"(", "[", "<", ""};
    static constexpr const char* close[] = {")", "]", ">", ""};
    g_marker = std::string(open[g_brackets]) + g_text + close[g_brackets];
  }

  void (CGameMode::*g_receivePetAct)(unsigned char*);
  void (CSession::*g_format)(char*, char*, std::uint32_t, int);

  struct SessionHook : CSession {
    void FormatDetour(char* text, char* output, std::uint32_t aid, int feminine) {
      (this->*g_format)(text, output, aid, feminine);
      if (!g_inPetAct || !g_marked) {
        return;
      }
      char* separator = std::strstr(output, " : ");
      if (separator == nullptr || std::strlen(output) + g_marker.size() + 1 >= kBuffer) {
        return;
      }
      std::string line(output);
      const std::size_t at = static_cast<std::size_t>(separator - output);
      if (g_before) {
        line.insert(0, g_marker + " ");
      } else {
        line.insert(at, " " + g_marker);
      }
      std::memcpy(output, line.c_str(), line.size() + 1);
    }
  };

  struct GameModeHook : CGameMode {
    void ReceivePetActDetour(unsigned char* packet) {
      g_inPetAct = true;
      (this->*g_receivePetAct)(packet);
      g_inPetAct = false;
    }
  };

  using gamecontrol::ControlKind;
  constexpr const wchar_t* kBrackets[] = {L"(pet)", L"[pet]", L"<pet>", L"pet"};
  constexpr const wchar_t* kSides[] = {L"After the name", L"Before the name"};
  const gamecontrol::PanelControl controls[] = {
    {L"Mark pet chatter", ControlKind::Toggle, nullptr, 0, 1, [](CGameMode&) { return int(g_marked); },
     [](CGameMode&, int v) { g_marked = v != 0; }},
    {L"Brackets", ControlKind::Choice, kBrackets, 0, 3, [](CGameMode&) { return g_brackets; },
     [](CGameMode&, int v) {
       g_brackets = v;
       BuildMarker();
     }},
    {L"Side", ControlKind::Choice, kSides, 0, 1, [](CGameMode&) { return int(g_before); },
     [](CGameMode&, int v) { g_before = v != 0; }},
    {L"Restore startup values", ControlKind::Action, nullptr, 0, 0, nullptr,
     [](CGameMode&, int) {
       g_marked = true;
       g_before = g_startupBefore;
       g_brackets = g_startupBrackets;
       BuildMarker();
     }},
  };
  const gamecontrol::ExtensionPanel panel = {
    L"Pet marker", L"Marks new pet chatter lines and bubbles.", controls, unsigned(std::size(controls)),
    [](CGameMode&, wchar_t* text, unsigned size) {
      if (!g_marked) {
        swprintf_s(text, size, L"Off: pets talk unmarked");
      } else if (g_before) {
        swprintf_s(text, size, L"%hs Poring : I am hungry!", g_marker.c_str());
      } else {
        swprintf_s(text, size, L"Poring %hs : I am hungry!", g_marker.c_str());
      }
    }};
}

RO_PLUGIN_EXPORT const wchar_t* GameControl_PageV1() { return L"Interface/Chat"; }

RO_PLUGIN_EXPORT const gamecontrol::ExtensionPanel* GameControl_GetPanelV1() { return g_marker.empty() ? nullptr : &panel; }

RO_PLUGIN_EXPORT bool RoPlugin_Init(const RoHostApi* host) {
  if (host->version < 6) {
    host->Log("%s: needs RoPluginHost API 6 for settings, found %u", kName, host->version);
    return false;
  }
  g_text = host->SettingString(kName, "Text");
  if (g_text.empty() || g_text.size() > 12 || g_text.find('%') != std::string::npos) {
    host->Log("%s: Text must be 1-12 characters without %%, using \"pet\"", kName);
    g_text = "pet";
  }
  const std::string brackets = host->SettingString(kName, "Brackets");
  g_brackets = brackets == "Square" ? 1 : brackets == "Angled" ? 2 : brackets == "None" ? 3 : 0;
  g_before = std::strcmp(host->SettingString(kName, "Side"), "Before") == 0;
  g_startupBrackets = g_brackets;
  g_startupBefore = g_before;
  if (!ro::Hook(host, &CSession::FormatMonsterSpeech, &SessionHook::FormatDetour, g_format, kName) ||
      !ro::Hook(host, &CGameMode::ReceivePetAct, &GameModeHook::ReceivePetActDetour, g_receivePetAct, kName)) {
    return false;
  }
  BuildMarker();
  return true;
}
