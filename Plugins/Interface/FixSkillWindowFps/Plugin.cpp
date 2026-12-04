// The skill window (Alt+S, full layout) and the equipment window (Alt+Q) repainted themselves on every frame:
// UIWindowMgr::ProcessMouse (WindowMouseHit.cpp) calls skillListWnd->Invalidate() and equipWnd->Invalidate() each
// frame for the character drawn in them, and also invalidates the hovered window's root each frame. A full Paint of
// either re-renders every icon and text in it (about 14-20 ms for the skill window), so the game lost most of its FPS
// while one was open.
//
// Everything else these windows show already invalidates them when it changes: their own handlers (mouse, wheel,
// drag and drop, SendMsg: tabs, scrolling, resize, level-ups, UM_REFRESH), CSession::NotifySkillWindows
// (UM_REFRESHITEM on skill and skill-point packets) and UIWindowMgr::InvalidateFrames, which equip/unequip and status
// packets call and which repaints every window whose NeedsFrameRefresh is true (UIEquipWnd's is) through
// InvalidateChildren. So, for each of the two windows:
// - an Invalidate made by ProcessMouse itself (not from inside one of the window's own handlers) is dropped unless
//   the character can have changed: for the skill window when the animation step (timeGetTime() - m_lastTick) / 300,
//   which DrawCharacter's frame is derived from, has moved on since the last paint; for the equipment window while
//   it shows a robe on its character (FuncDrawWNDChar's only time-dependent layers: CSession::GetSyncedFrame);
// - such a character-only repaint restores the window as it was before the character was drawn (a copy kept by the
//   last full paint) and draws the character and what Paint draws after it; any other invalidation is a full paint.
// - OnCreate of either window drops the kept copy: a reopened window can get the closed one's address.
// - Another player's equipment window (also a UIEquipWnd) keeps the game's Paint.
// Both Paints are the rodecomp bodies (UINewSkillListWnd.cpp, UIChooseSellBuyWnd.cpp) with that split; the skill one
// also loads the skill_upbar_mid bitmap once before its tiling loop instead of on every pass and null-guards
// skill_botbar_mid.
#include "RoPlugin.h"

#include "Client/Session/Session.h"
#include "Contents/Tables/MessageTable.h"
#include "Render/DeviceContext/DCBitmap.h"
#include "Resource/Bitmap/BitmapResource.h"
#include "Resource/Bitmap/TextureNames.h"
#include "Resource/MSGSTRINGID.h"
#include "Resource/ResourceMgr.h"
#include "UI/Acceptance/AcceptanceEnums.h"
#include "UI/Buttons/UIBitmapButton.h"
#include "UI/Items/UIEquipWnd.h"
#include "UI/Items/UISwapEquipmentWnd.h"
#include "UI/Lists/UITabControl.h"
#include "UI/Login/FuncDrawWNDChar.h"
#include "UI/Skill/UINewSkillListWnd.h"
#include "UI/Window/UIEnums.h"
#include "UI/Window/UIWindow.h"
#include "UI/Window/UIWindowMgr.h"
#include "Utility/Text/FormatString.h"

#include <windows.h>

#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

namespace {
  constexpr const char* kName = "FixSkillWindowFps";

  /// One window's last full paint: the window, its surface before the character was drawn, and whether anything but
  /// the character has invalidated it since.
  struct PaintCache {
    const UIWindow* painted = nullptr;
    std::vector<std::uint32_t> background;
    std::uint32_t width = 0;
    std::uint32_t height = 0;
    bool full = true;

    static BitmapPixels* Pixels(UIWindow* window) {
      CDCBitmap* surface = static_cast<CDCBitmap*>(window->geometry.surface);
      return surface && surface->m_bitmap.pixels ? &surface->m_bitmap : nullptr;
    }

