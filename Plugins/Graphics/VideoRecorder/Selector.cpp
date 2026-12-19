#include "Selector.h"
#include "Encoder.h"

#include <algorithm>
#include <cstdint>
#include <cwchar>
#include <iterator>

namespace recorder {
  namespace {
    enum Grip { Left = 1, Right = 2, Top = 4, Bottom = 8, Move = 16, Draw = 32 };
    constexpr int kGrips[] = {Left | Top, Top, Top | Right, Right, Right | Bottom, Bottom, Bottom | Left, Left};
    enum class Button { None, Apply, Cancel, Clear };
    constexpr int kBarWidth = 196, kBarHeight = 44;

    struct Selector {
      HWND game, overlay, keyboard, panel, previousFocus;
      HWND insertAfter;
      bool editing, recording;
      int width, height;   // viewport pixels
      int cx, cy, dpi;     // game client pixels
      Area box, start;
      POINT down;
      int grip;
      Button pressed;
      HDC dc;
      HBITMAP image;
      HFONT font;
      std::uint32_t* pixels;
    } s;

    int Px(int n) { return MulDiv(n, s.dpi, 96); }
    void Redraw() { InvalidateRect(s.overlay, nullptr, FALSE); }

    bool CoversWindow() {
      return !s.box.x && !s.box.y && s.box.width == (s.width & ~1) && s.box.height == (s.height & ~1);
    }

    void ApplySelection() { SetArea(CoversWindow() ? Area{} : s.box); }

    int Even(int n, int limit) { return std::clamp(n & ~1, 64, limit & ~1); }

    void Place(int x, int y) {
      s.box.x = std::clamp(x, 0, s.width - s.box.width);
      s.box.y = std::clamp(y, 0, s.height - s.box.height);
    }

    // Round only the final dimensions to video pixels. Limit the scale by both axes so a constrained drag
    // doesn't stretch the rectangle when it reaches the frame edge.
    bool Proportional(int& w, int& h, int maxW, int maxH, int rw, int rh, bool byWidth) {
      const double low = 64.0 / std::min(rw, rh);
      const double high = std::min(double(maxW & ~1) / rw, double(maxH & ~1) / rh);
      if (low > high) return false;
      const double scale = std::clamp(byWidth ? double(w) / rw : double(h) / rh, low, high);
      w = Even(int(scale * rw + 1), maxW);
      h = Even(int(scale * rh + 1), maxH);
      return true;
    }

    RECT Frame() {
      const Area& a = s.box;
      if (a.Full()) return {0, 0, s.cx, s.cy};
      return {MulDiv(a.x, s.cx, s.width), MulDiv(a.y, s.cy, s.height),
              MulDiv(a.x + a.width, s.cx, s.width), MulDiv(a.y + a.height, s.cy, s.height)};
    }

    RECT Handle(const RECT& r, int grip, int radius) {
      const int x = grip & Left ? r.left : grip & Right ? r.right : (r.left + r.right) / 2;
      const int y = grip & Top ? r.top : grip & Bottom ? r.bottom : (r.top + r.bottom) / 2;
      return {x - radius, y - radius, x + radius, y + radius};
    }

    int Hit(POINT p) {
      if (CoversWindow()) return Draw;
      const RECT r = Frame();
      for (int grip : kGrips) {
        const RECT handle = Handle(r, grip, Px(9));
        if (PtInRect(&handle, p)) return grip;
      }
      return PtInRect(&r, p) ? Move : Draw;
    }

    POINT Pixel(POINT p) {
      return {MulDiv(p.x, s.width, s.cx), MulDiv(p.y, s.height, s.cy)};
    }

