// Colours a character's text by its @font value (render.font, 1-9; your own is g_session.chatFont), as WARP NameColor.
// Font 0 keeps the game's colour. Per Scope:
// - Foot: CGameMode::PlaceWindowAtActor places the pointed-at name (nameBalloon / itemNameBalloon) after
//   UpdateNameBalloon set its colour; the detour recolours it for player characters (render.isCharacter). As WARP,
//   your own name and actors whose emblemVersion is your account use your font.
// - OverHead: CGameActor::SendMsg(AM_CHAT) builds the chat bubble with m_fontMode = the font, which picks one of the
//   @font typefaces. The detour runs it with the font cleared (normal typeface, sizes fitted to it) and then colours
//   the bubble, replacing any line colours (WARP's over-head part does the same in UITransBalloonText::Paint).
// CPc / CPlayer::SendMsg call CGameActor::SendMsg directly, so hooking that body covers every actor.
#include "RoPlugin.h"

#include "Client/Mode/CGameMode.h"
#include "Client/Mode/ModeMgr.h"
#include "Client/Session/Session.h"
#include "Contents/Actors/ActorEnums.h"
#include "Contents/Actors/GameActor.h"
#include "Contents/Actors/RenderObject.h"
#include "UI/Text/UINameBalloonText.h"
#include "UI/Text/UITransBalloonText.h"
#include "../../System/GameControl/GameControlApi.h"

#include <cstdint>
#include <cstdio>
#include <string>

namespace {
  constexpr const char* kName = "NameColors";

  std::uint32_t g_colors[10];  // 0x00BBGGRR per font; [0] unused
  // Panel switches; each only matters when its hook is installed.
  bool g_footOn = true;
  bool g_overHeadOn = true;
  bool g_footHooked;
  bool g_overHeadHooked;

  // "RRGGBB" or "#RRGGBB" -> 0x00BBGGRR; false when malformed.
  bool ParseColor(const char* text, std::uint32_t& out) {
    if (*text == '#') {
      ++text;
    }
    std::uint32_t rgb = 0;
    int digits = 0;
    for (; *text; ++text, ++digits) {
      const char c = *text;
      int v;
      if (c >= '0' && c <= '9') {
        v = c - '0';
      } else if (c >= 'a' && c <= 'f') {
        v = c - 'a' + 10;
      } else if (c >= 'A' && c <= 'F') {
        v = c - 'A' + 10;
      } else {
        return false;
      }
      rgb = (rgb << 4) | static_cast<std::uint32_t>(v);
    }
    if (digits != 6) {
      return false;
    }
    out = ((rgb & 0xFF) << 16) | (rgb & 0xFF00) | ((rgb >> 16) & 0xFF);
    return true;
  }

  bool HasColor(unsigned font) {
    return font >= 1 && font <= 9;
  }

  void (CGameMode::*g_placeWindowAtActor)(UIWindow*, CRenderObject*);
  void (CGameActor::*g_actorSendMsg)(CGameObject*, std::int64_t, std::int64_t, std::int64_t, std::int64_t, std::int64_t, std::int64_t,
                                     std::int64_t);

  struct ModeHook : CGameMode {
    void PlaceWindowAtActorDetour(UIWindow* window, CRenderObject* actor) {
      if (g_footOn && (window == this->nameBalloon || window == this->itemNameBalloon) && actor->render.isCharacter) {
        const std::uint32_t self = g_session.m_aid;
        const unsigned font = actor->render.accountId == self || static_cast<CGameActor*>(actor)->emblemVersion == static_cast<int>(self)
                                ? static_cast<unsigned char>(g_session.chatFont)
                                : actor->render.font;
        if (HasColor(font)) {
          UINameBalloonText* balloon = static_cast<UINameBalloonText*>(window);
          if (balloon->m_textColor != g_colors[font] || balloon->m_outlineColor != 0) {
            balloon->m_textColor = g_colors[font];
            balloon->m_outlineColor = 0;
            balloon->Invalidate();
          }
        }
      }
      (this->*g_placeWindowAtActor)(window, actor);
    }
  };