    void Save(UIWindow* window) {
      const BitmapPixels* pixels = Pixels(window);
      if (!pixels) {
        this->background.clear();
        return;
      }
      this->width = pixels->width;
      this->height = pixels->height;
      this->background.assign(pixels->pixels, pixels->pixels + static_cast<std::size_t>(pixels->width) * pixels->height);
    }

    /// A new window (possibly at a closed one's address) starts with a full paint.
    void Reset() {
      this->painted = nullptr;
      this->full = true;
    }

    void Painted(UIWindow* window) {
      this->painted = window;
      this->full = false;
    }

    /// The window can be brought back to its state before the character was drawn.
    bool CanRestore(UIWindow* window) {
      const BitmapPixels* pixels = Pixels(window);
      return !this->full && this->painted == window && pixels && pixels->width == this->width && pixels->height == this->height &&
             this->background.size() == static_cast<std::size_t>(this->width) * this->height;
    }

    void Restore(UIWindow* window) {
      BitmapPixels* pixels = Pixels(window);
      std::memcpy(pixels->pixels, this->background.data(), this->background.size() * sizeof(std::uint32_t));
      pixels->dirty = true;
    }
  };

  PaintCache g_skill;
  PaintCache g_equip;
  unsigned g_skillStep;

  // ProcessMouse is running; the depth of the two windows' own handlers inside it.
  int g_processMouseDepth;
  int g_handlerDepth;

  void (UIWindow::*g_invalidate)();
  void (UIWindow::*g_invalidateChildren)();
  int (UIWindowMgr::*g_processMouse)();

  void (UINewSkillListWnd::*g_skillPaint)();
  void (UINewSkillListWnd::*g_skillLBtnDown)(int, int);
  void (UINewSkillListWnd::*g_skillLBtnDblClk)(int, int);
  void (UINewSkillListWnd::*g_skillLBtnUp)(int, int);
  void (UINewSkillListWnd::*g_skillRBtnUp)(int, int);
  void (UINewSkillListWnd::*g_skillMouseHover)(int, int);
  void (UINewSkillListWnd::*g_skillWheel)(int);
  int (UINewSkillListWnd::*g_skillSendMsg)(UIWindow*, int, std::intptr_t, std::intptr_t, std::intptr_t, std::intptr_t);
  void (UINewSkillListWnd::*g_skillOnCreate)(int, int);

  void (UIEquipWnd::*g_equipPaint)();
  void (UIEquipWnd::*g_equipLBtnDown)(int, int);
  void (UIEquipWnd::*g_equipLBtnDblClk)(int, int);
  void (UIEquipWnd::*g_equipLBtnUp)(int, int);
  void (UIEquipWnd::*g_equipRBtnDown)(int, int);
  void (UIEquipWnd::*g_equipMouseMove)(int, int);
  void (UIEquipWnd::*g_equipMouseHover)(int, int);
  void (UIEquipWnd::*g_equipWheel)(int);
  void (UIEquipWnd::*g_equipDragAndDrop)(int, int, std::intptr_t);
  int (UIEquipWnd::*g_equipSendMsg)(UIWindow*, int, std::intptr_t, std::intptr_t, std::intptr_t, std::intptr_t);
  void (UIEquipWnd::*g_equipOnCreate)(int, int);

  CBitmapRes* LoadBitmap(const char* name) {
    return static_cast<CBitmapRes*>(ResourceMgr::Instance().Load(Resolve(name)));
  }

  UIWindow* SkillWindow() {
    return reinterpret_cast<UIWindow*>(g_windowMgr.skillListWnd);
  }

  UIWindow* EquipWindow() {
    return reinterpret_cast<UIWindow*>(g_windowMgr.equipWnd);
  }

  /// The value DrawCharacter's frame is a function of: frame = step / frameCount.
  unsigned AnimationStep(const UINewSkillListWnd* window) {
    return static_cast<unsigned>(static_cast<int>(static_cast<float>(timeGetTime() - window->m_lastTick) / 300.0f));
  }