    void Drag(POINT p, bool shift) {
      const Area& a = s.start;
      const int dx = p.x - s.down.x, dy = p.y - s.down.y;
      if (s.grip == Move) {
        Place(a.x + dx, a.y + dy);
      } else {
        // A corner anchors its opposite corner; a side anchors the midpoint of the opposite side.
        const bool draw = s.grip == Draw;
        if (draw && !dx && !dy) return;
        const int gx = draw ? (dx < 0 ? -1 : 1) : (s.grip & Right ? 1 : s.grip & Left ? -1 : 0);
        const int gy = draw ? (dy < 0 ? -1 : 1) : (s.grip & Bottom ? 1 : s.grip & Top ? -1 : 0);
        const int x = draw ? int(s.down.x) : a.x + (1 - gx) * a.width / 2;
        const int y = draw ? int(s.down.y) : a.y + (1 - gy) * a.height / 2;
        const int maxW = gx < 0 ? x : gx > 0 ? s.width - x : 2 * std::min(x, s.width - x);
        const int maxH = gy < 0 ? y : gy > 0 ? s.height - y : 2 * std::min(y, s.height - y);
        if (maxW < 64 || maxH < 64) return;
        int w = (draw ? 0 : a.width) + gx * dx;
        int h = (draw ? 0 : a.height) + gy * dy;
        if (shift) {
          const bool byWidth = gx && (!gy || std::abs(double(dx)) * a.height >= std::abs(double(dy)) * a.width);
          if (!Proportional(w, h, maxW, maxH, a.width, a.height, byWidth)) return;
        } else {
          w = Even(w, maxW);
          h = Even(h, maxH);
        }
        s.box = {x - (1 - gx) * w / 2, y - (1 - gy) * h / 2, w, h};
      }
      Redraw();
    }

    void Key(WPARAM key) {
      if (key == VK_ESCAPE) { CloseAreaOverlay(); return; }
      if (key == VK_RETURN) { ApplySelection(); return; }
      if (!s.grip && key >= VK_LEFT && key <= VK_DOWN) {
        Place(s.box.x + (key == VK_RIGHT) - (key == VK_LEFT), s.box.y + (key == VK_DOWN) - (key == VK_UP));
        Redraw();
      }
    }

    RECT Bar() {
      const RECT frame = Frame();
      const int x = (s.cx - Px(kBarWidth)) / 2;
      const int h = Px(kBarHeight), gap = Px(12);
      // Leave the bottom grip accessible even when the selection fills the window.
      int y = frame.bottom + gap;
      if (y + h > s.cy) y = frame.top >= h + gap ? frame.top - gap - h : std::max(0, s.cy - h - gap);
      return {x, y, x + Px(kBarWidth), y + h};
    }

    RECT ButtonRect(Button button) {
      if (button == Button::Clear) {
        const RECT r = Frame();
        const int right = r.right - r.left;
        const int size = std::min<int>({Px(24), right, int(r.bottom - r.top)});
        return {right - size, 0, right, size};
      }
      const RECT bar = Bar();
      const int x = bar.left + Px(button == Button::Apply ? 6 : 102);
      return {x, bar.top + Px(6), x + Px(88), bar.bottom - Px(6)};
    }

    bool CanClear() {
      return !s.recording && !s.box.Full() && !CoversWindow();
    }

    Button ButtonAt(POINT p) {
      if (!s.editing) {
        const RECT clear = ButtonRect(Button::Clear);
        return CanClear() && PtInRect(&clear, p) ? Button::Clear : Button::None;
      }
      for (Button button : {Button::Apply, Button::Cancel}) {
        const RECT r = ButtonRect(button);
        if (PtInRect(&r, p)) return button;
      }
      return Button::None;
    }

    void Fill(HDC dc, RECT rect, COLORREF color) {
      SetDCBrushColor(dc, color);
      FillRect(dc, &rect, static_cast<HBRUSH>(GetStockObject(DC_BRUSH)));
    }

    void Toolbar() {
      Fill(s.dc, Bar(), RGB(26, 30, 37));
      SetTextColor(s.dc, RGB(242, 245, 249));
      for (Button button : {Button::Apply, Button::Cancel}) {
        RECT r = ButtonRect(button);
        const bool apply = button == Button::Apply;
        Fill(s.dc, r, apply ? RGB(0, 120, 212) : RGB(46, 52, 62));
        DrawTextW(s.dc, apply ? L"Apply" : L"Cancel", -1, &r, DT_SINGLELINE | DT_CENTER | DT_VCENTER);
      }
    }

