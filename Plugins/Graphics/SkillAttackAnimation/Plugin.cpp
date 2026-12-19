// For every extra hit of a multi-hit skill, CGameActor::ProcessSkillMessage sends the target AM_WILL_BE_ATTACKED with
// the hit's ActorDamageMessage (skillTarget = hit number). For CH_CHAINCRUSH it first queues the same message on the
// attacker with action 108, which replays the attack animation at the hit's time. CGameActor::SendMsg is hooked: when
// a target receives such a hit of a chosen skill, the attacker gets that queued action-108 message, as Chain Crush's.
// The hook stays installed with both skills off so the GameControl panel can turn them on; it then only forwards.
#include "RoPlugin.h"

#include "Contents/Actors/ActorEnums.h"
#include "Contents/Actors/GameActor.h"
#include "Contents/Skills/SkillId.h"
#include "../../System/GameControl/GameControlApi.h"

#include <cstdint>
#include <cstdio>
#include <cwchar>
#include <iterator>

namespace {
  constexpr const char* kName = "SkillAttackAnimation";
  constexpr int kAttackAction = 0x6C;

  bool g_sonicBlow;
  bool g_arrowVulcan;
  bool g_initialSonicBlow;
  bool g_initialArrowVulcan;

  void (CGameActor::*g_original)(CGameObject*, std::int64_t, std::int64_t, std::int64_t, std::int64_t, std::int64_t,
                                 std::int64_t, std::int64_t);

  struct ActorHook : CGameActor {
    void SendMsgDetour(CGameObject* sender, std::int64_t message, std::int64_t b, std::int64_t c, std::int64_t d, std::int64_t e,
                 std::int64_t f, std::int64_t g) {
      if (message == AM_WILL_BE_ATTACKED && sender != nullptr && sender != this) {
        const ActorDamageMessage* damage = reinterpret_cast<const ActorDamageMessage*>(static_cast<std::intptr_t>(b));
        if (damage->skillTarget > 0 &&
            ((g_sonicBlow && damage->skillId == AS_SONICBLOW) || (g_arrowVulcan && damage->skillId == CG_ARROWVULCAN))) {
          ActorDamageMessage attack = *damage;
          attack.action = kAttackAction;
          static_cast<CGameActor*>(sender)->willBeAttackedList.push_back(attack);
        }
      }
      (this->*g_original)(sender, message, b, c, d, e, f, g);
    }
  };

  using gamecontrol::ControlKind;
  const gamecontrol::PanelControl controls[] = {
    {L"Sonic Blow", ControlKind::Toggle, nullptr, 0, 1, [](CGameMode&) { return g_sonicBlow ? 1 : 0; },
     [](CGameMode&, int v) { g_sonicBlow = v != 0; }},
    {L"Arrow Vulcan", ControlKind::Toggle, nullptr, 0, 1, [](CGameMode&) { return g_arrowVulcan ? 1 : 0; },
     [](CGameMode&, int v) { g_arrowVulcan = v != 0; }},
    {L"Restore saved values", ControlKind::Action, nullptr, 0, 0, nullptr,
     [](CGameMode&, int) {
       g_sonicBlow = g_initialSonicBlow;
       g_arrowVulcan = g_initialArrowVulcan;
     }},
  };
  const gamecontrol::ExtensionPanel panel = {
    L"Skill attack animation", L"Attacker animation on each hit; applies from the next hit, Save keeps it.", controls,
    unsigned(std::size(controls)), [](CGameMode&, wchar_t* text, unsigned size) {
      swprintf_s(text, size, L"Sonic Blow %s   |   Arrow Vulcan %s", g_sonicBlow ? L"on" : L"off",
                 g_arrowVulcan ? L"on" : L"off");
    }};
}

RO_PLUGIN_EXPORT const gamecontrol::ExtensionPanel* GameControl_GetPanelV1() { return g_original ? &panel : nullptr; }

RO_PLUGIN_EXPORT const char* GameControl_PanelSettingsV1(bool written) {
  static char text[64];
  if (written) {
    g_initialSonicBlow = g_sonicBlow, g_initialArrowVulcan = g_arrowVulcan;
    return text;
  }
  std::snprintf(text, sizeof(text), "{\"SonicBlow\":%s,\"ArrowVulcan\":%s}", g_sonicBlow ? "true" : "false",
                g_arrowVulcan ? "true" : "false");
  return text;
}

RO_PLUGIN_EXPORT bool RoPlugin_Init(const RoHostApi* host) {
  if (host->version < 6) {
    host->Log("%s: needs RoPluginHost API 6 for settings, found %u", kName, host->version);
    return false;
  }
  g_sonicBlow = host->SettingBool(kName, "SonicBlow");
  g_arrowVulcan = host->SettingBool(kName, "ArrowVulcan");
  g_initialSonicBlow = g_sonicBlow, g_initialArrowVulcan = g_arrowVulcan;
  return ro::HookVirtual<&CGameActor::SendMsg>(host, &ActorHook::SendMsgDetour, g_original, kName);
}
