#include "Toolbar.h"

#include <algorithm>
#include <cwchar>

namespace recorder {
  namespace {
    enum Button { None, Grip, Record, Pause, StopClip, Select, Delay, Drop, Audio, Cursor, Close, FirstDelay };
    struct Item { Button button; int left, right; };
    constexpr Item kRecord{Record, 26, 122};
    constexpr int kHalf = (kRecord.right - kRecord.left - 8) / 2;
    constexpr Item kItems[] = {
      {Grip, 2, 26}, kRecord, {Pause, kRecord.left, kRecord.left + kHalf}, {StopClip, kRecord.right - kHalf, kRecord.right},
      {Select, 126, 166}, {Delay, 180, 236}, {Drop, 236, 262},
      {Audio, 272, 312}, {Cursor, 314, 354}, {Close, 368, 406}
    };
    constexpr int kWidth = 414, kHeight = 56, kMenuWidth = 148, kRow = 34, kMenuHeight = 5 * kRow + 12;
    constexpr wchar_t kClass[] = L"RoVideoRecorderToolbar";

    struct Toolbar {
      HWND game, bar, menu, tip;
      int hint, tipWidth;
      RECT area, work;
      POINT offset, grab;
      int dpi, countdown, delay, lastDelay;
      bool recording, paused, audio, cursor, layoutDirty;
      HWND tracking;
      int hover, pressed;
      HDC buffer;
      HBITMAP image;
      BYTE* pixels;
      ULONG_PTR gdiplus;
    } s;

    int Px(int n) { return MulDiv(n, s.dpi, 96); }
    int BarWidth() { return s.recording ? 364 : kWidth; }
    bool Locked() { return s.recording || s.countdown > 0; }
    bool Visible(int button) {
      if (button == Pause || button == StopClip) return s.recording;
      if (button == Record || button == Close) return !s.recording;
      return true;
    }
    bool Enabled(int button) {
      if (button == Close) return !s.recording;
      if (button == Select || button == Audio || button == Delay || button == Drop) return !Locked();
      return true;
    }

    RECT Bounds(const Item& item) { return {Px(item.left), Px(7), Px(item.right), Px(kHeight - 7)}; }
    RECT Row(int i) { return {Px(6), Px(6 + i * kRow), Px(kMenuWidth - 6), Px(6 + (i + 1) * kRow)}; }

    const wchar_t* Hint(Button button) {
      switch (button) {
      case Grip: return L"Drag to move the toolbar";
      case Record: return s.countdown ? L"Stop countdown" : L"Start recording";
      case Pause: return s.paused ? L"Resume recording" : L"Pause recording";
      case StopClip: return L"Stop and save recording";
      case Select: return Locked() ? L"Choose an area before recording" : L"Clear area and draw a new one";
      case Delay: return Locked() ? L"Start timer" : s.delay ? L"Turn off timer" : L"Turn on timer";
      case Drop: return L"Choose a delay (1–5 seconds)";
      case Audio:
        if (Locked()) return s.audio ? L"Game audio on" : L"Game audio off";
        return s.audio ? L"Mute game audio in video" : L"Include game audio in video";
      case Cursor: return s.cursor ? L"Hide cursor in video" : L"Show cursor in video";
      case Close: return L"Hide toolbar";
      default: return L"";
      }
    }

    void HideHint() {
      if (!s.hint) return;
      KillTimer(s.bar, 1);
      s.hint = None;
      if (s.tip) ShowWindow(s.tip, SW_HIDE);
    }

    void Redraw() {
      InvalidateRect(s.bar, nullptr, FALSE);
      if (s.menu) InvalidateRect(s.menu, nullptr, FALSE);
    }

    void FreeGraphics() {
      DeleteDC(s.buffer);
      DeleteObject(s.image);
      s.pixels = nullptr;
    }

    bool InitGraphics(int dpi) {
      s.dpi = dpi;
      BITMAPINFO info{};
      info.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
      info.bmiHeader.biWidth = Px(kWidth);
      info.bmiHeader.biHeight = -Px(kMenuHeight);
      info.bmiHeader.biPlanes = 1;
      info.bmiHeader.biBitCount = 32;
      s.buffer = CreateCompatibleDC(nullptr);
      s.image = CreateDIBSection(s.buffer, &info, DIB_RGB_COLORS, reinterpret_cast<void**>(&s.pixels), nullptr, 0);
      if (!s.buffer || !s.image) return false;
      SelectObject(s.buffer, s.image);
      return true;
    }

