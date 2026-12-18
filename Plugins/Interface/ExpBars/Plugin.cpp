// Hooks per setting:
// - Limits: CSession::GetMaxBaseLevel and GetMaxJobLevel, whose only callers are UIBasicInfoWnd's bar layout and level
//   text, return the first matching entry's level for the job and the original otherwise.
// - ShowNumbers: after UIBasicInfoWnd::Paint, in the expanded non-4th-job layout, "current / required" is drawn on each
//   experience bar line (where WARP's code adds its TextOutA), skipped when both values are 0.
// - BottomBar: after CMapInfoMgr::DrawMapName, which CGameMode::OnUpdate calls each frame right after the windows are
//   drawn, WARP's CustomBottomExpBar is drawn: a full-width track at the bottom of the screen, the base fill growing
//   left and the job fill growing right from its centre, nine dividers per half, and "exp (percent)" or "MAX" above
//   each half. The text goes to a CDCBitmap redrawn only when the values or the screen width change, drawn black at
//   four offsets for the outline, then white. Hidden while neither level has a next requirement (both maxed).
#include "RoPlugin.h"

#include "Client/Session/Session.h"
#include "Contents/Map/MapInfoMgr.h"
#include "Render/DeviceContext/DCBitmap.h"
#include "Render/Primitives/AlphaRectangle.h"
#include "Render/Renderer.h"
#include "Render/Text/TextContext.h"
#include "UI/Status/UIBasicInfoWnd.h"
#include "UI/Window/UIWindowMgr.h"
#include "../../System/GameControl/GameControlApi.h"

#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <cwchar>
#include <iterator>
#include <string>
#include <vector>

namespace {
  constexpr const char* kName = "ExpBars";

  struct Limit {
    int firstJob;
    int lastJob;
    int maxBase;
    int maxJob;
  };

  std::vector<Limit> g_limits;
  std::uint32_t g_color;

  int (CSession::*g_getMaxBaseLevel)(int) const;
  int (CSession::*g_getMaxJobLevel)(int) const;
  void (UIBasicInfoWnd::*g_paint)();
  void (CMapInfoMgr::*g_drawMapName)();

  // WARP's layout: 6 px side margins, text 70 px either side of the centre, nine dividers per half.
  constexpr int kPad = 6;
  constexpr int kTextGap = 70;
  constexpr int kTextHeight = 14;
  constexpr int kDividers = 9;
  constexpr std::uint32_t kDividerColor = 0xFF3D3D67;

  int g_barHeight;
  std::uint32_t g_baseColor;
  std::uint32_t g_jobColor;
  std::uint32_t g_trackColor;

  CDCBitmap* g_text;
  int g_textWidth;
  std::int64_t g_shown[4] = {-1, -1, -1, -1};

  // Panel switches; each only matters when its hook is installed.
  bool g_numbersOn = true;
  bool g_bottomOn = true;
  bool g_numbersHooked;
  bool g_bottomHooked;
  int g_startBarHeight;

  // 0xBBGGRR setting to an opaque 0xAARRGGBB vertex colour.
  std::uint32_t Argb(long long bgr) {
    const std::uint32_t value = static_cast<std::uint32_t>(bgr);
    return 0xFF000000 | ((value & 0xFF) << 16) | (value & 0xFF00) | ((value >> 16) & 0xFF);
  }

  int Fill(std::int64_t current, std::int64_t required, int width) {
    return required > 0 ? static_cast<int>(current * width / required) : 0;
  }

  // "current (percent with 3 decimals)" right-aligned to right, or left-aligned from left when right is 0.
  void DrawValue(TextContext& context, std::int64_t current, std::int64_t required, int left, int right) {
    char text[48];
    if (required <= 0) {
      std::sprintf(text, "MAX");
    } else {
      const std::int64_t scaled = current * 100000 / required;
      std::sprintf(text, "%lld (%d.%03d%%)", static_cast<long long>(current), static_cast<int>(scaled / 1000),
                   static_cast<int>(scaled % 1000));
    }
    const int length = static_cast<int>(std::strlen(text));
    if (right != 0) {
      SIZE size;
      context.Measure(text, length, &size);
      left = right - size.cx;
    }
    context.Draw(left, 1, text, length);
  }

  void UpdateText(int width) {
    const std::int64_t values[4] = {g_session.m_exp, g_session.m_nextExp, g_session.m_jobExp, g_session.m_nextJobExp};
    if (g_text != nullptr && width == g_textWidth && std::memcmp(values, g_shown, sizeof(values)) == 0) {
      return;
    }
    if (g_text == nullptr || width != g_textWidth) {
      delete g_text;
      g_text = CreateBitmapDC(width, kTextHeight, false);
      g_text->SetAlpha(true);
      g_textWidth = width;
    }
    std::memcpy(g_shown, values, sizeof(values));
    g_text->Fill(nullptr, 0);
    {
      TextContext context(*g_text);
      context.SetFont(0, 12, 0, 0);
      context.SetColor(0xFFFFFF);
      DrawValue(context, values[0], values[1], 0, width / 2 - kTextGap);
      DrawValue(context, values[2], values[3], width / 2 + kTextGap, 0);
    }
    g_text->SetAlpha(static_cast<unsigned char>(0xFF));
  }