  bool SkillCharacterOnly(UINewSkillListWnd* window) {
    return g_session.m_simplifiedSkillList == 0 && g_skill.CanRestore(window);
  }

  bool ShowsCharacter(const UIEquipWnd* window) {
    return window->geometry.height != 17 && (window->m_page == EQUIPMENT_PAGE_NORMAL || window->m_page == EQUIPMENT_PAGE_COSTUME);
  }

  bool EquipCharacterOnly(UIEquipWnd* window) {
    return ShowsCharacter(window) && g_equip.CanRestore(window);
  }

  /// Marks the two windows' own handlers, whose invalidations always mean a full paint.
  struct HandlerScope {
    HandlerScope() {
      ++g_handlerDepth;
    }
    ~HandlerScope() {
      --g_handlerDepth;
    }
  };

  struct WindowHook : UIWindow {
    void InvalidateDetour() {
      const bool fromProcessMouse = g_processMouseDepth != 0 && g_handlerDepth == 0;
      if (this == SkillWindow()) {
        if (!fromProcessMouse) {
          g_skill.full = true;
        } else {
          UINewSkillListWnd* skill = static_cast<UINewSkillListWnd*>(static_cast<UIWindow*>(this));
          const bool current = g_skill.painted == this && !g_skill.full;
          if (this->m_dirty == 1 || (current && g_session.m_simplifiedSkillList != 0) ||
              (SkillCharacterOnly(skill) && AnimationStep(skill) == g_skillStep)) {
            return;
          }
        }
      } else if (this == EquipWindow()) {
        if (!fromProcessMouse) {
          g_equip.full = true;
        } else {
          UIEquipWnd* equip = static_cast<UIEquipWnd*>(static_cast<UIWindow*>(this));
          const bool current = g_equip.painted == this && !g_equip.full;
          if (this->m_dirty == 1 || (current && !ShowsCharacter(equip)) || (EquipCharacterOnly(equip) && equip->robeId == 0)) {
            return;
          }
        }
      }
      (this->*g_invalidate)();
    }

    void InvalidateChildrenDetour() {
      if (this == SkillWindow()) {
        g_skill.full = true;
      } else if (this == EquipWindow()) {
        g_equip.full = true;
      }
      (this->*g_invalidateChildren)();
    }
  };

  struct MgrHook : UIWindowMgr {
    int ProcessMouseDetour() {
      ++g_processMouseDepth;
      const int handled = (this->*g_processMouse)();
      --g_processMouseDepth;
      return handled;
    }
  };

  struct SkillListHook : UINewSkillListWnd {
    void OnCreateDetour(int width, int height) {
      g_skill.Reset();
      (this->*g_skillOnCreate)(width, height);
    }
    void OnLBtnDownDetour(int x, int y) {
      HandlerScope scope;
      (this->*g_skillLBtnDown)(x, y);
    }
    void OnLBtnDblClkDetour(int x, int y) {
      HandlerScope scope;
      (this->*g_skillLBtnDblClk)(x, y);
    }
    void OnLBtnUpDetour(int x, int y) {
      HandlerScope scope;
      (this->*g_skillLBtnUp)(x, y);
    }
    void OnRBtnUpDetour(int x, int y) {
      HandlerScope scope;
      (this->*g_skillRBtnUp)(x, y);
    }
    void OnMouseHoverDetour(int x, int y) {
      HandlerScope scope;
      (this->*g_skillMouseHover)(x, y);
    }
    void OnWheelDetour(int delta) {
      HandlerScope scope;
      (this->*g_skillWheel)(delta);
    }
    int SendMsgDetour(UIWindow* sender, int message, std::intptr_t a, std::intptr_t b, std::intptr_t c, std::intptr_t d) {
      HandlerScope scope;
      return (this->*g_skillSendMsg)(sender, message, a, b, c, d);
    }