    // Draw in logical pixels into a premultiplied surface. The popup's corners are actually transparent,
    // including the fractional coverage of the edge; no colour key or rectangular window background.
    namespace ui {
      using namespace Gdiplus;
      constexpr ARGB ink = 0xfff4f6fb, muted = 0xffb1bac9, disabled = 0xff687386, surface = 0xff191e28;
      constexpr ARGB raised = 0xff343e50, hover = 0xff465269, pressed = 0xff293241, red = 0xffff646b;

      void Round(Graphics& g, RectF r, float radius, ARGB fill, ARGB edge = 0) {
        GraphicsPath path;
        const float d = radius * 2;
        path.AddArc(r.X, r.Y, d, d, 180, 90);
        path.AddArc(r.GetRight() - d, r.Y, d, d, 270, 90);
        path.AddArc(r.GetRight() - d, r.GetBottom() - d, d, d, 0, 90);
        path.AddArc(r.X, r.GetBottom() - d, d, d, 90, 90);
        path.CloseFigure();
        SolidBrush brush(fill);
        g.FillPath(&brush, &path);
        if (edge) {
          Pen outline(edge, 1.0f);
          g.DrawPath(&outline, &path);
        }
      }

      void Text(Graphics& g, const Font& font, const wchar_t* label, float x, float y, ARGB color) {
        SolidBrush brush(color);
        StringFormat format;
        format.SetAlignment(StringAlignmentCenter);
        format.SetLineAlignment(StringAlignmentCenter);
        g.DrawString(label, -1, &font, PointF(x, y), &format, &brush);
      }

      void Bar(Graphics& g, const Font& font) {
        Round(g, {0.5f, 0.5f, BarWidth() - 1.f, kHeight - 1.f}, 21, surface, 0xff40516a);
        Pen divider(0xff354259, 1.f);
        g.DrawLine(&divider, 173, 17, 173, 39);
        if (!s.recording) g.DrawLine(&divider, 361, 17, 361, 39);
        for (const auto& item : kItems) {
          const int b = item.button;
          if (!Visible(b)) continue;
          const bool hot = s.hover == b, down = hot && s.pressed == b;
          const bool active = (b == Audio && s.audio) || (b == Cursor && s.cursor) || (b == Delay && s.delay);
          const ARGB color = !Enabled(b) ? disabled : hot || active ? ink : muted;
          const float x = (item.left + item.right) * .5f;
          if (b == Pause || b == StopClip) {
            Round(g, {float(item.left), 10, float(kHalf), 36}, 12, down ? pressed : hot ? hover : raised);
            if (b == StopClip) {
              Round(g, {x - 7, 21, 14, 14}, 3, red);
            } else if (s.paused) {
              const PointF play[] = {{x - 4,20},{x + 8,28},{x - 4,36}};
              SolidBrush brush(ink);
              g.FillPolygon(&brush, play, 3);
            } else {
              Round(g, {x - 6,20,4,16}, 2, ink);
              Round(g, {x + 2,20,4,16}, 2, ink);
            }
            continue;
          }
          if (b == Record) {
            Round(g, {float(item.left), 10, float(item.right - item.left), 36}, 12, down ? pressed : hot ? hover : raised);
            SolidBrush brush(red);
            if (s.countdown) Round(g, {42, 23, 10, 10}, 2, red);
            else g.FillEllipse(&brush, 41, 22, 12, 12);
            wchar_t countdown[] = L"In 0s";
            countdown[3] = wchar_t(L'0' + s.countdown);
            Text(g, font, s.countdown ? countdown : L"Record", 84, 27.5f, ink);
            continue;
          }
          if (hot && Enabled(b) && b != Grip)
            Round(g, {item.left + 1.f, 10, item.right - item.left - 2.f, 36}, 11, down ? pressed : raised);
          if (b == Delay) {
            wchar_t seconds[] = L"0s";
            seconds[0] = wchar_t(L'0' + s.delay);
            Text(g, font, s.delay ? seconds : L"Off", 221, 27.5f, color);
          }
          const auto state = g.Save();
          g.TranslateTransform(b == Delay ? 193.f : x, b == Delay ? 28.5f : 28.f);
          Pen pen(color, 1.8f);
          pen.SetLineJoin(LineJoinRound);
          pen.SetLineCap(LineCapRound, LineCapRound, DashCapRound);
          SolidBrush brush(color);
          switch (b) {
          case Grip:
            for (int y : {-6, 0, 6}) g.FillEllipse(&brush, -1.5f, y - 1.5f, 3.f, 3.f);
            break;
          case Select:
            for (int i = 0; i < 4; ++i) {
              const Point corner[] = {{-8,-4},{-8,-8},{-4,-8}};
              g.DrawLines(&pen, corner, 3);
              g.RotateTransform(90);
            }
            g.DrawLine(&pen, -3, 0, 3, 0); g.DrawLine(&pen, 0, -3, 0, 3);
            break;
          case Delay:
            g.DrawEllipse(&pen, -8, -7, 16, 16);
            g.DrawLine(&pen, -3, -10, 3, -10);
            g.DrawLine(&pen, 0, 1, 3, -3);
            g.FillEllipse(&brush, -1.5f, -.5f, 3.f, 3.f);
            break;
          case Drop: {
            const Point chevron[] = {{-4,-2},{0,2},{4,-2}};
            g.DrawLines(&pen, chevron, 3);
            break;
          }
          case Audio: {
            const Point speaker[] = {{-9,-3},{-5,-3},{0,-8},{0,8},{-5,3},{-9,3}};
            g.DrawPolygon(&pen, speaker, 6);
            if (s.audio) {
              g.DrawArc(&pen, -6,-6,12,12,-42,84);
              g.DrawArc(&pen, -10,-10,20,20,-42,84);
            } else {
              g.DrawLine(&pen, 5,-2,9,2); g.DrawLine(&pen, 5,2,9,-2);
            }
            break;
          }
          case Cursor: {
            const Point arrow[] = {{-8,-8},{8,-1},{1,1},{-1,8}};
            g.DrawPolygon(&pen, arrow, 4);
            if (!s.cursor) g.DrawLine(&pen, -9,9,9,-9);
            break;
          }
          case Close:
            g.DrawLine(&pen, -6,-6,6,6); g.DrawLine(&pen, -6,6,6,-6);
            break;
          }
          g.Restore(state);
        }
      }