  void DrawBottomBar() {
    if (!g_bottomOn || (g_session.m_nextExp <= 0 && g_session.m_nextJobExp <= 0)) {
      return;
    }
    const int width = g_renderer->viewport.width;
    const int center = width / 2;
    const int trackY = g_renderer->viewport.height - g_barHeight - 1;
    const int baseWidth = center - kPad;
    const int jobWidth = width - kPad - center;

    DrawAlphaRectangle(kPad, trackY, width - 2 * kPad, g_barHeight, g_trackColor);
    const int baseFill = Fill(g_session.m_exp, g_session.m_nextExp, baseWidth);
    const int jobFill = Fill(g_session.m_jobExp, g_session.m_nextJobExp, jobWidth);
    DrawAlphaRectangle(center - baseFill, trackY + 1, baseFill, g_barHeight - 2, g_baseColor);
    DrawAlphaRectangle(center, trackY + 1, jobFill, g_barHeight - 2, g_jobColor);
    for (int index = 1; index <= kDividers; ++index) {
      DrawAlphaRectangle(center - baseWidth / (kDividers + 1) * index, trackY + 1, 1, g_barHeight - 2, kDividerColor);
      DrawAlphaRectangle(center + jobWidth / (kDividers + 1) * index, trackY + 1, 1, g_barHeight - 2, kDividerColor);
    }

    UpdateText(width);
    const int textY = trackY - kTextHeight - 1;
    g_text->Draw(-1, textY, width, kTextHeight, 0xFF000000);
    g_text->Draw(1, textY, width, kTextHeight, 0xFF000000);
    g_text->Draw(0, textY - 1, width, kTextHeight, 0xFF000000);
    g_text->Draw(0, textY + 1, width, kTextHeight, 0xFF000000);
    g_text->Draw(0, textY, width, kTextHeight, 0xFFFFFFFF);
  }

  struct MapInfoHook : CMapInfoMgr {
    void DrawMapNameDetour() {
      (this->*g_drawMapName)();
      DrawBottomBar();
    }
  };

  const Limit* Find(int job) {
    for (const Limit& limit : g_limits) {
      if (job >= limit.firstJob && job <= limit.lastJob) {
        return &limit;
      }
    }
    return nullptr;
  }

  struct SessionHook : CSession {
    int GetMaxBaseLevelDetour(int job) const {
      const Limit* limit = Find(job);
      return limit ? limit->maxBase : (this->*g_getMaxBaseLevel)(job);
    }

    int GetMaxJobLevelDetour(int job) const {
      const Limit* limit = Find(job);
      return limit ? limit->maxJob : (this->*g_getMaxJobLevel)(job);
    }
  };

  struct BasicInfoHook : UIBasicInfoWnd {
    void DrawExp(int y, std::int64_t current, std::int64_t required) {
      if (current == 0 && required == 0) {
        return;
      }
      char text[64];
      std::sprintf(text, "%lld / %lld", static_cast<long long>(current), static_cast<long long>(required));
      this->DrawTextAt(86, y, text, 0, 1, 13, g_color, 0, 0);
    }

    void PaintDetour() {
      (this->*g_paint)();
      if (!g_numbersOn || this->geometry.height != this->expandedHeight || g_session.IsTreeGroupThree(g_session.GetDisplayJob())) {
        return;
      }
      this->DrawExp(this->layoutOffset + 71, g_session.m_exp, g_session.m_nextExp);
      this->DrawExp(this->layoutOffset + 83, g_session.m_jobExp, g_session.m_nextJobExp);
    }
  };

  using gamecontrol::ControlKind;
  const gamecontrol::PanelControl kNumbers = {L"Numbers on Basic Info", ControlKind::Toggle, nullptr, 0, 1,
                                              [](CGameMode&) { return int(g_numbersOn); }, [](CGameMode&, int v) {
                                                g_numbersOn = v != 0;
                                                if (g_windowMgr.basicInfoWnd) g_windowMgr.basicInfoWnd->Invalidate();
                                              }};
  const gamecontrol::PanelControl kBottom[] = {
    {L"Bottom bar", ControlKind::Toggle, nullptr, 0, 1, [](CGameMode&) { return int(g_bottomOn); },
     [](CGameMode&, int v) { g_bottomOn = v != 0; }},
    {L"Bottom bar height", ControlKind::Range, nullptr, 3, 40, [](CGameMode&) { return g_barHeight; },
     [](CGameMode&, int v) { g_barHeight = v; }},
  };
  gamecontrol::PanelControl g_controls[1 + std::size(kBottom) + 1];
  gamecontrol::ExtensionPanel g_panel = {L"Exp bars", L"Experience numbers and the bottom bar.", g_controls, 0,
                                         [](CGameMode&, wchar_t* text, unsigned size) {
                                           const auto percent = [](std::int64_t current, std::int64_t required) {
                                             return required > 0 ? 100.0 * static_cast<double>(current) / static_cast<double>(required) : 100.0;
                                           };
                                           swprintf_s(text, size, L"Base %.3f%%   |   Job %.3f%%", percent(g_session.m_exp, g_session.m_nextExp),
                                                      percent(g_session.m_jobExp, g_session.m_nextJobExp));
                                         }};

