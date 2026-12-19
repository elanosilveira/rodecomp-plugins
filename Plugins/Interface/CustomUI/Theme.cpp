// The built-in style sheet: every colour and metric of the windows, per theme (a class on each document's body). A
// player's CustomUI/theme.rcss is loaded after it and overrides any rule.
#include "CustomUI.h"
#include "Controls.h"

#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>

namespace {
  struct Palette {
    const char* panel;    // window background, RGB (the opacity setting is the alpha)
    const char* border;
    const char* title;    // title bar background
    const char* text;
    const char* muted;
    const char* accent;
    const char* track;    // gauge background
    const char* hover;
  };

  const Palette kDark = {"161b22", "ffffff26", "1f2630", "e9edf2", "9aa4b2", "3d7fd8", "0d1117", "ffffff18"};
  const Palette kLight = {"f4f6f9", "00000026", "e3e8ef", "1d232b", "5b6573", "2f6fcf", "d5dbe3", "00000012"};
  const Palette kClassic = {"e8eef6", "7d93b3", "a9bfdf", "20252c", "4e5a6b", "5277b4", "c4cfe0", "5277b422"};

  const Palette& Choose() {
    if (cui::g_settings.theme == "Light") {
      return kLight;
    }
    if (cui::g_settings.theme == "Classic") {
      return kClassic;
    }
    return kDark;
  }
}

cui::ThemeColours cui::CurrentColours() {
  const Palette& p = Choose();
  const auto rgb = [](const char* hex) { return static_cast<std::uint32_t>(std::strtoul(std::string(hex, 6).c_str(), nullptr, 16)); };
  const std::uint32_t panel = rgb(p.panel);
  std::uint32_t border = rgb(p.border);
  if (std::strlen(p.border) == 8) {  // translucent border: as it shows over the panel
    const std::uint32_t alpha = std::strtoul(p.border + 6, nullptr, 16);
    std::uint32_t mixed = 0;
    for (int shift = 0; shift < 24; shift += 8) {
      const std::uint32_t over = (border >> shift) & 0xff, under = (panel >> shift) & 0xff;
      mixed |= ((over * alpha + under * (255 - alpha)) / 255) << shift;
    }
    border = mixed;
  }
  return {panel, border, rgb(p.text), rgb(p.muted), rgb(p.accent), rgb(p.track)};
}