      void Menu(Graphics& g, const Font& font) {
        Round(g, {.5f, .5f, kMenuWidth - 1.f, kMenuHeight - 1.f}, 16, surface, 0xff40516a);
        for (int i = 0; i < 5; ++i) {
          const int y = 6 + i * kRow;
          const bool selected = s.delay == i + 1;
          if (s.hover == FirstDelay + i || selected)
            Round(g, {6, y + 1.f, kMenuWidth - 12.f, kRow - 2.f}, 9, selected ? hover : raised);
          wchar_t label[] = L"0 seconds";
          label[0] = wchar_t(L'1' + i);
          if (!i) label[8] = 0;
          Text(g, font, label, kMenuWidth * .5f, y + kRow * .5f, ink);
          if (selected) {
            SolidBrush dot(ink);
            g.FillEllipse(&dot, 19, y + 14, 6, 6);
          }
        }
      }
    }

    void Paint(HWND hwnd) {
      ValidateRect(hwnd, nullptr);
      if (!s.pixels) return;
      const bool menu = hwnd == s.menu;
      const bool tip = hwnd == s.tip;
      SIZE size{Px(tip ? s.tipWidth : menu ? kMenuWidth : BarWidth()), Px(tip ? 32 : menu ? kMenuHeight : kHeight)};
      {
        using namespace Gdiplus;
        Bitmap bitmap(size.cx, size.cy, Px(kWidth) * 4, PixelFormat32bppPARGB, s.pixels);
        Graphics g(&bitmap);
        g.Clear(Color(0, 0, 0, 0));
        g.SetSmoothingMode(SmoothingModeAntiAlias);
        g.SetTextRenderingHint(TextRenderingHintAntiAliasGridFit);
        g.ScaleTransform(s.dpi / 96.f, s.dpi / 96.f);
        Font font(L"Segoe UI Semibold", 14.f, FontStyleRegular, UnitPixel);
        if (tip) {
          ui::Round(g, {.5f, .5f, s.tipWidth - 1.f, 31.f}, 9, ui::surface, 0xff40516a);
          ui::Text(g, font, Hint(static_cast<Button>(s.hint)), s.tipWidth * .5f, 16, ui::ink);
        } else if (menu) ui::Menu(g, font);
        else ui::Bar(g, font);
      }
      POINT origin{};
      BLENDFUNCTION blend{AC_SRC_OVER, 0, 255, AC_SRC_ALPHA};
      UpdateLayeredWindow(hwnd, nullptr, nullptr, &size, s.buffer, &origin, 0, &blend, ULW_ALPHA);
    }

