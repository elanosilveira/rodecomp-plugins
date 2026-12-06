// WARP Character group ported as hooks. Per setting:
// - NoGMSprite: CPc::LoadEquipAction / LoadEquipSprite run with render.accountId = 0, so IsMonsterJob (the <yellow>
//   list) does not pick the GM body / sword; the yellow name (CGameMode::ActorNameColor) is untouched.
// - RestoreGMWeaponTrail: the same for CPc::SetSprWeapon / SetSprWeapon2 / SetSprShield, which inline that test.
// - ShowGvGDamage: CGameActor::SendMsg(AM_MAKE_NUMBER) runs with the scene's siege / battleground flags cleared.
// - ResurrectionButton: CGameMode::HasResurrectionItem returns false (Hide) or runs with the PK / siege / event PvP
//   flags cleared (Always).
// - QuickSwitchDelay: CGameMode::SendMsg(MM_SWAP_EQUIPMENT[_BY_INDEX]) and UISwapBitmapButton::Paint see
//   m_swapEquipmentTick shifted so the game's 10 s test becomes the configured delay.
// - WalkDelay: CGameMode::ProcessGroundClick sees leftBtnClickTick shifted so its 600 ms test becomes the delay, and
//   CPlayer::SendMsg(AM_REQ_MOVE_PRIMITIVE) sees standTick shifted so its 350 ms move-request gate becomes
//   min(delay, 350) (WARP NoWalkDelay/CustomWalkDelay change both).
// - WalkDelayCommand: "/walkdelay <ms>" typed in chat sets the walk delay above for the session, "/walkdelay" alone
//   shows it (NEMO SetWalkToDelayCmd). The game sees an unknown command (CGameMode::ExecuteTalkType's TT_UNKNOWN case
//   prints "invalid command"). CSession::GetTalkType gets the typed line (the chat windows don't copy an unknown
//   command into chatInputText), so its detour keeps that line and the ExecuteTalkType detour handles it instead. The
//   walk hooks are then installed whatever WalkDelay is.
// - NoAutoFollow / AutoFollowDelay / AutoFollowStopDelay: CGameMode::ProcessActorPick keeps g_hoverActorGid;
//   CGameMode::Update sees g_followUpdateTick / g_followLostTick shifted against its 1000 / 10000 ms tests.
// - AllowPartyLeaderLeave: CGameMode::SendMsg(MM_REQ_LEAVE_GROUP) handles "members online, none on this map" with the
//   game's own disband prompt and leave request instead of the refusal.
// - AllowGuildInClan: MM_REQ_MAKE_GUILD / MM_REQ_JOIN_GUILD run with the clan flag (hasSp) of the actor cleared.
// - SkipFriendCheck / SkipGuildCheck: CSession::IsFriendNameDifferent / IsGuildMemberNameDifferent return 0.
// - ModelCulling: C3dActor::MarkOccluded enables occlusion on the model first, so Draw fades it.
// - OfficialPal: CSession::InitResourceNameTables runs as Korea, whose only service test there picks the palette names.
// - Intravision: CPc::Render, CNpc::Render, CPc::ApplyLayerEffects and CRenderObject::DrawSpriteEffects, which inline
//   the "status 184 (Intravision) active" test, run with status 184 set through the game's own
//   CGameMode::SetClairvoyance, ZC_SET_CLAIRVOYANCE's handler (cleared after unless the server had set it), so hidden /
//   cloaked actors are drawn as dark silhouettes.
// - ShowBGEmblem: CSession::GetSiegeMode also answers battleground maps while one of the emblem callers runs: the actor
//   entry handlers that call CGameMode::ShowGuildEmblem, CGameActor::RefreshGuildEmblemWindow / ClearSiegeNameWindow /
//   ReleaseAttachments (creation and removal of the emblem window), and UIEmblemWnd::Paint, where GetBattleFieldMode
//   also answers 0 so the emblem is drawn.
// - NpcSitDead: a character-look NPC (CCharacterNpc) enters through CGameActor::SendMsg(AM_INITSTANDENTRY /
//   AM_STANDENTRY), which always sets ST_STAND and reads the entry's sit/dead state only in replays; CNpc::SetState
//   has no sitting state. After CCharacterNpc::SendMsg for those two messages, an entry state of PCSTATE_SIT /
//   PCSTATE_DEAD puts the NPC in ST_SIT / ST_DEAD with the player sprite's sit / dead action, as CPc::SetState does
//   (WARP NpcDeadSit).
// A shifted tick is put back after the call unless the game stored a new one.
#include "RoPlugin.h"

