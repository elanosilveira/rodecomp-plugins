// Resizes the HP bars drawn over actors; a hook is installed only when a size differs from the game's.
// - Player (WARP ResizePlayerBar): CGameMode::SendMsg creates and refreshes the own HP/SP gauge (CGameMode::itemWindow)
//   with SetSize(60, 9), or (60, 13) with the extra trait bar, in its MM_TOGGLE_PLAYERGAGE / MM_REFRESH_PLAYERGAGE
//   cases. After the original the gauge is resized to Width x (Height, plus 4 with the trait bar). The game places
//   it at screenX - 30 there and every frame in CGameMode::UpdateBalloons, so after both the gauge is shifted to be
//   centred on its new width (WARP changes that 30 to half the width).
// - Monsters (WARP ResizeNormalBar / ResizeMiniBossBar / ResizeBossBar): CGameActor::SendMsg's AM_UPDATE_MONSTER_GAGE
//   creates the gauge with SetSize(60, 5). After the original the gauge gets the size of the actor's hpGaugeFlags
//   (0 normal, 1 mini-boss, 2 boss), checked on every update since the flag can arrive later, and is re-centred; the
//   game centres it on its width every frame after that. Monster bars fill the gauge; the player gauge draws its
//   HP/SP rows 3 pixels high at fixed offsets, so its height only adds border below them, as with WARP.
#include "RoPlugin.h"

#include "Client/Mode/CGameMode.h"
#include "Client/Mode/ModeMessage.h"
#include "Client/Session/Session.h"
#include "Contents/Actors/ActorEnums.h"
#include "Contents/Actors/GameActor.h"
#include "Contents/World/World.h"
#include "UI/Gauges/UIPcGage.h"
#include "../../System/GameControl/GameControlApi.h"

#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <iterator>

namespace {
  constexpr const char* kName = "HealthBars";
  constexpr int kGameHalfWidth = 30;

  struct Size {
    int width;
    int height;
  };

  Size g_player;
  Size g_monsters[3];  // by hpGaugeFlags: normal, mini-boss, boss

  int (CGameMode::*g_originalGameModeSendMsg)(int, int, int, int, int);
  void (CGameMode::*g_originalUpdateBalloons)();
  void (CGameActor::*g_originalActorSendMsg)(CGameObject*, std::int64_t, std::int64_t, std::int64_t, std::int64_t,
                                             std::int64_t, std::int64_t, std::int64_t);

  void Resize(UIWindow* gauge, int width, int height) {
    if (gauge->geometry.width != width || gauge->geometry.height != height) {
      gauge->SetSize(width, height);
    }
  }

  // Moves the player gauge from the game's screenX - 30 to screenX - width / 2.
  void CentrePlayerGauge(UIWindow* gauge) {
    gauge->Move(gauge->geometry.x + kGameHalfWidth - gauge->geometry.width / 2, gauge->geometry.y);
  }

  struct GameModeHook : CGameMode {
    int SendMsgDetour(int event, int argument1, int argument2, int argument3, int argument4) {
      const int result = (this->*g_originalGameModeSendMsg)(event, argument1, argument2, argument3, argument4);
      if ((event == MM_TOGGLE_PLAYERGAGE || event == MM_REFRESH_PLAYERGAGE) && this->itemWindow) {
        UIPlayerGage* gauge = this->itemWindow;
        // The game's height is 9, or 13 with the trait bar (same test as the game's cases).
        const int extra = g_session.IsTreeGroupThree(g_session.GetDisplayJob()) ? 4 : 0;
        Resize(gauge, g_player.width, g_player.height + extra);
        CentrePlayerGauge(gauge);
      }
      return result;
    }

    void UpdateBalloons() {
      (this->*g_originalUpdateBalloons)();
      if (this->itemWindow) {
        CentrePlayerGauge(this->itemWindow);
      }
    }
  };

  struct GameActorHook : CGameActor {
    void SendMsgDetour(CGameObject* sender, std::int64_t message, std::int64_t b, std::int64_t c, std::int64_t d,
                       std::int64_t e, std::int64_t f, std::int64_t g) {
      (this->*g_originalActorSendMsg)(sender, message, b, c, d, e, f, g);
      if (message != AM_UPDATE_MONSTER_GAGE || !this->hpGaugeWindow) {
        return;
      }
      const unsigned kind = this->hpGaugeFlags < 3 ? this->hpGaugeFlags : 0;
      UIMonsterGage* gauge = this->hpGaugeWindow;
      const int oldWidth = gauge->geometry.width;
      Resize(gauge, g_monsters[kind].width, g_monsters[kind].height);
      if (gauge->geometry.width != oldWidth) {
        gauge->Move(gauge->geometry.x + oldWidth / 2 - gauge->geometry.width / 2, gauge->geometry.y);
      }
    }
  };

  // Panel: sizes apply at once to the shown player gauge and every monster gauge.
  Size g_startPlayer;
  Size g_startMonsters[3];

  void ResizePlayer(CGameMode& game) {
    if (game.itemWindow) {
      const int extra = g_session.IsTreeGroupThree(g_session.GetDisplayJob()) ? 4 : 0;
      Resize(game.itemWindow, g_player.width, g_player.height + extra);
    }
  }

  void ResizeMonsters(CGameMode& game) {
    for (CGameActor* actor : game.scene->actors) {
      if (actor->hpGaugeWindow) {
        const Size& size = g_monsters[actor->hpGaugeFlags < 3 ? actor->hpGaugeFlags : 0];
        Resize(actor->hpGaugeWindow, size.width, size.height);
      }
    }
  }