    // Keep the drag displacement relative to the selection, not the desktop. An edge clamp is temporary.
    void Place() {
      const int w = Px(BarWidth()), h = Px(kHeight);
      const LONG x = std::clamp(s.area.left + s.offset.x, s.work.left, std::max(s.work.left, s.work.right - w));
      const LONG y = std::clamp(s.area.top - h - Px(6) + s.offset.y, s.work.top, std::max(s.work.top, s.work.bottom - h));
      constexpr UINT flags = SWP_NOACTIVATE | SWP_NOOWNERZORDER | SWP_NOZORDER;
      SetWindowPos(s.bar, nullptr, x, y, w, h, flags);
      if (s.menu) {
        const int mw = Px(kMenuWidth), mh = Px(kMenuHeight);
        const LONG mx = std::min(x + Px(180), s.work.right - mw);
        const LONG my = y + h + mh <= s.work.bottom ? y + h : y - mh;
        SetWindowPos(s.menu, nullptr, mx, std::max(my, s.work.top), mw, mh, flags);
        if (!IsWindowVisible(s.menu)) {
          Paint(s.menu);
          ShowWindow(s.menu, SW_SHOWNOACTIVATE);
        }
      }
    }

    HWND Popup(HWND owner, const wchar_t* title, POINT p) {
      return CreateWindowExW(WS_EX_LAYERED | WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE, kClass, title, WS_POPUP, p.x, p.y, 0, 0,
                             owner, nullptr, GetModuleHandleW(L"VideoRecorder.dll"), nullptr);
    }

    void ShowHint() {
      KillTimer(s.bar, 1);
      if (!s.hint || s.menu || s.pressed) return;
      const auto button = static_cast<Button>(s.hint);
      const auto text = Hint(button);
      Gdiplus::Graphics graphics(s.buffer);
      Gdiplus::Font font(L"Segoe UI Semibold", 14.f, Gdiplus::FontStyleRegular, Gdiplus::UnitPixel);
      Gdiplus::RectF bounds;
      graphics.MeasureString(text, -1, &font, Gdiplus::PointF{}, &bounds);
      s.tipWidth = std::min(kWidth, int(bounds.Width) + 24);
      RECT bar;
      GetWindowRect(s.bar, &bar);
      int center = 0;
      for (const auto& item : kItems) if (item.button == button) center = (item.left + item.right) / 2;
      const LONG x = std::clamp(bar.left + Px(center) - Px(s.tipWidth) / 2, s.work.left, s.work.right - Px(s.tipWidth));
      const LONG y = bar.top - Px(38) >= s.work.top ? bar.top - Px(38) : bar.bottom + Px(6);
      if (!s.tip) s.tip = Popup(s.bar, text, {x, y});
      if (!s.tip) return;
      SetWindowTextW(s.tip, text);
      SetWindowPos(s.tip, HWND_TOP, x, y, Px(s.tipWidth), Px(32), SWP_NOACTIVATE | SWP_NOOWNERZORDER);
      Paint(s.tip);
      ShowWindow(s.tip, SW_SHOWNOACTIVATE);
    }

    void Dismiss() {
      if (s.menu) DestroyWindow(s.menu);
      if (GetCapture() == s.bar) ReleaseCapture();
    }