#include "Client/Mode/CGameMode.h"
#include "Client/Mode/ModeMessage.h"
#include "Client/Mode/ModeMgr.h"
#include "Client/Session/Session.h"
#include "Contents/Actors/ActorEnums.h"
#include "Contents/Actors/GameActor.h"
#include "Contents/Actors/Npc.h"
#include "Contents/Actors/Pc.h"
#include "Contents/Actors/RenderObject.h"
#include "Contents/Configuration/ServiceConfiguration.h"
#include "Contents/Configuration/ServiceEnums.h"
#include "Contents/Messenger/MessengerMember.h"
#include "Contents/Models/ModelActor.h"
#include "Contents/Tables/MessageTable.h"
#include "Contents/World/World.h"
#include "Network/Connection/Connection.h"
#include "Network/Packets/PacketId.h"
#include "Resource/MSGSTRINGID.h"
#include "UI/GameSettings/TalkType.h"
#include "UI/Guild/UIEmblemWnd.h"
#include "UI/Items/UISwapEquipmentWnd.h"
#include "UI/Window/UIEnums.h"
#include "UI/Window/UIWindowMgr.h"
#include "UI/Window/WindowId.h"

#include <windows.h>

#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>

extern int g_hoverActorGid;
extern int g_followUpdateTick;
extern int g_followLostTick;

namespace {
  constexpr const char* kName = "CharacterTweaks";

  bool g_noGmSprite, g_gmWeaponTrail, g_gvgDamage, g_noAutoFollow, g_leaderLeave, g_guildInClan, g_officialPal;
  int g_emblemScope, g_emblemPaintScope;  // >0 while an emblem caller runs
  int g_resMode;  // 0 default, 1 hide, 2 always
  unsigned g_swapShift, g_walkShift, g_followShift, g_lostShift;

  // Runs `call` with `value` replaced, then restores it.
  template <class T, class F>
  auto With(T& value, T replacement, F call) {
    const T saved = value;
    value = replacement;
    struct Restore { T& v; T s; ~Restore() { v = s; } } restore{value, saved};
    return call();
  }

  // Runs `call` with `tick` moved back by `shift`; keeps a tick the call stored, else restores the old one.
  template <class T, class F>
  auto Shifted(T& tick, unsigned shift, F call) {
    const T saved = tick;
    const T shifted = static_cast<T>(saved - shift);
    tick = shifted;
    struct Restore { T& v; T s; T sh; ~Restore() { if (v == sh) v = s; } } restore{tick, saved, shifted};
    return call();
  }

  void (CPc::*g_loadEquipAction)(int, const char*);
  void (CPc::*g_loadEquipSprite)(int, const char*);
  void (CPc::*g_setSprWeapon)(int, int);
  unsigned g_moveShift;
  void (CPlayer::*g_playerSendMsg)(CGameObject*, std::int64_t, std::int64_t, std::int64_t, std::int64_t, std::int64_t, std::int64_t,
                                   std::int64_t);

  struct PlayerMoveHook : CPlayer {
    void SendMsgDetour(CGameObject* sender, std::int64_t message, std::int64_t b, std::int64_t c, std::int64_t d, std::int64_t e,
                       std::int64_t f, std::int64_t g) {
      if (message != AM_REQ_MOVE_PRIMITIVE) {
        (this->*g_playerSendMsg)(sender, message, b, c, d, e, f, g);
        return;
      }
      Shifted(this->standTick, g_moveShift, [&] { (this->*g_playerSendMsg)(sender, message, b, c, d, e, f, g); });
    }
  };
  void (CCharacterNpc::*g_characterNpcSendMsg)(CGameObject*, std::int64_t, std::int64_t, std::int64_t, std::int64_t, std::int64_t,
                                                std::int64_t, std::int64_t);