    void PaintDetour() {
      if (SkillCharacterOnly(this)) {
        g_skill.Restore(this);
        this->DrawCharacter();
        g_skillStep = AnimationStep(this);
        this->m_needsRedraw = 0;
        return;
      }

      const int left = this->m_tabs->geometry.width;
      this->ClearSurface(0xFFFF00FF);
      this->FillRegion(left, this->m_topMargin, this->geometry.width - left, this->geometry.height - this->m_bottomMargin - this->m_topMargin, 0xFFFFFF);
      this->DrawRoundedOutline(left, 0, this->geometry.width - left, this->geometry.height, 0xC3C3C3);
      this->DrawRoundedOutline(left + 2, 2, this->geometry.width - left - 4, this->geometry.height - 4, 0xC3C3C3);

      CBitmapRes* bitmap = LoadBitmap("유저인터페이스\\basic_interface\\skill_upbar_left.bmp");
      this->DrawBitmap(left, 0, bitmap, false);
      bitmap = LoadBitmap("유저인터페이스\\basic_interface\\skill_upbar_right.bmp");
      this->DrawBitmap(this->geometry.width - bitmap->image.width, 0, bitmap, false);

      const int upbarMidCount = (this->geometry.width - left - 24) / 5 + ((this->geometry.width - left - 24) % 5 != 0);
      CBitmapRes* upbarMid = LoadBitmap("유저인터페이스\\basic_interface\\skill_upbar_mid.bmp");
      for (int i = 0, x = left + 12; i < upbarMidCount; ++i, x += 5) {
        this->DrawBitmap(x, 0, upbarMid, false);
      }

      bitmap = LoadBitmap("유저인터페이스\\basic_interface\\skill_botbar_left.bmp");
      this->DrawBitmap(left, this->geometry.height - bitmap->image.height, bitmap, false);
      bitmap = LoadBitmap("유저인터페이스\\basic_interface\\skill_botbar_right.bmp");
      this->DrawBitmap(this->geometry.width - bitmap->image.width, this->geometry.height - bitmap->image.height, bitmap, false);

      CBitmapRes* botbarMid = LoadBitmap("유저인터페이스\\basic_interface\\skill_botbar_mid.bmp");
      const int span = this->geometry.width - left - 24;
      const int tileWidth = botbarMid ? botbarMid->image.width : 5;
      const int botbarMidCount = span / tileWidth + (tileWidth != 0 && span % tileWidth != 0);
      for (int i = 0, x = left + 12; i < botbarMidCount; ++i, x += 5) {
        this->DrawBitmap(x, this->geometry.height - (botbarMid ? botbarMid->image.height : 0), botbarMid, false);
      }

      this->DrawTextAt(41, 6, LookupMessage(MSI_SKILLLIST), 0, 0, 12, 0xFFFFFF, 0, 0);
      this->DrawTextAt(40, 5, LookupMessage(MSI_SKILLLIST), 0, 0, 12, 0, 0, 0);

      const int points = this->m_skillPoints;
      char text[80];
      if (g_session.m_simplifiedSkillList != 0) {
        std::memset(text, 0, sizeof(text));
        std::sprintf(text, LookupMessage(MSI_SKILLPOINT), points);
        this->TextWidth(text, 0, 0, 12, 0, 0);
        this->DrawTextAt(30, this->geometry.height - 23, text, 0, 0, 12, 0, 0, 0);
        this->DrawSkillList();
      } else {
        std::memset(text, 0, sizeof(text));
        const int total = g_session.m_skillPoint;
        if (points < total) {
          StringFormat(text, sizeof(text), static_cast<std::size_t>(-1), "%s^0000ff%d^000000(^ff0000%d^000000) / %d", LookupMessage(MSI_SKILLPOINT2), points,
                       total - points, total);
        } else {
          StringFormat(text, sizeof(text), static_cast<std::size_t>(-1), "%s%d", LookupMessage(MSI_SKILLPOINT2), total);
        }
        this->DrawWrappedFormattedText(80, this->geometry.height - 23, text, 0, 0, 0, 0, 12, 0, 0);
        this->DrawSkillTree();
        g_skill.Save(this);
        this->DrawCharacter();
        g_skillStep = AnimationStep(this);
      }

      g_skill.Painted(this);
      this->m_needsRedraw = 0;
    }
  };