    // A separate owned popup, never the renderer's back buffer. Color-keyed gaps pass input straight through;
    // WM_NCHITTEST also passes through the visible dots. Unlike the editor this needs no retained CPU bitmap.
    void PaintOutline(HWND hwnd) {
      PAINTSTRUCT ps;
      HDC dc = BeginPaint(hwnd, &ps);
      RECT client;
      GetClientRect(hwnd, &client);
      Fill(dc, client, RGB(0, 0, 0));
      const int dot = std::max(1, Px(2)), step = dot * 2;
      const COLORREF color = s.recording ? RGB(255, 48, 48) : RGB(255, 230, 0);
      auto mark = [&](int x, int y) {
        Fill(dc, {x, y, x + dot, y + dot}, color);
      };
      for (int x = 1; x < client.right; x += step) {
        mark(x, 1);
        mark(x, client.bottom - dot - 1);
      }
      for (int y = step + 1; y < client.bottom - dot; y += step) {
        mark(1, y);
        mark(client.right - dot - 1, y);
      }
      if (CanClear()) {
        const RECT r = ButtonRect(Button::Clear);
        Fill(dc, r, RGB(26, 30, 37));
        const int inset = r.bottom / 4;
        HPEN pen = CreatePen(PS_SOLID, std::max(1, Px(2)), RGB(255, 255, 255));
        HGDIOBJ old = SelectObject(dc, pen);
        MoveToEx(dc, r.left + inset, inset, nullptr);
        LineTo(dc, r.right - inset, r.bottom - inset);
        MoveToEx(dc, r.right - inset, inset, nullptr);
        LineTo(dc, r.left + inset, r.bottom - inset);
        SelectObject(dc, old);
        DeleteObject(pen);
      }
      EndPaint(hwnd, &ps);
    }

    bool Paint() {
      const RECT r = Frame();
      // Alpha zero would let clicks through the layered window to the game. Keep even the clear part hittable.
      constexpr std::uint32_t dim = 0x90000000, clear = 0x01000000;
      auto* line = s.pixels;
      std::fill_n(line, r.top * s.cx, dim);
      line += r.top * s.cx;
      for (int y = r.top; y < r.bottom; ++y, line += s.cx) {
        std::fill(line, line + r.left, dim);
        std::fill(line + r.left, line + r.right, clear);
        std::fill(line + r.right, line + s.cx, dim);
      }
      std::fill_n(line, (s.cy - r.bottom) * s.cx, dim);
      const auto strip = [](RECT rect, std::uint32_t color) {
        const int x = std::max<int>(0, rect.left), end = std::min<int>(s.cx, rect.right);
        for (int y = std::max<int>(0, rect.top); y < std::min<int>(s.cy, rect.bottom); ++y)
          std::fill(s.pixels + y * s.cx + x, s.pixels + y * s.cx + end, color);
      };
      if (!CoversWindow()) {
        constexpr std::uint32_t accent = 0xff39c5ff;
        const int edge = Px(2);
        strip({r.left, r.top, r.right, r.top + edge}, accent);
        strip({r.left, r.bottom - edge, r.right, r.bottom}, accent);
        strip({r.left, r.top, r.left + edge, r.bottom}, accent);
        strip({r.right - edge, r.top, r.right, r.bottom}, accent);
        for (int grip : kGrips) {
          strip(Handle(r, grip, Px(6)), 0xff11202a);
          strip(Handle(r, grip, Px(5)), accent);
        }
      }
      Toolbar();
      // GDI does not preserve the DIB's alpha byte. Only the toolbar uses GDI text and needs opacity restored.
      GdiFlush();
      const RECT bar = Bar();
      for (int y = bar.top; y < bar.bottom; ++y)
        for (int x = bar.left; x < bar.right; ++x) s.pixels[y * s.cx + x] |= 0xff000000;
      POINT origin{};
      SIZE size{s.cx, s.cy};
      BLENDFUNCTION blend{AC_SRC_OVER, 0, 255, AC_SRC_ALPHA};
      return UpdateLayeredWindow(s.overlay, nullptr, nullptr, &size, s.dc, &origin, 0, &blend, ULW_ALPHA) != FALSE;
    }