  constexpr int kEntryStateOffset = 0x34;  // PcStandEntry::state (struct private to GameObject.cpp)
  constexpr int kStateDead = 1;            // PCSTATE_DEAD
  constexpr int kStateSit = 2;             // PCSTATE_SIT

  struct CharacterNpcHook : CCharacterNpc {
    void SendMsgDetour(CGameObject* sender, std::int64_t message, std::int64_t b, std::int64_t c, std::int64_t d, std::int64_t e,
                       std::int64_t f, std::int64_t g) {
      (this->*g_characterNpcSendMsg)(sender, message, b, c, d, e, f, g);
      if ((message != AM_INITSTANDENTRY && message != AM_STANDENTRY) || b == 0) {
        return;
      }
      int state;
      std::memcpy(&state, reinterpret_cast<const char*>(static_cast<std::intptr_t>(b)) + kEntryStateOffset, sizeof(state));
      if (state == kStateSit) {
        this->render.state = ST_SIT;
        this->CGameActor::SetAction(SPRITE_ACTION_SIT, 4, 1);
        this->render.isMotionFinished = true;
      } else if (state == kStateDead) {
        this->render.state = ST_DEAD;
        this->CGameActor::SetAction(SPRITE_ACTION_DEAD, 4, 0);
      }
    }
  };
  void (CPc::*g_setSprWeapon2)(int, int);
  void (CPc::*g_setSprShield)(int);
  void (CGameActor::*g_actorSendMsg)(CGameObject*, std::int64_t, std::int64_t, std::int64_t, std::int64_t, std::int64_t, std::int64_t, std::int64_t);
  bool (CGameMode::*g_hasResurrectionItem)();
  int (CGameMode::*g_modeSendMsg)(int, int, int, int, int);
  int (CGameMode::*g_processGroundClick)(int);
  void (CGameMode::*g_processActorPick)(int&, ActorPickInfo*, CGameActor*);
  void (CGameMode::*g_update)();
  void (UISwapBitmapButton::*g_swapPaint)();
  int (CSession::*g_friendDifferent)(const char*);
  int (CSession::*g_guildDifferent)(const char*);
  void (CSession::*g_initResourceNameTables)();
  void (C3dActor::*g_markOccluded)(const float*);
  int (CSession::*g_getSiegeMode)() const;
  int (CSession::*g_getBattleFieldMode)() const;
  void (CPc::*g_pcRender)(int);
  void (CNpc::*g_npcRender)(int);
  void (CPc::*g_applyLayerEffects)(SpriteQuad*, const SpriteFrameCell*, int, const tagRECT*, float, float, float, float, float, float,
                                   const std::uint32_t*, const SpriteRleImage*, int*, int, int);
  void (CRenderObject::*g_drawSpriteEffects)(SpriteQuad*, const SpriteFrameCell*, const tagRECT*, float, float, float, const std::uint32_t*,
                                             const SpriteRleImage*, int*, std::uint32_t);

  constexpr int kIntravision = 184;

  // Runs `call` with Intravision (status 184) active; when it was not, the game's own setter adds the entry to
  // g_activeSkillEffects and removes it after.
  template <class F>
  void WithIntravision(F call) {
    if (g_session.HasActiveSkillEffect(kIntravision)) {
      call();
      return;
    }
    CGameMode* mode = g_modeMgr.GetGameMode();
    mode->SetClairvoyance(1);
    struct Remove {
      CGameMode* mode;
      ~Remove() { mode->SetClairvoyance(0); }
    } remove{mode};
    call();
  }

  struct IntravisionPcHook : CPc {
    void RenderDetour(int argument) {
      WithIntravision([&] { (this->*g_pcRender)(argument); });
    }
    void ApplyLayerEffects(SpriteQuad* quad, const SpriteFrameCell* cell, int layer, const tagRECT* box, float shiftX, float distance,
                           float bottomRhw, float topRhw, float screenX, float screenY, const std::uint32_t* palette,
                           const SpriteRleImage* image, int* blend, int offsetX, int offsetY) {
      WithIntravision([&] {
        (this->*g_applyLayerEffects)(quad, cell, layer, box, shiftX, distance, bottomRhw, topRhw, screenX, screenY, palette, image, blend,
                                     offsetX, offsetY);
      });
    }
  };

