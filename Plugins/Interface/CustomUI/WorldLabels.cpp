// Labels the game draws over the 3D world, in the theme's colours. Each is a game window whose surface the game
// repaints only when it changes, so restyling its Paint costs nothing per frame and clicks work as before. The game's
// own colours stay in its fields (set for the original call only, then put back), so a theme change or CustomUI
// switched off in game (cui::Enabled, every detour then only calls the original) repaints them from the game's values;
// Engine.cpp invalidates the windows then.
// - UIPlayerGage::Paint (HP/SP bar under player characters, homunculi, mercenaries, pets): the gauge colours
//   (colors[], COLORREF) are the theme's track, border and gauge colours while the original paints.
// - CSignBoardWnd::Paint (text signboards above NPCs): a rounded theme panel with the board's icon replaces the
//   bg_signboard.bmp bitmap; its text takes the theme's text colour. Off, CSignBoardWnd::ApplyColor gives the text
//   the board's own colour back.
// - UITransBalloonText::Paint (chat and status balloons): the default grey outline becomes the theme's border; default
//   white text takes the theme's text colour. UITransBalloonText::GetTransBoxInfo: its default translucent black box
//   becomes the theme's panel. Balloons the game gave their own colours keep them; its subclasses (their own Paint)
//   keep the game's look.
// - UIWindow::GetTransBoxInfo for name balloons (UINameBalloonText and its vertical form, which keep the base
//   version): a translucent theme panel behind each name, the way UITransBalloonText gets its box, so names stay
//   readable over a busy scene while the world shows through. Names keep the game's colours (party, guild, PK, GM),
//   which carry meaning; only the default white becomes the theme's text colour.
#include "RoPlugin.h"

#include "CustomUI.h"

#include "Contents/SignBoard/SignBoard.h"
#include "Resource/Bitmap/BitmapResource.h"
#include "Resource/Bitmap/TextureNames.h"
#include "Resource/ResourceMgr.h"
#include "UI/Gauges/UIPcGage.h"
#include "UI/Text/UINameBalloonText.h"
#include "UI/Text/UIStaticText.h"
#include "UI/Text/UITransBalloonText.h"

#include <cstdint>
#include <cstring>
#include <typeinfo>

namespace {
  using cui::kName;

  constexpr std::uint32_t kMagentaKey = 0xFFFF00FF;
  constexpr std::uint32_t kBalloonBox = 0x66000000;  // UITransBalloonText::OnCreate
  constexpr std::uint32_t kBalloonBorder = 0x005C5C5C;  // UITransBalloonText::UITransBalloonText (6052956)
  constexpr std::uint32_t kWhite = 0x00FFFFFF;

  void (UIPlayerGage::*g_gagePaint)();
  void (CSignBoardWnd::*g_signPaint)();
  void (UITransBalloonText::*g_balloonPaint)();
  bool (UITransBalloonText::*g_balloonBox)(void*);
  bool (UIWindow::*g_transBox)(void*);
  void (UINameBalloonText::*g_namePaint)();
  void (UIVerticalNameBalloonText::*g_verticalNamePaint)();

  // 0xRRGGBB to GDI's 0x00BBGGRR.
  std::uint32_t Gdi(std::uint32_t rgb) { return ((rgb & 0xff) << 16) | (rgb & 0xff00) | ((rgb >> 16) & 0xff); }

  struct GageHook : UIPlayerGage {
    void PaintDetour() {
      if (!cui::Enabled()) return (this->*g_gagePaint)();
      decltype(this->colors) game;
      std::memcpy(game, this->colors, sizeof(game));
      const auto c = cui::CurrentColours();
      this->colors[0] = Gdi(c.border);  // frame
      this->colors[1] = Gdi(c.track);   // empty part
      this->colors[2] = Gdi(0x3fb950);  // HP, as the Basic Info gauges
      this->colors[3] = Gdi(0x388bfd);  // SP
      this->colors[4] = Gdi(0xe5534b);  // HP under a quarter
      this->colors[5] = Gdi(0x3fb950);  // pet intimacy
      this->colors[6] = Gdi(0xe5534b);  // pet intimacy under a quarter
      this->colors[7] = Gdi(c.accent);  // AP
      (this->*g_gagePaint)();
      std::memcpy(this->colors, game, sizeof(game));
    }
  };

  struct SignHook : CSignBoardWnd {
    void PaintDetour() {
      if (!cui::Enabled()) {
        (this->*g_signPaint)();
        if (this->text) this->ApplyColor();
        return;
      }
      const auto c = cui::CurrentColours();
      const int width = this->geometry.width, height = this->geometry.height;
      this->ClearSurface(kMagentaKey);
      this->DrawFilledRoundedOutline(0, 0, width, height, Gdi(c.panel));
      this->DrawRoundedOutline(0, 0, width, height, Gdi(c.border));
      if (auto* icon = static_cast<CBitmapRes*>(ResourceMgr::Instance().Load(Resolve(this->iconPath.c_str())))) {
        this->DrawBitmap(5, 5, icon, true);
      }
      // The text is a child window painted on its own: recolour it once, which repaints it.
      const int red = (c.text >> 16) & 0xff, green = (c.text >> 8) & 0xff, blue = c.text & 0xff;
      if (this->text && (this->text->red != red || this->text->green != green || this->text->blue != blue)) {
        this->text->SetColor(red, green, blue);
      }
    }
  };