  void BuildPanel() {
    unsigned count = 0;
    if (g_numbersHooked) g_controls[count++] = kNumbers;
    if (g_bottomHooked) {
      for (const auto& control : kBottom) g_controls[count++] = control;
    }
    if (count > 1) {
      g_controls[count++] = {L"Restore startup values", ControlKind::Action, nullptr, 0, 0, nullptr, [](CGameMode&, int) {
                               g_numbersOn = g_bottomOn = true;
                               g_barHeight = g_startBarHeight;
                               if (g_windowMgr.basicInfoWnd) g_windowMgr.basicInfoWnd->Invalidate();
                             }};
    }
    g_panel.count = count;
  }

  bool ParseLimit(const char* entry, Limit& limit) {
    char* end;
    limit.firstJob = static_cast<int>(std::strtol(entry, &end, 10));
    limit.lastJob = limit.firstJob;
    if (*end == '-') {
      limit.lastJob = static_cast<int>(std::strtol(end + 1, &end, 10));
    }
    if (*end != '=') {
      return false;
    }
    limit.maxBase = static_cast<int>(std::strtol(end + 1, &end, 10));
    if (*end != ',') {
      return false;
    }
    limit.maxJob = static_cast<int>(std::strtol(end + 1, &end, 10));
    return *end == '\0' && limit.firstJob <= limit.lastJob;
  }
}

RO_PLUGIN_EXPORT const wchar_t* GameControl_PageV1() { return L"Interface/Health & experience"; }

RO_PLUGIN_EXPORT const gamecontrol::ExtensionPanel* GameControl_GetPanelV1() { return g_panel.count ? &g_panel : nullptr; }

RO_PLUGIN_EXPORT bool RoPlugin_Init(const RoHostApi* host) {
  if (host->version < 6) {
    host->Log("%s: needs RoPluginHost API 6 for settings, found %u", kName, host->version);
    return false;
  }
  for (int index = 0, count = host->SettingCount(kName, "Limits"); index < count; ++index) {
    const char* entry = host->SettingItem(kName, "Limits", index);
    Limit limit;
    if (ParseLimit(entry, limit)) {
      g_limits.push_back(limit);
    } else {
      host->Log("%s: Limits: cannot read %s (expected firstJob-lastJob=maxBase,maxJob), ignored", kName, entry);
    }
  }
  const bool numbers = host->SettingBool(kName, "ShowNumbers");
  g_color = static_cast<std::uint32_t>(host->SettingInt(kName, "NumberColor"));
  const bool bottom = host->SettingBool(kName, "BottomBar");
  g_barHeight = static_cast<int>(host->SettingInt(kName, "BottomBarHeight"));
  g_baseColor = Argb(host->SettingInt(kName, "BottomBarBaseColor"));
  g_jobColor = Argb(host->SettingInt(kName, "BottomBarJobColor"));
  g_trackColor = Argb(host->SettingInt(kName, "BottomBarTrackColor"));
  if (g_limits.empty() && !numbers && !bottom) {
    host->Log("%s: Limits is empty, ShowNumbers and BottomBar are off, nothing to do", kName);
    return true;
  }
  g_startBarHeight = g_barHeight;
  const bool ok =
    (g_limits.empty() ||
     (ro::Hook(host, &CSession::GetMaxBaseLevel, &SessionHook::GetMaxBaseLevelDetour, g_getMaxBaseLevel, kName) &&
      ro::Hook(host, &CSession::GetMaxJobLevel, &SessionHook::GetMaxJobLevelDetour, g_getMaxJobLevel, kName))) &&
    (!numbers || (g_numbersHooked = ro::HookVirtual<&UIBasicInfoWnd::Paint>(host, &BasicInfoHook::PaintDetour, g_paint, kName))) &&
    (!bottom || (g_bottomHooked = ro::Hook(host, &CMapInfoMgr::DrawMapName, &MapInfoHook::DrawMapNameDetour, g_drawMapName, kName)));
  if (ok) {
    BuildPanel();
  }
  return ok;
}