  struct IntravisionNpcHook : CNpc {
    void RenderDetour(int argument) {
      WithIntravision([&] { (this->*g_npcRender)(argument); });
    }
  };

  struct IntravisionObjectHook : CRenderObject {
    void DrawSpriteEffects(SpriteQuad* quad, const SpriteFrameCell* cell, const tagRECT* box, float offset, float bottomRhw, float topRhw,
                           const std::uint32_t* palette, const SpriteRleImage* image, int* blend, std::uint32_t color) {
      WithIntravision([&] { (this->*g_drawSpriteEffects)(quad, cell, box, offset, bottomRhw, topRhw, palette, image, blend, color); });
    }
  };

  // Hooks `Target`, an emblem caller, to count itself in g_emblemScope while it runs.
  template <auto Target>
  struct EmblemCaller;

  template <class C, class R, class... A, R (C::*Target)(A...)>
  struct EmblemCaller<Target> : C {
    static inline R (C::*original)(A...);

    R Run(A... args) {
      ++g_emblemScope;
      struct Leave { ~Leave() { --g_emblemScope; } } leave;
      return (this->*original)(static_cast<A&&>(args)...);
    }
  };

  template <auto Target>
  bool HookEmblemCaller(const RoHostApi* host) {
    return ro::Hook(host, Target, &EmblemCaller<Target>::Run, EmblemCaller<Target>::original, kName);
  }

  struct EmblemSessionHook : CSession {
    int GetSiegeMode() const {
      const int siege = (this->*g_getSiegeMode)();
      return siege || (g_emblemScope > 0 && (this->*g_getBattleFieldMode)());
    }
    int GetBattleFieldMode() const {
      return g_emblemPaintScope > 0 ? 0 : (this->*g_getBattleFieldMode)();
    }
  };

  struct EmblemWndHook : UIEmblemWnd {
    void PaintDetour();
  };
  void (UIEmblemWnd::*g_emblemPaint)();
  void EmblemWndHook::PaintDetour() {
    ++g_emblemScope;
    ++g_emblemPaintScope;
    struct Leave { ~Leave() { --g_emblemScope; --g_emblemPaintScope; } } leave;
    (this->*g_emblemPaint)();
  }

  bool HookEmblemCallers(const RoHostApi* host) {
    return HookEmblemCaller<&CGameMode::ReceiveActorStandEntry>(host) && HookEmblemCaller<&CGameMode::ReceiveActorStandEntryFont>(host) &&
           HookEmblemCaller<&CGameMode::ReceiveActorTypedEntry>(host) && HookEmblemCaller<&CGameMode::ReceiveActorMoveEntryLegacy>(host) &&
           HookEmblemCaller<&CGameMode::ReceiveActorMoveEntryOld>(host) && HookEmblemCaller<&CGameMode::ReceiveActorMoveEntryOld2>(host) &&
           HookEmblemCaller<&CGameMode::ReceiveActorMoveEntryNamed>(host) && HookEmblemCaller<&CGameMode::ReceiveActorMoveEntryOld0>(host) &&
           HookEmblemCaller<&CGameMode::ReceiveActorStandEntryLegacy>(host) && HookEmblemCaller<&CGameMode::ReceiveActorStandEntryNamedOld>(host) &&
           HookEmblemCaller<&CGameMode::ReceiveActorStandEntryOld>(host) && HookEmblemCaller<&CGameMode::ReceiveActorStandEntryOld2>(host) &&
           HookEmblemCaller<&CGameMode::ReceiveActorStandEntryOld3>(host) && HookEmblemCaller<&CGameMode::ReceiveActorStandEntryOld0>(host) &&
           HookEmblemCaller<&CGameMode::ReceiveActorStateEntryNamedOld>(host) && HookEmblemCaller<&CGameMode::ReceiveActorStateEntryOld>(host) &&
           HookEmblemCaller<&CGameMode::ReceiveActorStateEntryLegacy>(host) && HookEmblemCaller<&CGameMode::SpawnMovingActor>(host) &&
           HookEmblemCaller<&CGameMode::SpawnStandingActor>(host) && HookEmblemCaller<&CGameMode::SpawnStateActor>(host) &&
           HookEmblemCaller<&CGameActor::RefreshGuildEmblemWindow>(host) && HookEmblemCaller<&CGameActor::ClearSiegeNameWindow>(host) &&
           HookEmblemCaller<&CGameActor::ReleaseAttachments>(host) &&
           ro::HookVirtual(host, "?Paint@UIEmblemWnd@@UAEXXZ", &EmblemWndHook::PaintDetour, g_emblemPaint, kName) &&
           ro::Hook(host, &CSession::GetSiegeMode, &EmblemSessionHook::GetSiegeMode, g_getSiegeMode, kName) &&
           ro::Hook(host, &CSession::GetBattleFieldMode, &EmblemSessionHook::GetBattleFieldMode, g_getBattleFieldMode, kName);
  }