    void Cursor(POINT p) {
      const RECT bar = Bar();
      const int grip = s.grip ? s.grip : !s.editing || PtInRect(&bar, p) ? 0 : Hit(p);
      LPCTSTR cursor = ButtonAt(p) != Button::None ? IDC_HAND : IDC_ARROW;
      switch (grip) {
      case Draw: cursor = IDC_CROSS; break;
      case Move: cursor = IDC_SIZEALL; break;
      case Top: case Bottom: cursor = IDC_SIZENS; break;
      case Left: case Right: cursor = IDC_SIZEWE; break;
      case Left | Top: case Right | Bottom: cursor = IDC_SIZENWSE; break;
      case Right | Top: case Left | Bottom: cursor = IDC_SIZENESW; break;
      }
      SetCursor(LoadCursor(nullptr, cursor));
    }

    LRESULT CALLBACK Proc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
      if (s.editing && msg == WM_KEYDOWN) { Key(wp); return 0; }
      if (s.editing && (msg == WM_MOUSEWHEEL || msg == WM_MOUSEHWHEEL)) return 0;
      if (hwnd != s.overlay) return DefWindowProcW(hwnd, msg, wp, lp);
      const POINT point{short(LOWORD(lp)), short(HIWORD(lp))};
      switch (msg) {
      case WM_MOUSEACTIVATE: return MA_NOACTIVATE;
      case WM_NCHITTEST: {
        if (s.editing) return HTCLIENT;
        POINT p = point;
        ScreenToClient(hwnd, &p);
        return ButtonAt(p) == Button::Clear ? HTCLIENT : HTTRANSPARENT;
      }
      case WM_SETCURSOR: {
        POINT p;
        GetCursorPos(&p);
        ScreenToClient(hwnd, &p);
        Cursor(p);
        return TRUE;
      }
      case WM_LBUTTONDOWN: {
        if (s.editing) SetFocus(s.keyboard);
        s.pressed = ButtonAt(point);
        if (s.pressed != Button::None) {
          SetCapture(hwnd);
          return 0;
        }
        const RECT bar = Bar();
        if (!s.editing || PtInRect(&bar, point)) return 0;
        s.start = s.box;
        s.down = Pixel(point);
        s.grip = Hit(point);
        SetCapture(hwnd);
        Redraw();
        return 0;
      }
      case WM_MOUSEMOVE:
      case WM_LBUTTONUP:
        if (msg == WM_MOUSEMOVE) Cursor(point);
        if (s.pressed != Button::None && msg == WM_LBUTTONUP) {
          const Button pressed = s.pressed;
          ReleaseCapture();
          if (ButtonAt(point) != pressed) return 0;
          if (pressed == Button::Apply) ApplySelection();
          else if (pressed == Button::Cancel) CloseAreaOverlay();
          else if (!s.recording && !Accepting()) SetArea({});
        } else if (s.grip) {
          Drag(Pixel(point), (wp & MK_SHIFT) != 0);
          if (msg == WM_LBUTTONUP) ReleaseCapture();
        }
        return 0;
      case WM_CAPTURECHANGED: s.grip = 0; s.pressed = Button::None; return 0;
      case WM_TIMER: {
        RECT rect;
        POINT origin{};
        if (!GetClientRect(s.game, &rect) || rect.right != s.cx || rect.bottom != s.cy || IsIconic(s.game) ||
            !IsWindowVisible(s.game) || !ClientToScreen(s.game, &origin)) {
          CloseAreaOverlay();
          return 0;
        }
        if (!s.editing) {
          const RECT frame = Frame();
          origin.x += frame.left;
          origin.y += frame.top;
        }
        GetWindowRect(hwnd, &rect);
        if (rect.left != origin.x || rect.top != origin.y)
          SetWindowPos(hwnd, nullptr, origin.x, origin.y, 0, 0, SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE);
        if (s.editing && GetActiveWindow() == s.game && GetFocus() != s.keyboard) SetFocus(s.keyboard);
        return 0;
      }
      case WM_PAINT:
        if (s.editing) {
          ValidateRect(hwnd, nullptr);
          Paint();
        } else PaintOutline(hwnd);
        return 0;
      case WM_DESTROY:
        if (GetCapture() == hwnd) ReleaseCapture();
        if (s.editing) {
          if (GetActiveWindow() == s.game && GetFocus() == s.keyboard && IsWindow(s.previousFocus)) SetFocus(s.previousFocus);
          if (IsWindow(s.keyboard)) DestroyWindow(s.keyboard);
          if (IsWindow(s.panel)) ShowWindow(s.panel, SW_SHOWNOACTIVATE);
          DeleteDC(s.dc);
          DeleteObject(s.image);
          DeleteObject(s.font);
        }
        s = {};
        return 0;
      }
      return DefWindowProcW(hwnd, msg, wp, lp);
    }