  struct EquipHook : UIEquipWnd {
    void OnCreateDetour(int width, int height) {
      g_equip.Reset();
      (this->*g_equipOnCreate)(width, height);
    }
    void OnLBtnDownDetour(int x, int y) {
      HandlerScope scope;
      (this->*g_equipLBtnDown)(x, y);
    }
    void OnLBtnDblClkDetour(int x, int y) {
      HandlerScope scope;
      (this->*g_equipLBtnDblClk)(x, y);
    }
    void OnLBtnUpDetour(int x, int y) {
      HandlerScope scope;
      (this->*g_equipLBtnUp)(x, y);
    }
    void OnRBtnDownDetour(int x, int y) {
      HandlerScope scope;
      (this->*g_equipRBtnDown)(x, y);
    }
    void OnMouseMoveDetour(int x, int y) {
      HandlerScope scope;
      (this->*g_equipMouseMove)(x, y);
    }
    void OnMouseHoverDetour(int x, int y) {
      HandlerScope scope;
      (this->*g_equipMouseHover)(x, y);
    }
    void OnWheelDetour(int delta) {
      HandlerScope scope;
      (this->*g_equipWheel)(delta);
    }
    void DragAndDropDetour(int x, int y, std::intptr_t value) {
      HandlerScope scope;
      (this->*g_equipDragAndDrop)(x, y, value);
    }
    int SendMsgDetour(UIWindow* sender, int message, std::intptr_t a, std::intptr_t b, std::intptr_t c, std::intptr_t d) {
      HandlerScope scope;
      return (this->*g_equipSendMsg)(sender, message, a, b, c, d);
    }

    /// UIEquipWnd::Paint from the character on.
    void DrawCharacterAndAfter() {
      this->RefreshLook();
      const int job = this->appearance[0];
      const unsigned char sex = static_cast<unsigned char>(this->appearance[1]);
      const short head = static_cast<short>(this->appearance[2]);
      const short weapon = static_cast<short>(this->appearance[3]);
      const short shield = static_cast<short>(this->appearance[4]);
      const short accessory = static_cast<short>(this->appearance[5]);
      const short costumeJob = static_cast<short>(this->costumeJob);
      FuncDrawWNDChar(this, this->geometry.width / 2 + 1, 149, sex, job, this->appearance[0], costumeJob, head, weapon, shield, accessory,
                      this->robeId, 0, g_session.madogearType, this->appearance[6], this->appearance[7], 0, 0, this->m_updateTick)
        .Draw(false);

      if (this->m_viewOther == 0) {
        if (this->m_page == EQUIPMENT_PAGE_NORMAL) {
          ITEM_INFO dragItem = g_session.LookupClientItemByIdentity(g_session.equippedArrowIndex);
          if (dragItem.identity[1] > 0) {
            this->DrawItemIcon(this->geometry.width / 2 - 25, this->m_contentTop + 44, dragItem, 0);
            this->DrawItemName(this->geometry.width / 2 - 25, this->m_contentTop + 68, 40, &dragItem, 0, 0, 12);
          }
          this->m_otherButton->Enable(1);
          this->m_viewButton->Enable(1);
        } else {
          this->m_otherButton->Enable(0);
          this->m_viewButton->Enable(0);
        }
      }
    }