  struct PcHook : CPc {
    void LoadEquipAction(int slot, const char* name) {
      With(this->render.accountId, 0u, [&] { (this->*g_loadEquipAction)(slot, name); });
    }
    void LoadEquipSprite(int slot, const char* name) {
      With(this->render.accountId, 0u, [&] { (this->*g_loadEquipSprite)(slot, name); });
    }
    void SetSprWeaponDetour(int first, int second) {
      With(this->render.accountId, 0u, [&] { (this->*g_setSprWeapon)(first, second); });
    }
    void SetSprWeapon2Detour(int first, int second) {
      With(this->render.accountId, 0u, [&] { (this->*g_setSprWeapon2)(first, second); });
    }
    void SetSprShieldDetour(int value) {
      With(this->render.accountId, 0u, [&] { (this->*g_setSprShield)(value); });
    }
  };

  struct ActorHook : CGameActor {
    void SendMsgDetour(CGameObject* sender, std::int64_t message, std::int64_t b, std::int64_t c, std::int64_t d, std::int64_t e, std::int64_t f, std::int64_t g) {
      CGameMode* mode = g_modeMgr.GetGameMode();
      if (message != AM_MAKE_NUMBER || mode == nullptr || mode->scene == nullptr) {
        (this->*g_actorSendMsg)(sender, message, b, c, d, e, f, g);
        return;
      }
      CWorld* world = mode->scene;
      With(world->isSiegeMode, 0, [&] {
        With(world->isBattleFieldMode, 0, [&] { (this->*g_actorSendMsg)(sender, message, b, c, d, e, f, g); });
      });
    }
  };

  // MM_REQ_LEAVE_GROUP as the game does it, with "online members, none on this map" sent to the disband prompt.
  bool LeaderLeave(CGameMode* mode) {
    const int count = g_session.PartyCount();
    if (g_session.partyLeader == 0 || count <= 1) {
      return false;
    }
    bool online = false;
    for (int index = 0; index < count; ++index) {
      const MessengerMember member = g_session.PartyAt(index);
      if (member.accountId != g_session.m_aid && member.offline == 0) {
        if (member.map == mode->mapName) {
          return false;
        }
        online = true;
      }
    }
    if (!online) {
      return false;
    }
    if (g_session.memorialDungeonState == 1 || g_session.memorialDungeonState == 2) {
      g_windowMgr.SendNotice(UIM_PUSHINTOCHATHISTORY, reinterpret_cast<std::intptr_t>(LookupMessage(MSI_CANNOT_JOIN_AND_LEAVE_PARTY_IN_MAKING_MEMORIALDUNGEON)), 0xFF, 0, 0, 0);
    }
    if (g_windowMgr.Confirm(LookupMessage(MSI_PARTY_DO_YOU_WANT_BREAKING_UP), 2, false, false, 0, "Message", 280, 120, 0) != 0xBB) {
      return true;
    }
    if (g_windowMgr.partyInvitationToWnd != nullptr) {
      g_windowMgr.CloseWindow(WID_PARTYINVITATIONTOWND);
    }
    const std::uint16_t packet = ID_CZ_REQ_LEAVE_GROUP;
    GetRagConnection().Send(GetRagConnection().GetPacketSize(packet), &packet);
    return true;
  }

