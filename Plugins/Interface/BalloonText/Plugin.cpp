// Default look of the game's text balloons (NEMO ChangeUI*BalloonText*, ChangeNameBalloonFont*). Each setting is
// written after the constructor that sets the game's default, for the class it names and its subclasses:
// - UIBalloonText::UIBalloonText (every balloon): m_textColor (0xFFFFFF), m_outlineColor (0, the shadow),
//   m_fontHeight (12).
// - UITransBalloonText::UITransBalloonText (tooltip-style balloons with a frame, achievements, character info):
//   the same three plus m_borderColor (0x5C5C5C) and m_richText (0; 1 draws ^RRGGBB colour codes, NEMO's
//   "decoration").
// - UINameBalloonText::UINameBalloonText (names over characters) and UIVerticalNameBalloonText: nameWidth (0, the
//   minimum width before SetName measures the text) and monsterType (the boss/MVP icon, 0 = none).
// - UICharInfoBalloonText (character select's info balloon) has an inlined constructor: its values are applied after
//   UISelCharForUServerWnd::UpdateCharInfoBalloon, the only place that creates it, the first time it exists.
// - Name balloon font: g_nameBalloonFontHeight (13 on Korea/Indonesia, else 12) and g_serviceFlag06 (bold, same
//   service types) are set by InitializeServiceStrings; they are overwritten after it.
// A colour is "RRGGBB" text; empty keeps the game's. A number 0 keeps the game's (or -1 for the icon type).
#include "RoPlugin.h"

#include "Contents/Configuration/ServiceConfiguration.h"
#include "UI/Login/UISelCharForUServerWnd.h"
#include "UI/Text/UIBalloonText.h"
#include "UI/Text/UICharInfoBalloonText.h"
#include "UI/Text/UINameBalloonText.h"
#include "UI/Text/UITransBalloonText.h"

#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <string>

namespace {
  constexpr const char* kName = "BalloonText";

  // One class's overrides; -1 keeps the game's value.
  struct Look {
    long long text = -1;
    long long shadow = -1;
    long long border = -1;
    int fontSize = 0;
    int richText = -1;
  };

  Look g_base;      // UIBalloonText
  Look g_trans;     // UITransBalloonText
  Look g_charInfo;  // UICharInfoBalloonText
  int g_nameWidth;
  int g_verticalNameWidth;
  int g_iconType = -1;
  int g_nameFontSize;
  int g_nameBold = -1;  // -1 game's, 0 normal, 1 bold

  // "RRGGBB" (optional '#') as 0xRRGGBB, -1 for empty or invalid.
  long long ParseColor(const char* text) {
    if (text == nullptr) {
      return -1;
    }
    if (*text == '#') {
      ++text;
    }
    if (std::strlen(text) != 6) {
      return -1;
    }
    char* end = nullptr;
    const unsigned long value = std::strtoul(text, &end, 16);
    return *end == '\0' ? static_cast<long long>(value) : -1;
  }

  void ApplyBase(UIBalloonText* balloon, const Look& look) {
    if (look.text >= 0) {
      balloon->m_textColor = static_cast<std::uint32_t>(look.text);
    }
    if (look.shadow >= 0) {
      balloon->m_outlineColor = static_cast<std::uint32_t>(look.shadow);
    }
    if (look.fontSize > 0) {
      balloon->m_fontHeight = look.fontSize;
    }
    if (look.richText >= 0) {
      balloon->m_richText = static_cast<unsigned char>(look.richText);
    }
  }

  void ApplyTrans(UITransBalloonText* balloon, const Look& look) {
    ApplyBase(balloon, look);
    if (look.border >= 0) {
      balloon->m_borderColor = static_cast<std::uint32_t>(look.border);
    }
  }

  bool Changes(const Look& look) {
    return look.text >= 0 || look.shadow >= 0 || look.border >= 0 || look.fontSize > 0 || look.richText >= 0;
  }

  UIBalloonText* (UIBalloonText::*g_balloonCtor)();
  UITransBalloonText* (UITransBalloonText::*g_transCtor)();
  UINameBalloonText* (UINameBalloonText::*g_nameCtor)();
  UIVerticalNameBalloonText* (UIVerticalNameBalloonText::*g_verticalCtor)();
  void (UISelCharForUServerWnd::*g_updateCharInfo)(int, int, std::uint32_t);
  decltype(&InitializeServiceStrings) g_initializeServiceStrings;

  struct BalloonHook : UIBalloonText {
    UIBalloonText* CtorDetour() {
      UIBalloonText* self = (this->*g_balloonCtor)();
      ApplyBase(self, g_base);
      return self;
    }
  };

  struct TransHook : UITransBalloonText {
    UITransBalloonText* CtorDetour() {
      UITransBalloonText* self = (this->*g_transCtor)();
      ApplyTrans(self, g_trans);
      return self;
    }
  };