    void Click(int b) {
      switch (b) {
      case Record: ToolbarCommand(s.countdown ? ToolbarAction::Stop : ToolbarAction::Record); break;
      case Pause: ToolbarCommand(ToolbarAction::Pause); break;
      case StopClip: ToolbarCommand(ToolbarAction::Stop); break;
      case Select: ToolbarCommand(ToolbarAction::Select); break;
      case Delay: ToolbarCommand(ToolbarAction::Delay, s.delay ? 0 : s.lastDelay); break;
      case Audio: ToolbarCommand(ToolbarAction::Audio, !s.audio); break;
      case Cursor: ToolbarCommand(ToolbarAction::Cursor, !s.cursor); break;
      case Close: ToolbarCommand(ToolbarAction::Close); break;
      case Drop: {
        POINT p{};
        ClientToScreen(s.bar, &p);
        s.menu = Popup(s.bar, L"Recording delay", p);
        if (s.menu) {
          Place();
          SetCapture(s.bar);
        }
        break;
      }
      default:
        if (b >= FirstDelay) ToolbarCommand(ToolbarAction::Delay, b - FirstDelay + 1);
      }
    }

    int Hit(POINT p, bool includeDisabled = false) {
      if (s.menu) {
        POINT m = p;
        MapWindowPoints(s.bar, s.menu, &m, 1);
        for (int i = 0; i < 5; ++i) {
          RECT row = Row(i);
          if (PtInRect(&row, m)) return FirstDelay + i;
        }
      }
      for (const auto& item : kItems) {
        if (!Visible(item.button) || (!includeDisabled && !Enabled(item.button))) continue;
        RECT r = Bounds(item);
        if (PtInRect(&r, p)) return item.button;
      }
      return None;
    }

    void Leave() {
      HideHint();
      if (s.tracking) ShowCursor(FALSE);
      s.tracking = nullptr;
      s.hover = None;
    }