std::string cui::ThemeSheet() {
  const Palette& p = Choose();
  char alpha[3];
  std::snprintf(alpha, sizeof(alpha), "%02x", static_cast<int>(g_settings.opacity * 255.0f + 0.5f));
  std::string css = R"(
body { display: block; font-family: "Segoe UI"; font-size: 14dp; color: #TEXT; position: absolute;
       background-color: #PANELALPHA; border: 1dp #BORDER; border-radius: 8dp; }
div { display: block; }
/* Flex rows must not crush labels and buttons into one-letter columns. */
.cui-tab, .cui-button, .cui-icon-button, .menu-tile, .cui-bar-slot, .cui-bar-btn, .cui-bar-grip {
  flex-shrink: 0; white-space: nowrap; }
/* No overflow on the body: RmlUi then sizes an auto-width window to zero. Inner panels scroll instead. */
.cui-window { max-width: 100%; }
.cui-basicinfo { width: 266dp; }
.cui-status { width: 474dp; }
.cui-content.cui-columns { display: flex; flex-wrap: wrap; justify-content: space-between; }
.cui-column { display: block; width: 48%; min-width: 0; }
.cui-attributes .cui-row { height: 22dp; line-height: 22dp; }
.cui-attributes .cui-row:hover, .cui-equip:hover, .cui-skill:hover { background-color: #HOVER; }
.cui-attributes .cui-icon-button { margin-left: 10dp; background-color: #ACCENT66; }
.cui-section { display: block; font-weight: bold; margin-bottom: 4dp; }
.cui-empty { display: block; text-align: center; padding: 18dp 8dp; color: #MUTED; }
.cui-stat-name { display: inline-block; width: 30dp; color: #MUTED; }
.cui-stat-value { display: inline-block; width: 46dp; text-align: right; margin-right: 6dp; font-weight: bold; }
.cui-icon-button.disabled { opacity: 0.45; pointer-events: none; }
.cui-title { display: block; position: relative; height: 32dp; padding: 0 10dp; background-color: #TITLE;
             border-radius: 8dp 8dp 0 0; border-bottom: 1dp #BORDER; cursor: move; }
.cui-title:hover { background-color: #ACCENT44; }
.cui-title:active { background-color: #ACCENT88; }
.cui-title-text { display: block; margin-right: 32dp; font-size: 14dp; font-weight: bold; line-height: 32dp;
                  white-space: nowrap; overflow: hidden; text-overflow: ellipsis; pointer-events: none; }
.cui-title-buttons { position: absolute; right: 4dp; top: 2dp; drag: block; }
.cui-icon-button { display: inline-block; width: 28dp; height: 28dp; line-height: 28dp; text-align: center;
                   border-radius: 5dp; color: #TEXT; font-size: 16dp; margin-left: 2dp; cursor: pointer; drag: block; }
.cui-icon-button:hover { background-color: #HOVER; color: #TEXT; }
.cui-content { display: block; padding: 6dp 10dp 8dp 10dp; }
.cui-row { display: block; position: relative; height: 24dp; line-height: 24dp; }
.cui-name { font-size: 14dp; font-weight: bold; }
.cui-muted { color: #MUTED; font-size: 12dp; }
.cui-right { display: block; position: absolute; right: 0; top: 0; width: 60%; text-align: right;
             white-space: nowrap; overflow: hidden; text-overflow: ellipsis; }
.cui-basicinfo .cui-right, .cui-inventory .cui-right { width: 46%; }
.cui-gauge { display: block; position: relative; height: 14dp; margin: 3dp 0; border-radius: 4dp;
             background-color: #TRACK; }
.cui-gauge-fill { display: block; position: absolute; left: 0; top: 0; height: 100%; border-radius: 4dp;
                  transition: width 0.25s cubic-out; }
.cui-gauge-text { display: block; position: absolute; left: 0; right: 0; top: 0; text-align: center; font-size: 11dp;
                  line-height: 14dp; color: #ffffff; font-effect: outline(1px #000000aa); }
.cui-gauge-label { display: block; position: absolute; left: 6dp; top: 0; font-size: 10dp; line-height: 14dp;
                   font-weight: bold; color: #ffffffcc; font-effect: outline(1px #00000088); }
.cui-gauge.thin { height: 6dp; margin: 2dp 0; }
.hp .cui-gauge-fill { background-color: #3fb950; }
.hp.low .cui-gauge-fill { background-color: #e5534b; }
.sp .cui-gauge-fill { background-color: #388bfd; }
.ap .cui-gauge-fill { background-color: #d29922; }
.base .cui-gauge-fill { background-color: #e3a33b; }
.job .cui-gauge-fill { background-color: #8957e5; }
.cui-warn { color: #e5534b; }
.cui-buttons { display: flex; flex-wrap: wrap; justify-content: space-between; margin-top: 6dp; }
.cui-buttons .cui-button { width: 31%; padding: 0; text-align: center; margin: 0 0 5dp 0; }
.cui-button { display: inline-block; padding: 0 9dp; line-height: 28dp; margin: 0 3dp 3dp 0; border-radius: 5dp; font-size: 13dp;
              background-color: #HOVER; color: #TEXT; cursor: pointer; transition: background-color 0.1s; }
.cui-button:hover { background-color: #ACCENT66; }
.cui-button:active { background-color: #ACCENT; }
.cui-inventory { width: 300dp; }
.cui-equipment { width: 412dp; }
.cui-skills { width: 300dp; }
.cui-tabs { display: block; padding: 4dp 8dp 0 8dp; border-bottom: 1dp #BORDER; }
.cui-tab { display: inline-block; padding: 0 9dp; line-height: 28dp; margin-right: 2dp; font-size: 13dp; color: #MUTED; cursor: pointer;
           border-radius: 4dp 4dp 0 0; }
.cui-tab:hover { color: #TEXT; background-color: #HOVER; }
.cui-tab.selected { color: #TEXT; background-color: #ACCENT66; }
.cui-grid { display: block; height: 216dp; overflow-y: auto; margin-bottom: 4dp; }
.cui-slot { display: inline-block; position: relative; width: 32dp; height: 32dp; margin: 1dp; border-radius: 4dp;
            background-color: #TRACK; vertical-align: middle; }
.cui-grid .cui-slot:hover, .cui-equip:hover .cui-slot, .cui-skill:hover .cui-slot { background-color: #ACCENT66; }
.cui-slot img { position: absolute; left: 4dp; top: 4dp; width: 24dp; height: 24dp; }
.cui-slot-count { position: absolute; right: 2dp; bottom: 0; font-size: 10dp; color: #ffffff;
                  font-effect: outline(1px #000000cc); }
.cui-equip { display: block; height: 36dp; margin-bottom: 2dp; cursor: pointer; }
.cui-equip-text { display: inline-block; margin-left: 6dp; vertical-align: middle; font-size: 13dp; line-height: 16dp; width: 74%; }
.cui-equip-text div, .cui-skill-text div { white-space: nowrap; overflow: hidden; text-overflow: ellipsis; }
.cui-list { display: block; height: 260dp; overflow-y: auto; margin-bottom: 4dp; }
.cui-skill { display: block; position: relative; height: 36dp; margin-bottom: 2dp; cursor: pointer; }
.cui-skill.unlearned { opacity: 0.5; }
.cui-skill-text { display: inline-block; margin-left: 4dp; vertical-align: middle; width: 68%; font-size: 13dp; line-height: 16dp; }
.cui-skill-up { position: absolute; right: 4dp; top: 4dp; background-color: #ACCENT66; color: #TEXT; }
scrollbarvertical { width: 12dp; margin-left: 2dp; }
scrollbarvertical slidertrack { background-color: #TRACK; border-radius: 3dp; }
scrollbarvertical sliderbar { background-color: #MUTED; border-radius: 3dp; min-height: 16dp; }
scrollbarvertical sliderarrowdec, scrollbarvertical sliderarrowinc { width: 0; height: 0; }
.cui-hover, .cui-tooltip, .cui-roundtooltip { box-sizing: border-box; max-width: 96%; width: 340dp;
  max-height: 94%; padding: 9dp 12dp; overflow-x: hidden; overflow-y: auto; word-break: break-word; }
.cui-tooltip, .cui-roundtooltip { pointer-events: none; }
/* Hints size to their text (a one-word hint is a small chip); long ones wrap at the old width. */
.cui-hover { width: auto; max-width: 340dp; padding: 6dp 10dp; }
.cui-tooltip-title { display: block; font-weight: bold; word-break: break-word; }
.cui-tooltip-body { display: block; margin-top: 5dp; white-space: normal; word-break: break-word; font-size: 13dp; line-height: 18dp; }
.cui-tooltip-body:empty { display: none; }
.cui-link { color: #155392; text-decoration: underline; cursor: pointer; pointer-events: auto; word-break: break-word; }
.theme-dark .cui-link { color: #89caff; }
.cui-link:hover { background-color: #ACCENT44; }
)";
  css += MapSheet();
  css += MinimapSheet();
  css += GuildSheet();
  css += QuestsSheet();
  css += QuestDetailSheet();
  css += FriendsSheet();
  css += EscOptionSheet();
  css += OptionsSheet();
  css += ControlsSheet();
  css += MenuSheet();
  css += EquipmentSheet();
#define CUI_WINDOW_SHARED(Name, Key)
#define CUI_WINDOW(Name, Key) css += Name##Sheet();
#include "AdditionalWindows.inc"
#undef CUI_WINDOW
#undef CUI_WINDOW_SHARED
  const auto replace = [&css](const std::string& key, const std::string& value) {
    for (size_t at = css.find(key); at != std::string::npos; at = css.find(key, at + value.size())) {
      css.replace(at, key.size(), value);
    }
  };
  replace("#PANELALPHA", std::string("#") + p.panel + alpha);
  replace("#PANEL", std::string("#") + p.panel);  // after #PANELALPHA, which it prefixes
  replace("#BORDER", std::string("#") + p.border);
  replace("#TITLE", std::string("#") + p.title);
  replace("#TEXT", std::string("#") + p.text);
  replace("#MUTED", std::string("#") + p.muted);
  replace("#ACCENT", std::string("#") + p.accent);
  replace("#TRACK", std::string("#") + p.track);
  replace("#HOVER", std::string("#") + p.hover);
  return css;
}