  using gamecontrol::ControlKind;
  template<int Size::*field>
  constexpr gamecontrol::PanelControl PlayerSize(const wchar_t* label, int minimum) {
    return {label, ControlKind::Range, nullptr, minimum, 255, [](CGameMode&) { return g_player.*field; },
            [](CGameMode& game, int v) { g_player.*field = v; ResizePlayer(game); }};
  }
  template<int kind, int Size::*field>
  constexpr gamecontrol::PanelControl MonsterSize(const wchar_t* label) {
    return {label, ControlKind::Range, nullptr, 3, 255, [](CGameMode&) { return g_monsters[kind].*field; },
            [](CGameMode& game, int v) { g_monsters[kind].*field = v; ResizeMonsters(game); }};
  }
  const gamecontrol::PanelControl kPlayerControls[] = {
    PlayerSize<&Size::width>(L"Player width", 4), PlayerSize<&Size::height>(L"Player height", 3)};
  const gamecontrol::PanelControl kMonsterControls[] = {
    MonsterSize<0, &Size::width>(L"Normal width"), MonsterSize<0, &Size::height>(L"Normal height"),
    MonsterSize<1, &Size::width>(L"Mini-boss width"), MonsterSize<1, &Size::height>(L"Mini-boss height"),
    MonsterSize<2, &Size::width>(L"Boss width"), MonsterSize<2, &Size::height>(L"Boss height")};
  // Only the bars whose hooks are installed get controls.
  gamecontrol::PanelControl g_controls[std::size(kPlayerControls) + std::size(kMonsterControls) + 1];
  gamecontrol::ExtensionPanel g_panel = {L"HP bars", L"Bar sizes in pixels; monster bars refresh at once.", g_controls, 0,
                                         [](CGameMode&, wchar_t* text, unsigned size) {
                                           swprintf_s(text, size, L"Player %dx%d   |   Normal %dx%d, mini-boss %dx%d, boss %dx%d",
                                                      g_player.width, g_player.height, g_monsters[0].width, g_monsters[0].height,
                                                      g_monsters[1].width, g_monsters[1].height, g_monsters[2].width,
                                                      g_monsters[2].height);
                                         }};

  void BuildPanel(bool player, bool monsters) {
    unsigned count = 0;
    if (player) {
      for (const auto& control : kPlayerControls) g_controls[count++] = control;
    }
    if (monsters) {
      for (const auto& control : kMonsterControls) g_controls[count++] = control;
    }
    g_controls[count++] = {L"Restore startup values", ControlKind::Action, nullptr, 0, 0, nullptr, [](CGameMode& game, int) {
                             g_player = g_startPlayer;
                             std::copy(std::begin(g_startMonsters), std::end(g_startMonsters), g_monsters);
                             ResizePlayer(game);
                             ResizeMonsters(game);
                           }};
    g_panel.count = count;
  }

  Size ReadSize(const RoHostApi* host, const char* width, const char* height) {
    return {static_cast<int>(host->SettingInt(kName, width)), static_cast<int>(host->SettingInt(kName, height))};
  }

  bool IsGameSize(const Size& size, int height) {
    return size.width == 60 && size.height == height;
  }
}

RO_PLUGIN_EXPORT const wchar_t* GameControl_PageV1() { return L"Interface/Health & experience"; }

RO_PLUGIN_EXPORT const gamecontrol::ExtensionPanel* GameControl_GetPanelV1() { return g_panel.count ? &g_panel : nullptr; }

RO_PLUGIN_EXPORT bool RoPlugin_Init(const RoHostApi* host) {
  if (host->version < 6) {
    host->Log("%s: needs RoPluginHost API 6 for settings, found %u", kName, host->version);
    return false;
  }
  g_player = ReadSize(host, "PlayerWidth", "PlayerHeight");
  g_monsters[0] = ReadSize(host, "NormalWidth", "NormalHeight");
  g_monsters[1] = ReadSize(host, "MiniBossWidth", "MiniBossHeight");
  g_monsters[2] = ReadSize(host, "BossWidth", "BossHeight");
  const bool player = !IsGameSize(g_player, 9);
  const bool monsters = !IsGameSize(g_monsters[0], 5) || !IsGameSize(g_monsters[1], 5) || !IsGameSize(g_monsters[2], 5);
  host->Log("%s: player %dx%d, normal %dx%d, mini-boss %dx%d, boss %dx%d", kName, g_player.width, g_player.height,
            g_monsters[0].width, g_monsters[0].height, g_monsters[1].width, g_monsters[1].height, g_monsters[2].width,
            g_monsters[2].height);
  g_startPlayer = g_player;
  std::copy(std::begin(g_monsters), std::end(g_monsters), g_startMonsters);
  if (player || monsters) {
    BuildPanel(player, monsters);
  }
  return (!player ||
          (ro::HookVirtual<&CGameMode::SendMsg>(host, &GameModeHook::SendMsgDetour, g_originalGameModeSendMsg, kName) &&
           ro::Hook(host, &CGameMode::UpdateBalloons, &GameModeHook::UpdateBalloons, g_originalUpdateBalloons, kName))) &&
         (!monsters || ro::HookVirtual<&CGameActor::SendMsg>(host, &GameActorHook::SendMsgDetour, g_originalActorSendMsg, kName));
}