  struct ModeHook : CGameMode {
    bool HasResurrectionItem() {
      if (g_resMode == 1) {
        return false;
      }
      if (g_resMode == 0 || this->scene == nullptr) {
        return (this->*g_hasResurrectionItem)();
      }
      CWorld* world = this->scene;
      return With(world->isPKZone, 0, [&] {
        return With(world->isSiegeMode, 0, [&] {
          return With(world->isEventPVPMode, 0, [&] { return (this->*g_hasResurrectionItem)(); });
        });
      });
    }

    int SendMsgDetour(int event, int a1, int a2, int a3, int a4) {
      auto original = [&] { return (this->*g_modeSendMsg)(event, a1, a2, a3, a4); };
      switch (event) {
      case MM_SWAP_EQUIPMENT:
      case MM_SWAP_EQUIPMENT_BY_INDEX:
        return g_swapShift ? Shifted(g_session.m_swapEquipmentTick, g_swapShift, original) : original();
      case MM_REQ_LEAVE_GROUP:
        return g_leaderLeave && LeaderLeave(this) ? 0 : original();
      case MM_REQ_MAKE_GUILD:
        if (g_guildInClan && this->scene && this->scene->player) {
          return With(this->scene->player->hasSp, static_cast<unsigned char>(0), original);
        }
        break;
      case MM_REQ_JOIN_GUILD:
        if (g_guildInClan && this->scene) {
          if (CGameActor* actor = this->scene->GetGameActorByAID(static_cast<std::uint32_t>(a1))) {
            return With(actor->hasSp, static_cast<unsigned char>(0), original);
          }
        }
        break;
      }
      return original();
    }

    int ProcessGroundClick(int result) {
      return Shifted(this->leftBtnClickTick, g_walkShift, [&] { return (this->*g_processGroundClick)(result); });
    }

    void ProcessActorPick(int& handled, ActorPickInfo* pick, CGameActor* actor) {
      const int saved = g_hoverActorGid;
      (this->*g_processActorPick)(handled, pick, actor);
      g_hoverActorGid = saved;
    }

    void UpdateDetour() {
      Shifted(g_followUpdateTick, g_followShift, [&] {
        if (g_followLostTick == 0) {
          (this->*g_update)();
        } else {
          Shifted(g_followLostTick, g_lostShift, [&] { (this->*g_update)(); });
        }
      });
    }
  };

  struct SwapButtonHook : UISwapBitmapButton {
    void PaintDetour() {
      Shifted(g_session.m_swapEquipmentTick, g_swapShift, [&] { (this->*g_swapPaint)(); });
    }
  };

  struct SessionHook : CSession {
    int FriendDifferent(const char*) { return 0; }
    int GuildDifferent(const char*) { return 0; }
    void InitResourceNameTables() {
      With(g_serviceType, static_cast<int>(ServiceKorea), [&] { (this->*g_initResourceNameTables)(); });
    }
  };

  struct ModelHook : C3dActor {
    void MarkOccludedDetour(const float* ray) {
      this->occlusionEnabled = 1;
      (this->*g_markOccluded)(ray);
    }
  };
}

namespace {
  void (CGameMode::*g_executeTalkType)(int, std::string*);
  int (CSession::*g_getTalkType)(const char*, int*, std::string*);
  std::string g_talkLine;  // the line GetTalkType last parsed as TT_UNKNOWN

  void SetWalkDelay(unsigned delay) {
    g_walkShift = 600u - delay;
    g_moveShift = g_walkShift > 250u ? g_walkShift - 250u : 0u;
  }

  struct TalkLineHook : CSession {
    int GetTalkTypeDetour(const char* text, int* talkType, std::string* parts) {
      const int offset = (this->*g_getTalkType)(text, talkType, parts);
      if (*talkType == TT_UNKNOWN && text != nullptr) {
        g_talkLine = text;
      } else {
        g_talkLine.clear();
      }
      return offset;
    }
  };