    void PaintDetour() {
      // Another player's equipment (otherEquipWnd) is a UIEquipWnd too, but only equipWnd's invalidations are tracked.
      if (this != static_cast<UIWindow*>(EquipWindow())) {
        (this->*g_equipPaint)();
        return;
      }
      if (EquipCharacterOnly(this)) {
        g_equip.Restore(this);
        this->DrawCharacterAndAfter();
        return;
      }

      if (CBitmapRes* titleBar = LoadBitmap("유저인터페이스\\basic_interface\\titlebar_fix.bmp")) {
        this->DrawBitmap(0, 0, titleBar, false);
      }
      this->DrawPanelBackground(17, 0, "");
      this->FillRegion(this->m_tabs->geometry.width, 34, this->geometry.width - this->m_tabs->geometry.width, 1, 0xC3C3C3);

      if (this->m_viewOther == 1) {
        char title[100];
        std::sprintf(title, LookupMessage(MSI_OTHERUSER_EQUIPED_ITEM), g_session.m_equipViewName);
        this->DrawTextAt(17, 4, title, 0, 0, 12, 0xFFFFFF, 0, 0);
        this->DrawTextAt(16, 3, title, 0, 0, 12, 0, 0, 0);
      } else {
        this->DrawTextAt(17, 4, LookupMessage(MSI_EQUIPED_ITEM), 0, 0, 12, 0xFFFFFF, 0, 0);
        this->DrawTextAt(16, 3, LookupMessage(MSI_EQUIPED_ITEM), 0, 0, 12, 0, 0, 0);
      }

      if (this->geometry.height == 17) {
        g_equip.Painted(this);
        return;
      }

      if (CBitmapRes* bitmap = LoadBitmap(this->m_viewOther != 0 ? "유저인터페이스\\basic_interface\\equipwin_bg.bmp" : "유저인터페이스\\basic_interface\\equipwin_bg2.bmp")) {
        this->DrawBitmap(0, this->m_contentTop + 17, bitmap, false);
      }

      if (this->m_page == EQUIPMENT_PAGE_TITLE) {
        this->FillRegion(1, this->m_contentTop + 15, this->geometry.width - 2, 131, 0xFFFFFF);
        this->DrawRectOutline(2, this->m_contentTop + 38, this->geometry.width - 4, 107, 0x646464);
        const std::string jobTitle = g_session.GetJobTitleString(g_session.jobTitle);
        this->DrawCenteredText(1, this->m_contentTop + 20, jobTitle.c_str(), this->geometry.width - 2, 0, 13, 0, 1);
      }
      if (this->m_page == EQUIPMENT_PAGE_DAMAGE_SKIN) {
        this->DrawDamageSkinPage();
      }

      if (this->m_page == EQUIPMENT_PAGE_NORMAL || this->m_page == EQUIPMENT_PAGE_COSTUME) {
        if (CBitmapRes* invert = LoadBitmap("유저인터페이스\\basic_interface\\item_invert.bmp")) {
          int columns[2] = {4, 248};
          for (int i = 0; i < 3; ++i) {
            const int slot = this->m_highlight[i];
            if (slot >= 0 && slot <= 7) {
              this->DrawBitmap(columns[slot / 4], this->m_contentTop + 51 + 26 * (slot % 4), invert, true);
            } else if (slot == 8 || slot == 9) {
              this->DrawBitmap(columns[slot % 4], this->m_contentTop + 25, invert, true);
            }
          }
        }

        this->DrawEquipSlots();
        g_equip.Save(this);
        this->DrawCharacterAndAfter();
      }

      if (this->swapWindow) {
        this->swapWindow->SendMsg(nullptr, UM_REFRESH, 0, 0, 0, 0);
      }
      g_equip.Painted(this);
    }
  };
}