    BOOL CALLBACK FindPanel(HWND window, LPARAM) {
      if (GetWindow(window, GW_OWNER) != s.game || !IsWindowVisible(window)) return TRUE;
      wchar_t name[64];
      if (!GetClassNameW(window, name, int(std::size(name)))) return TRUE;
      if (!std::wcscmp(name, L"RoGameControlPanel")) s.panel = window;
      else if (std::wcscmp(name, L"RoVideoRecorderToolbar")) return TRUE;
      s.insertAfter = window;
      return TRUE;
    }

    bool OpenOverlay(HWND game, int width, int height, const Area& area, bool editing, bool recording) {
      RECT client;
      POINT origin{};
      if (!game || IsIconic(game) || !IsWindowVisible(game) ||
          !GetClientRect(game, &client) || !ClientToScreen(game, &origin)) return false;
      WNDCLASSW cls{};
      cls.hInstance = GetModuleHandleW(L"VideoRecorder.dll");
      cls.lpszClassName = L"RoVideoRecorderSelector";
      cls.lpfnWndProc = Proc;
      if (!RegisterClassW(&cls) && GetLastError() != ERROR_CLASS_ALREADY_EXISTS) {
        g_host->Log("%s: cannot register the area selector (%lu)", kName, GetLastError());
        return false;
      }
      s.game = game;
      s.editing = editing;
      s.recording = recording;
      s.width = width;
      s.height = height;
      s.cx = client.right;
      s.cy = client.bottom;
      HDC dc = GetDC(game);
      s.dpi = std::min({GetDeviceCaps(dc, LOGPIXELSY), 96 * s.cx / (kBarWidth + 16), 96 * s.cy / (kBarHeight + 16)});
      ReleaseDC(game, dc);
      if (s.dpi <= 0) return false;
      s.box = area;
      if (editing && !area.Fits(width, height)) {
        const int w = Even(width, width), h = Even(height, height);
        s.box = {(width - w) / 2, (height - h) / 2, w, h};
      }
      RECT bounds = editing ? client : Frame();
      if (IsRectEmpty(&bounds)) return false;
      OffsetRect(&bounds, origin.x, origin.y);
      s.overlay = CreateWindowExW(WS_EX_LAYERED | WS_EX_NOACTIVATE | WS_EX_TOOLWINDOW, cls.lpszClassName, L"Recording area",
                                  WS_POPUP, bounds.left, bounds.top, bounds.right - bounds.left, bounds.bottom - bounds.top,
                                  game, nullptr, cls.hInstance, nullptr);
      if (!s.overlay || !SetTimer(s.overlay, 1, 100, nullptr)) {
        g_host->Log("%s: cannot create the area overlay (%lu)", kName, GetLastError());
        CloseAreaOverlay();
        return false;
      }
      EnumThreadWindows(GetCurrentThreadId(), FindPanel, 0);
      return true;
    }
  }

  bool Selecting() { return s.overlay && s.editing; }

  bool OutlineBounds(RECT& screenArea) {
    return s.overlay && !s.editing && IsWindowVisible(s.overlay) && GetWindowRect(s.overlay, &screenArea);
  }

  void CloseAreaOverlay() {
    if (s.overlay) DestroyWindow(s.overlay);
  }

  void SyncAreaOverlay(HWND game, int width, int height, const Area& area, bool recording) {
    if (s.overlay) {
      const bool sameArea = s.editing || (s.box.x == area.x && s.box.y == area.y && s.box.width == area.width && s.box.height == area.height);
      if (s.game == game && s.width == width && s.height == height && s.recording == recording && sameArea) return;
      CloseAreaOverlay();
    }
    if (width < 64 || height < 64 || (!area.Full() && !area.Fits(width, height)) ||
        !OpenOverlay(game, width, height, area, false, recording)) return;
    // Put the outline behind the game's other owned windows, including the recorder toolbar.
    if (!SetLayeredWindowAttributes(s.overlay, RGB(0, 0, 0), 0, LWA_COLORKEY) ||
        !SetWindowPos(s.overlay, s.insertAfter, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE | SWP_NOOWNERZORDER | SWP_SHOWWINDOW)) {
      g_host->Log("%s: cannot display the recording area (%lu)", kName, GetLastError());
      CloseAreaOverlay();
    }
  }

  void SelectArea(HWND game, int width, int height, const Area& area) {
    if (Selecting() || width < 64 || height < 64) return;
    CloseAreaOverlay();
    if (!OpenOverlay(game, width, height, area, true, false)) return;
    // Activating a second top-level window deactivates the renderer. Only the editor needs keyboard focus.
    s.previousFocus = GetFocus();
    s.keyboard = CreateWindowExW(0, L"RoVideoRecorderSelector", nullptr, WS_CHILD | WS_VISIBLE, 0, 0, 0, 0, game, nullptr,
                                 GetModuleHandleW(L"VideoRecorder.dll"), nullptr);
    s.dc = CreateCompatibleDC(nullptr);
    BITMAPINFO info{};
    info.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
    info.bmiHeader.biWidth = s.cx;
    info.bmiHeader.biHeight = -s.cy;
    info.bmiHeader.biPlanes = 1;
    info.bmiHeader.biBitCount = 32;
    info.bmiHeader.biCompression = BI_RGB;
    s.image = CreateDIBSection(s.dc, &info, DIB_RGB_COLORS, reinterpret_cast<void**>(&s.pixels), nullptr, 0);
    s.font = CreateFontW(-Px(14), 0, 0, 0, FW_NORMAL, FALSE, FALSE, FALSE, DEFAULT_CHARSET, 0, 0, ANTIALIASED_QUALITY, 0, L"Segoe UI");
    if (!s.keyboard || !s.dc || !s.image || !s.font) {
      g_host->Log("%s: cannot initialize the area selector (%lu)", kName, GetLastError());
      CloseAreaOverlay();
      return;
    }
    SelectObject(s.dc, s.image);
    SelectObject(s.dc, s.font);
    SetBkMode(s.dc, TRANSPARENT);
    if (s.panel) ShowWindow(s.panel, SW_HIDE);
    if (!Paint()) {
      g_host->Log("%s: cannot display the area selector (%lu)", kName, GetLastError());
      CloseAreaOverlay();
      return;
    }
    ShowWindow(s.overlay, SW_SHOWNOACTIVATE);
    if (GetActiveWindow() == game) SetFocus(s.keyboard);
  }
}