  struct WalkCommandHook : CGameMode {
    void ExecuteTalkTypeDetour(int talkType, std::string* arguments) {
      const std::string line = std::move(g_talkLine);
      g_talkLine.clear();
      if (talkType != TT_UNKNOWN || line.compare(0, 10, "/walkdelay") != 0 || (line.size() > 10 && line[10] != ' ')) {
        (this->*g_executeTalkType)(talkType, arguments);
        return;
      }
      char text[96];
      if (line.size() > 11) {
        const int delay = std::atoi(line.c_str() + 11);
        if (delay < 10 || delay > 1000) {
          std::sprintf(text, "walkdelay: %d ms is outside 10..1000", delay);
          g_windowMgr.SendNotice(UIM_PUSHINTOCHATHISTORY, reinterpret_cast<std::intptr_t>(text), 0x0000FF, 0, 0, 0);
          return;
        }
        SetWalkDelay(static_cast<unsigned>(delay));
      }
      std::sprintf(text, "walkdelay: %u ms", 600u - g_walkShift);
      g_windowMgr.SendNotice(UIM_PUSHINTOCHATHISTORY, reinterpret_cast<std::intptr_t>(text), 0x00FFFF, 0, 0, 0);
    }
  };
}

RO_PLUGIN_EXPORT bool RoPlugin_Init(const RoHostApi* host) {
  if (host->version < 6) {
    host->Log("%s: needs RoPluginHost API 6 for settings, found %u", kName, host->version);
    return false;
  }
  g_noGmSprite = host->SettingBool(kName, "NoGMSprite");
  g_gmWeaponTrail = g_noGmSprite && host->SettingBool(kName, "RestoreGMWeaponTrail");
  g_gvgDamage = host->SettingBool(kName, "ShowGvGDamage");
  const std::string res = host->SettingString(kName, "ResurrectionButton");
  g_resMode = res == "Hide" ? 1 : res == "Always" ? 2 : 0;
  g_swapShift = 10000u - static_cast<unsigned>(host->SettingInt(kName, "QuickSwitchDelay")) * 1000u;
  SetWalkDelay(static_cast<unsigned>(host->SettingInt(kName, "WalkDelay")));
  const bool walkCommand = host->SettingBool(kName, "WalkDelayCommand");
  g_noAutoFollow = host->SettingBool(kName, "NoAutoFollow");
  g_followShift = 1000u - static_cast<unsigned>(host->SettingInt(kName, "AutoFollowDelay"));
  g_lostShift = 10000u - static_cast<unsigned>(host->SettingInt(kName, "AutoFollowStopDelay"));
  g_leaderLeave = host->SettingBool(kName, "AllowPartyLeaderLeave");
  g_guildInClan = host->SettingBool(kName, "AllowGuildInClan");
  const bool skipFriend = host->SettingBool(kName, "SkipFriendCheck");
  const bool skipGuild = host->SettingBool(kName, "SkipGuildCheck");
  const bool culling = host->SettingBool(kName, "ModelCulling");
  g_officialPal = host->SettingBool(kName, "OfficialPal");
  const bool intravision = host->SettingBool(kName, "Intravision");
  const bool bgEmblem = host->SettingBool(kName, "ShowBGEmblem");
  const bool npcSitDead = host->SettingBool(kName, "NpcSitDead");

  bool ok = true;
  if (g_noGmSprite) {
    ok = ok && ro::Hook(host, &CPc::LoadEquipAction, &PcHook::LoadEquipAction, g_loadEquipAction, kName) &&
         ro::Hook(host, &CPc::LoadEquipSprite, &PcHook::LoadEquipSprite, g_loadEquipSprite, kName);
  }
  if (g_gmWeaponTrail) {
    ok = ok && ro::HookVirtual(host, "?SetSprWeapon@CPc@@UAEXHH@Z", &PcHook::SetSprWeaponDetour, g_setSprWeapon, kName) &&
         ro::HookVirtual(host, "?SetSprWeapon2@CPc@@UAEXHH@Z", &PcHook::SetSprWeapon2Detour, g_setSprWeapon2, kName) &&
         ro::HookVirtual(host, "?SetSprShield@CPc@@UAEXH@Z", &PcHook::SetSprShieldDetour, g_setSprShield, kName);
  }
  if (g_gvgDamage) {
    ok = ok && ro::HookVirtual(host, "?SendMsg@CGameActor@@UAEXPAVCGameObject@@_J111111@Z", &ActorHook::SendMsgDetour, g_actorSendMsg, kName);
  }
  if (g_resMode != 0) {
    ok = ok && ro::Hook(host, &CGameMode::HasResurrectionItem, &ModeHook::HasResurrectionItem, g_hasResurrectionItem, kName);
  }
  if (g_swapShift || g_leaderLeave || g_guildInClan) {
    ok = ok && ro::HookVirtual(host, "?SendMsg@CGameMode@@UAEHHHHHH@Z", &ModeHook::SendMsgDetour, g_modeSendMsg, kName);
  }
  if (g_swapShift) {
    ok = ok && ro::HookVirtual(host, "?Paint@UISwapBitmapButton@@UAEXXZ", &SwapButtonHook::PaintDetour, g_swapPaint, kName);
  }
  if (walkCommand) {
    ok = ok && ro::Hook(host, &CSession::GetTalkType, &TalkLineHook::GetTalkTypeDetour, g_getTalkType, kName) &&
         ro::Hook(host, &CGameMode::ExecuteTalkType, &WalkCommandHook::ExecuteTalkTypeDetour, g_executeTalkType, kName);
  }
  if (g_walkShift || walkCommand) {
    ok = ok && ro::Hook(host, &CGameMode::ProcessGroundClick, &ModeHook::ProcessGroundClick, g_processGroundClick, kName);
    if (g_moveShift || walkCommand) {
      ok = ok && ro::HookVirtual(host, "?SendMsg@CPlayer@@UAEXPAVCGameObject@@_J111111@Z", &PlayerMoveHook::SendMsgDetour, g_playerSendMsg,
                                 kName);
    }
  }
  if (g_noAutoFollow) {
    ok = ok && ro::Hook(host, &CGameMode::ProcessActorPick, &ModeHook::ProcessActorPick, g_processActorPick, kName);
  }
  if (g_followShift || g_lostShift) {
    ok = ok && ro::HookVirtual(host, "?Update@CGameMode@@UAEXXZ", &ModeHook::UpdateDetour, g_update, kName);
  }
  if (skipFriend) {
    ok = ok && ro::Hook(host, &CSession::IsFriendNameDifferent, &SessionHook::FriendDifferent, g_friendDifferent, kName);
  }
  if (skipGuild) {
    ok = ok && ro::Hook(host, &CSession::IsGuildMemberNameDifferent, &SessionHook::GuildDifferent, g_guildDifferent, kName);
  }
  if (culling) {
    ok = ok && ro::HookVirtual(host, "?MarkOccluded@C3dActor@@UAEXPBM@Z", &ModelHook::MarkOccludedDetour, g_markOccluded, kName);
  }
  if (g_officialPal) {
    ok = ok && ro::Hook(host, &CSession::InitResourceNameTables, &SessionHook::InitResourceNameTables, g_initResourceNameTables, kName);
  }
  if (intravision) {
    ok = ok && ro::HookVirtual(host, "?Render@CPc@@UAEXH@Z", &IntravisionPcHook::RenderDetour, g_pcRender, kName) &&
         ro::HookVirtual(host, "?Render@CNpc@@UAEXH@Z", &IntravisionNpcHook::RenderDetour, g_npcRender, kName) &&
         ro::Hook(host, &CPc::ApplyLayerEffects, &IntravisionPcHook::ApplyLayerEffects, g_applyLayerEffects, kName) &&
         ro::Hook(host, &CRenderObject::DrawSpriteEffects, &IntravisionObjectHook::DrawSpriteEffects, g_drawSpriteEffects, kName);
  }
  if (npcSitDead) {
    ok = ok && ro::HookVirtual(host, "?SendMsg@CCharacterNpc@@UAEXPAVCGameObject@@_J111111@Z", &CharacterNpcHook::SendMsgDetour,
                               g_characterNpcSendMsg, kName);
  }
  if (bgEmblem) {
    ok = ok && HookEmblemCallers(host);
  }
  return ok;
}