  struct ActorHook : CGameActor {
    void SendMsgDetour(CGameObject* sender, std::int64_t message, std::int64_t b, std::int64_t c, std::int64_t d, std::int64_t e,
                       std::int64_t f, std::int64_t g) {
      if (!g_overHeadOn || message != AM_CHAT) {
        (this->*g_actorSendMsg)(sender, message, b, c, d, e, f, g);
        return;
      }
      const bool self = this->render.accountId == g_session.m_aid;
      const unsigned font = self ? static_cast<unsigned char>(g_session.chatFont) : this->render.font;
      if (!HasColor(font)) {
        (this->*g_actorSendMsg)(sender, message, b, c, d, e, f, g);
        return;
      }
      if (self) {
        const std::int8_t saved = g_session.chatFont;
        g_session.chatFont = 0;
        (this->*g_actorSendMsg)(sender, message, b, c, d, e, f, g);
        g_session.chatFont = saved;
      } else {
        const std::uint16_t saved = this->render.font;
        this->render.font = 0;
        (this->*g_actorSendMsg)(sender, message, b, c, d, e, f, g);
        this->render.font = saved;
      }
      if (this->actorWindows[0] != nullptr) {
        UITransBalloonText* balloon = static_cast<UITransBalloonText*>(this->actorWindows[0]);
        balloon->m_textColor = g_colors[font];
        balloon->m_lineColors.clear();
        balloon->Invalidate();
      }
    }
  };

  using gamecontrol::ControlKind;
  const gamecontrol::PanelControl kFoot = {L"Names", ControlKind::Toggle, nullptr, 0, 1, [](CGameMode&) { return int(g_footOn); },
                                           [](CGameMode&, int v) { g_footOn = v != 0; }};
  const gamecontrol::PanelControl kOverHead = {L"New chat bubbles", ControlKind::Toggle, nullptr, 0, 1,
                                               [](CGameMode&) { return int(g_overHeadOn); },
                                               [](CGameMode&, int v) { g_overHeadOn = v != 0; }};
  gamecontrol::PanelControl g_controls[2];
  gamecontrol::ExtensionPanel g_panel = {L"Name colors", L"Colours by @font; off shows the game's colours.", g_controls, 0,
                                         [](CGameMode&, wchar_t* text, unsigned size) {
                                           const unsigned font = static_cast<unsigned char>(g_session.chatFont);
                                           if (HasColor(font)) {
                                             const std::uint32_t c = g_colors[font];
                                             swprintf_s(text, size, L"Your font %u: %02X%02X%02X", font, c & 0xFF, (c >> 8) & 0xFF, (c >> 16) & 0xFF);
                                           } else {
                                             swprintf_s(text, size, L"Your font %u: game colour", font);
                                           }
                                         }};
}

RO_PLUGIN_EXPORT const wchar_t* GameControl_PageV1() { return L"Interface/Names & labels"; }

RO_PLUGIN_EXPORT const gamecontrol::ExtensionPanel* GameControl_GetPanelV1() { return g_panel.count ? &g_panel : nullptr; }

RO_PLUGIN_EXPORT bool RoPlugin_Init(const RoHostApi* host) {
  if (host->version < 6) {
    host->Log("%s: needs RoPluginHost API 6 for settings, found %u", kName, host->version);
    return false;
  }
  const std::string scope = host->SettingString(kName, "Scope");
  const bool overHead = scope == "Both" || scope == "OverHead";
  const bool foot = scope == "Both" || scope == "Foot";
  if (!overHead && !foot) {
    host->Log("%s: Scope off, nothing to do", kName);
    return true;
  }
  for (int font = 1; font <= 9; ++font) {
    const char key[] = {'F', 'o', 'n', 't', static_cast<char>('0' + font), '\0'};
    const char* text = host->SettingString(kName, key);
    if (!ParseColor(text, g_colors[font])) {
      host->Log("%s: %s colour \"%s\" is not RRGGBB", kName, key, text);
      return false;
    }
  }

  bool ok = true;
  if (foot) {
    ok = ok && (g_footHooked = ro::Hook(host, &CGameMode::PlaceWindowAtActor, &ModeHook::PlaceWindowAtActorDetour, g_placeWindowAtActor, kName));
  }
  if (overHead) {
    ok = ok && (g_overHeadHooked = ro::HookVirtual<&CGameActor::SendMsg>(host, &ActorHook::SendMsgDetour, g_actorSendMsg, kName));
  }
  if (ok) {
    if (g_footHooked) g_controls[g_panel.count++] = kFoot;
    if (g_overHeadHooked) g_controls[g_panel.count++] = kOverHead;
  }
  host->Log("%s: colouring %s", kName, overHead && foot ? "chat bubbles and names" : overHead ? "chat bubbles" : "names");
  return ok;
}