RO_PLUGIN_EXPORT bool RoPlugin_Init(const RoHostApi* host) {
  using Skill = SkillListHook;
  using Equip = EquipHook;
  return ro::HookVirtual(host, "?Paint@UINewSkillListWnd@@UAEXXZ", &Skill::PaintDetour, g_skillPaint, kName) &&
         ro::HookVirtual(host, "?OnCreate@UINewSkillListWnd@@UAEXHH@Z", &Skill::OnCreateDetour, g_skillOnCreate, kName) &&
         ro::HookVirtual(host, "?OnLBtnDown@UINewSkillListWnd@@UAEXHH@Z", &Skill::OnLBtnDownDetour, g_skillLBtnDown, kName) &&
         ro::HookVirtual(host, "?OnLBtnDblClk@UINewSkillListWnd@@UAEXHH@Z", &Skill::OnLBtnDblClkDetour, g_skillLBtnDblClk, kName) &&
         ro::HookVirtual(host, "?OnLBtnUp@UINewSkillListWnd@@UAEXHH@Z", &Skill::OnLBtnUpDetour, g_skillLBtnUp, kName) &&
         ro::HookVirtual(host, "?OnRBtnUp@UINewSkillListWnd@@UAEXHH@Z", &Skill::OnRBtnUpDetour, g_skillRBtnUp, kName) &&
         ro::HookVirtual(host, "?OnMouseHover@UINewSkillListWnd@@UAEXHH@Z", &Skill::OnMouseHoverDetour, g_skillMouseHover, kName) &&
         ro::HookVirtual(host, "?OnWheel@UINewSkillListWnd@@UAEXH@Z", &Skill::OnWheelDetour, g_skillWheel, kName) &&
         ro::HookVirtual(host, "?SendMsg@UINewSkillListWnd@@UAEHPAVUIWindow@@HHHHH@Z", &Skill::SendMsgDetour, g_skillSendMsg, kName) &&
         ro::HookVirtual(host, "?Paint@UIEquipWnd@@UAEXXZ", &Equip::PaintDetour, g_equipPaint, kName) &&
         ro::HookVirtual(host, "?OnCreate@UIEquipWnd@@UAEXHH@Z", &Equip::OnCreateDetour, g_equipOnCreate, kName) &&
         ro::HookVirtual(host, "?OnLBtnDown@UIEquipWnd@@UAEXHH@Z", &Equip::OnLBtnDownDetour, g_equipLBtnDown, kName) &&
         ro::HookVirtual(host, "?OnLBtnDblClk@UIEquipWnd@@UAEXHH@Z", &Equip::OnLBtnDblClkDetour, g_equipLBtnDblClk, kName) &&
         ro::HookVirtual(host, "?OnLBtnUp@UIEquipWnd@@UAEXHH@Z", &Equip::OnLBtnUpDetour, g_equipLBtnUp, kName) &&
         ro::HookVirtual(host, "?OnRBtnDown@UIEquipWnd@@UAEXHH@Z", &Equip::OnRBtnDownDetour, g_equipRBtnDown, kName) &&
         ro::HookVirtual(host, "?OnMouseMove@UIEquipWnd@@UAEXHH@Z", &Equip::OnMouseMoveDetour, g_equipMouseMove, kName) &&
         ro::HookVirtual(host, "?OnMouseHover@UIEquipWnd@@UAEXHH@Z", &Equip::OnMouseHoverDetour, g_equipMouseHover, kName) &&
         ro::HookVirtual(host, "?OnWheel@UIEquipWnd@@UAEXH@Z", &Equip::OnWheelDetour, g_equipWheel, kName) &&
         ro::HookVirtual(host, "?DragAndDrop@UIEquipWnd@@UAEXHHH@Z", &Equip::DragAndDropDetour, g_equipDragAndDrop, kName) &&
         ro::HookVirtual(host, "?SendMsg@UIEquipWnd@@UAEHPAVUIWindow@@HHHHH@Z", &Equip::SendMsgDetour, g_equipSendMsg, kName) &&
         ro::HookVirtual(host, "?Invalidate@UIWindow@@UAEXXZ", &WindowHook::InvalidateDetour, g_invalidate, kName) &&
         ro::Hook(host, &UIWindow::InvalidateChildren, &WindowHook::InvalidateChildrenDetour, g_invalidateChildren, kName) &&
         ro::Hook(host, &UIWindowMgr::ProcessMouse, &MgrHook::ProcessMouseDetour, g_processMouse, kName);
}