    LRESULT CALLBACK Proc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
      POINT p = {short(LOWORD(lp)), short(HIWORD(lp))};
      switch (msg) {
      case WM_MOUSEACTIVATE: return MA_NOACTIVATE;
      case WM_TIMER:
        if (hwnd == s.bar && wp == 1) ShowHint();
        return 0;
      case WM_NCHITTEST:
        if (hwnd == s.tip) return HTTRANSPARENT;
        break;
      case WM_ERASEBKGND: return 1;
      case WM_PAINT: Paint(hwnd); return 0;
      case WM_DISPLAYCHANGE: case WM_SETTINGCHANGE: case WM_DPICHANGED:
        if (hwnd == s.bar) s.layoutDirty = true;
        return 0;
      case WM_SETCURSOR:
        SetCursor(LoadCursor(nullptr, s.hover == Grip ? IDC_SIZEALL : s.hover ? IDC_HAND : IDC_ARROW));
        return TRUE;
      case WM_MOUSEMOVE:
      case WM_LBUTTONDOWN:
      case WM_LBUTTONUP: {
        if (hwnd == s.menu) MapWindowPoints(hwnd, s.bar, &p, 1);
        if (s.pressed == Grip && msg != WM_LBUTTONDOWN) {
          ClientToScreen(s.bar, &p);
          s.offset = {p.x - s.grab.x - s.area.left, p.y - s.grab.y - s.area.top + Px(kHeight) + Px(6)};
          Place();
          if (msg == WM_LBUTTONUP) ReleaseCapture();
          return 0;
        }
        const int hit = Hit(p);
        if (msg == WM_MOUSEMOVE) {
          // Capture routes dropdown moves to the bar even while the cursor is over the menu.
          HWND target = hit >= FirstDelay ? s.menu : hwnd;
          if (s.tracking != target) {
            Leave();
            TRACKMOUSEEVENT track{sizeof(track), TME_LEAVE, target, 0};
            // The windowed game hides the system cursor and draws its own inside its client.
            if (TrackMouseEvent(&track)) {
              ShowCursor(TRUE);
              s.tracking = target;
            }
          }
          const int hint = s.menu || s.pressed ? None : Hit(p, true);
          if (hint != s.hint) {
            HideHint();
            s.hint = hint;
            if (hint) SetTimer(s.bar, 1, 400, nullptr);
          }
          if (s.hover != hit) {
            s.hover = hit;
            SetCursor(LoadCursor(nullptr, hit == Grip ? IDC_SIZEALL : hit ? IDC_HAND : IDC_ARROW));
            Redraw();
          }
        } else if (msg == WM_LBUTTONDOWN) {
          HideHint();
          if (s.menu && hit < FirstDelay) {
            Dismiss();
            if (hit == Drop) return 0;
          }
          if (hit) {
            s.pressed = s.hover = hit;
            s.grab = p;
            // The dropdown already holds capture. Recapturing sends WM_CAPTURECHANGED even to the same window.
            if (GetCapture() != s.bar) SetCapture(s.bar);
            Redraw();
          }
        } else if (s.pressed) {
          const int pressed = s.pressed;
          Dismiss();
          if (hit == pressed) Click(hit);
        }
        return 0;
      }
      case WM_MOUSELEAVE:
        if (hwnd == s.tracking) {
          Leave();
          Redraw();
        }
        return 0;
      case WM_RBUTTONDOWN: case WM_CANCELMODE: Dismiss(); return 0;
      case WM_CAPTURECHANGED:
        s.pressed = None;
        if (s.menu) DestroyWindow(s.menu);
        Redraw();
        return 0;
      case WM_CLOSE:
        if (hwnd == s.menu) Dismiss();
        else if (Enabled(Close)) Click(Close);
        return 0;
      case WM_NCDESTROY:
        if (hwnd == s.tracking) Leave();
        if (hwnd == s.menu) s.menu = nullptr;
        if (hwnd == s.tip) s.tip = nullptr;
        if (hwnd == s.bar) {
          FreeGraphics();
          if (s.gdiplus) Gdiplus::GdiplusShutdown(s.gdiplus);
          s = {};
        }
        break;
      }
      return DefWindowProcW(hwnd, msg, wp, lp);
    }
  }

  void CloseToolbar() {
    if (s.bar) DestroyWindow(s.bar);
  }

  void SyncToolbar(HWND game, RECT screenArea, bool recording, bool paused, int countdown, int delay, bool audio, bool cursor) {
    if (game != s.game) CloseToolbar();
    if (!game || IsIconic(game) || !IsWindowVisible(game)) return;
    const bool opening = !s.bar;
    if (opening) {
      WNDCLASSW cls{};
      cls.hInstance = GetModuleHandleW(L"VideoRecorder.dll");
      cls.lpszClassName = kClass;
      cls.lpfnWndProc = Proc;
      if (!RegisterClassW(&cls) && GetLastError() != ERROR_CLASS_ALREADY_EXISTS) return;
      s.game = game;
      s.lastDelay = 3;
      s.bar = Popup(game, L"Video recorder", {screenArea.left, screenArea.top});
      if (!s.bar) return;
      Gdiplus::GdiplusStartupInput input;
      if (Gdiplus::GdiplusStartup(&s.gdiplus, &input, nullptr) != Gdiplus::Ok) {
        CloseToolbar();
        return;
      }
    }
    const bool controlsChanged = opening || recording != s.recording || paused != s.paused ||
                                 (countdown > 0) != (s.countdown > 0) || delay != s.delay || audio != s.audio || cursor != s.cursor;
    const bool changed = controlsChanged || countdown != s.countdown;
    if (s.recording != recording) s.layoutDirty = true;
    s.paused = paused;
    s.recording = recording;
    s.countdown = countdown;
    s.delay = delay;
    if (delay) s.lastDelay = delay;
    s.audio = audio;
    s.cursor = cursor;
    if (s.menu && Locked()) Dismiss();
    if (opening || s.layoutDirty || !EqualRect(&screenArea, &s.area)) {
      MONITORINFO info{};
      info.cbSize = sizeof(info);
      if (!GetMonitorInfoW(MonitorFromRect(&screenArea, MONITOR_DEFAULTTONEAREST), &info)) return;
      s.layoutDirty = false;
      s.work = info.rcWork;
      s.area = screenArea;
      const int dpi = std::min<int>(GetDpiForWindow(s.bar), 96 * (s.work.right - s.work.left) / kWidth);
      if (s.dpi != dpi) {
        if (s.buffer) FreeGraphics();
        if (!InitGraphics(dpi)) {
          CloseToolbar();
          return;
        }
      }
      Place();
      HideHint();
      Redraw();
    } else if (changed) {
      if (controlsChanged) HideHint();
      Redraw();
    }
    if (opening) {
      Paint(s.bar);
      ShowWindow(s.bar, SW_SHOWNOACTIVATE);
    }
  }
}