  struct BalloonHook : UITransBalloonText {
    void PaintDetour() {
      if (!cui::Enabled()) return (this->*g_balloonPaint)();
      const std::uint32_t border = this->m_borderColor, text = this->m_textColor, outline = this->m_outlineColor;
      const auto c = cui::CurrentColours();
      if (border == kBalloonBorder) this->m_borderColor = Gdi(c.border);
      if (text == kWhite) {
        this->m_textColor = Gdi(c.text);
        this->m_outlineColor = Gdi(c.panel);
      }
      (this->*g_balloonPaint)();
      this->m_borderColor = border, this->m_textColor = text, this->m_outlineColor = outline;
    }

    bool GetTransBoxInfoDetour(void* output) {
      const bool result = (this->*g_balloonBox)(output);
      auto& box = *static_cast<BalloonRectangle*>(output);
      if (box.color == kBalloonBox && cui::Enabled() && typeid(*this) == typeid(UITransBalloonText)) {
        const auto alpha = static_cast<std::uint32_t>(cui::g_settings.opacity * 255.0f + 0.5f);
        box.color = (alpha << 24) | cui::CurrentColours().panel;  // DrawAlphaRectangle takes 0xAARRGGBB
      }
      return result;
    }
  };

  // Default white name text in the theme's colour, outlined in the panel colour so it stays crisp on the box.
  void ThemeName(UIBalloonText& balloon) {
    const auto c = cui::CurrentColours();
    if (balloon.m_textColor == kWhite) balloon.m_textColor = Gdi(c.text);
    if (balloon.m_outlineColor == 0) balloon.m_outlineColor = Gdi(c.panel);
  }

  // Paints `balloon` with `paint` in the theme, its own colours kept in it.
  template <class Balloon>
  void PaintName(Balloon& balloon, void (Balloon::*paint)()) {
    if (!cui::Enabled()) return (balloon.*paint)();
    const std::uint32_t text = balloon.m_textColor, outline = balloon.m_outlineColor;
    ThemeName(balloon);
    (balloon.*paint)();
    balloon.m_textColor = text, balloon.m_outlineColor = outline;
  }

  struct NameHook : UINameBalloonText {
    void PaintDetour() { PaintName<UINameBalloonText>(*this, g_namePaint); }
  };

  struct VerticalNameHook : UIVerticalNameBalloonText {
    void PaintDetour() { PaintName<UIVerticalNameBalloonText>(*this, g_verticalNamePaint); }
  };

  struct TransBoxHook : UIWindow {
    bool GetTransBoxInfoDetour(void* output) {
      const std::type_info& type = typeid(*this);
      if (!cui::Enabled() || (type != typeid(UINameBalloonText) && type != typeid(UIVerticalNameBalloonText))) {
        return (this->*g_transBox)(output);
      }
      const auto c = cui::CurrentColours();
      // Lighter than the windows: a crowd of names must not hide the scene.
      const auto alpha = static_cast<std::uint32_t>(cui::g_settings.opacity * 0.7f * 255.0f + 0.5f);
      auto& box = *static_cast<BalloonRectangle*>(output);
      box = {this->geometry.x, this->geometry.y, this->geometry.width, this->geometry.height, 0, (alpha << 24) | c.panel, 0};
      return true;
    }
  };
}

bool cui::InstallWorldLabels(const RoHostApi* host) {
  return ro::HookVirtual<&UIPlayerGage::Paint>(host, &GageHook::PaintDetour, g_gagePaint, kName) &&
         ro::HookVirtual<&CSignBoardWnd::Paint>(host, &SignHook::PaintDetour, g_signPaint, kName) &&
         ro::HookVirtual<&UITransBalloonText::Paint>(host, &BalloonHook::PaintDetour, g_balloonPaint, kName) &&
         ro::HookVirtual<&UITransBalloonText::GetTransBoxInfo>(host, &BalloonHook::GetTransBoxInfoDetour, g_balloonBox, kName) &&
         ro::HookVirtual<&UINameBalloonText::Paint>(host, &NameHook::PaintDetour, g_namePaint, kName) &&
         ro::HookVirtual<&UIVerticalNameBalloonText::Paint>(host, &VerticalNameHook::PaintDetour, g_verticalNamePaint, kName) &&
         ro::HookVirtual<&UIWindow::GetTransBoxInfo>(host, &TransBoxHook::GetTransBoxInfoDetour, g_transBox, kName);
}