  struct NameHook : UINameBalloonText {
    UINameBalloonText* CtorDetour() {
      UINameBalloonText* self = (this->*g_nameCtor)();
      if (g_nameWidth > 0) {
        self->nameWidth = g_nameWidth;
      }
      if (g_iconType >= 0) {
        self->monsterType = static_cast<unsigned char>(g_iconType);
      }
      return self;
    }
  };

  struct VerticalHook : UIVerticalNameBalloonText {
    UIVerticalNameBalloonText* CtorDetour() {
      UIVerticalNameBalloonText* self = (this->*g_verticalCtor)();
      if (g_verticalNameWidth > 0) {
        self->nameWidth = g_verticalNameWidth;
      }
      return self;
    }
  };

  struct SelCharHook : UISelCharForUServerWnd {
    void UpdateCharInfoBalloonDetour(int x, int y, std::uint32_t color) {
      const bool created = this->characterInfoBalloon == nullptr;
      (this->*g_updateCharInfo)(x, y, color);
      if (created && this->characterInfoBalloon != nullptr) {
        ApplyTrans(this->characterInfoBalloon, g_charInfo);
      }
    }
  };

  void InitializeServiceStringsDetour(char* protection) {
    g_initializeServiceStrings(protection);
    if (g_nameFontSize > 0) {
      g_nameBalloonFontHeight = g_nameFontSize;
    }
    if (g_nameBold >= 0) {
      g_serviceFlag06 = g_nameBold != 0;
    }
  }

  Look ReadLook(const RoHostApi* host, const char* prefix, bool trans) {
    const std::string p = prefix;
    Look look;
    look.text = ParseColor(host->SettingString(kName, (p + "TextColor").c_str()));
    look.shadow = ParseColor(host->SettingString(kName, (p + "ShadowColor").c_str()));
    look.fontSize = static_cast<int>(host->SettingInt(kName, (p + "FontSize").c_str()));
    if (trans) {
      look.border = ParseColor(host->SettingString(kName, (p + "BorderColor").c_str()));
      const char* codes = host->SettingString(kName, (p + "ColorCodes").c_str());
      look.richText = std::strcmp(codes, "On") == 0 ? 1 : std::strcmp(codes, "Off") == 0 ? 0 : -1;
    }
    return look;
  }
}

RO_PLUGIN_EXPORT bool RoPlugin_Init(const RoHostApi* host) {
  if (host->version < 6) {
    host->Log("%s: needs RoPluginHost API 6 for settings, found %u", kName, host->version);
    return false;
  }
  g_base = ReadLook(host, "", false);
  g_trans = ReadLook(host, "Tooltip", true);
  g_charInfo = ReadLook(host, "CharInfo", true);
  g_nameWidth = static_cast<int>(host->SettingInt(kName, "NameWidth"));
  g_verticalNameWidth = static_cast<int>(host->SettingInt(kName, "VerticalNameWidth"));
  const char* icon = host->SettingString(kName, "NameIcon");
  g_iconType = std::strcmp(icon, "None") == 0 ? 0 : std::strcmp(icon, "Boss") == 0 ? 1 : std::strcmp(icon, "Mvp") == 0 ? 2 : -1;
  g_nameFontSize = static_cast<int>(host->SettingInt(kName, "NameFontSize"));
  const char* bold = host->SettingString(kName, "NameFontWeight");
  g_nameBold = std::strcmp(bold, "Bold") == 0 ? 1 : std::strcmp(bold, "Normal") == 0 ? 0 : -1;

  const bool base = Changes(g_base);
  const bool trans = Changes(g_trans);
  const bool charInfo = Changes(g_charInfo);
  const bool name = g_nameWidth > 0 || g_iconType >= 0;
  const bool vertical = g_verticalNameWidth > 0;
  const bool font = g_nameFontSize > 0 || g_nameBold >= 0;
  if (!base && !trans && !charInfo && !name && !vertical && !font) {
    host->Log("%s: every setting keeps the game's look, nothing to do", kName);
    return true;
  }
  return (!base || ro::HookNamed(host, "??0UIBalloonText@@QAE@XZ", &BalloonHook::CtorDetour, g_balloonCtor, kName)) &&
         (!trans || ro::HookNamed(host, "??0UITransBalloonText@@QAE@XZ", &TransHook::CtorDetour, g_transCtor, kName)) &&
         (!name || ro::HookNamed(host, "??0UINameBalloonText@@QAE@XZ", &NameHook::CtorDetour, g_nameCtor, kName)) &&
         (!vertical ||
          ro::HookNamed(host, "??0UIVerticalNameBalloonText@@QAE@XZ", &VerticalHook::CtorDetour, g_verticalCtor, kName)) &&
         (!charInfo ||
          ro::Hook(host, &UISelCharForUServerWnd::UpdateCharInfoBalloon, &SelCharHook::UpdateCharInfoBalloonDetour, g_updateCharInfo,
                   kName)) &&
         (!font || ro::Hook(host, &InitializeServiceStrings, &InitializeServiceStringsDetour, g_initializeServiceStrings, kName));
}
