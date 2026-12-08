// A third-person camera: behind and above the player, turned with the right mouse button, zoomed with the wheel, and
// the W A S D key positions walk relative to where the camera faces. The game's own camera is already an orbit around
// the player (CView: target = the player, pitch, yaw, distance, smoothed by CView::Smooth), so this only drives it.
// - CGameMode::ProcessRightButtonDrag (hooked, replaced while in a map): the game's right-drag turns the camera only
//   within limits (fixed yaw on many maps, a few degrees of tilt). Here, while the right button is held, the mouse's
//   motion turns desiredYaw freely and desiredPitch between -85 and -5 (from straight above to almost level), the
//   cursor staying where it was pressed.
// - CGameMode::ProcessMouseWheel (hooked): the wheel sets desiredDistance between 60 and 600 (the game clamps it to its
//   own, much narrower, range); with Ctrl or a skill being aimed, the game's own wheel runs.
// - Free walking: while a W A S D key position is held (scan codes: Z Q S D on AZERTY, W A S D on QWERTY or QWERTZ) and
//   no text field has the keyboard (the focused window's IsEditable(), as ApplicationWindow's WM_CHAR routing), the
//   player's shown position moves continuously in the camera's direction at the game's walk speed
//   (CSession::m_moveSpeed ms per cell), between cells. The server only knows cells: each time the shown position
//   enters a new cell, MM_REQUEST_MOVE (the request a ground click sends) asks for that cell, a one-step path.
//   CGameMode::ProcessInput (hooked) does this before the original.
// - CGameActor::ProcessState (hooked, virtual) for the player while walking freely: the game's own route walking
//   (ST_MOVE, from the server's ZC_NOTIFY_PLAYERMOVE) would pull the shown position back to cell centres, so the route
//   is dropped and the player kept in ST_MOVE with the walk animation advanced by the distance moved
//   (ProcessMotionWithDist, as the game's own walking does). When the keys are released, a last request for the
//   current cell is sent and the game's state handling takes over again (it settles on the server's cell).
// - CGameMode::InitializeCamera (hooked): each map starts with the camera behind the player at Distance, looking down
//   30 degrees.
#include "RoPlugin.h"

#include "Client/Application/ApplicationWindow.h"
#include "Client/Input/Mouse.h"
#include "Client/Mode/CGameMode.h"
#include "Client/Mode/GameModeEnums.h"
#include "Client/Mode/ModeMessage.h"
#include "Client/Mode/ModeMgr.h"
#include "Client/Session/Session.h"
#include "Contents/Actors/Pc.h"
#include "Contents/Camera/Camera.h"
#include "Contents/World/World.h"
#include "Resource/World/TerrainResource.h"
#include "UI/Edit/UIEditCtrl.h"
#include "UI/Chat/UINewChatWnd.h"
#include "UI/Window/UIWindow.h"
#include "UI/Window/UIWindowMgr.h"

#include <windows.h>

#include <algorithm>
#include <cmath>

namespace {
  constexpr const char* kName = "ThirdPerson";
  constexpr float kPi = 3.14159265f;
  constexpr float kMinPitch = -85.0f;
  constexpr float kMaxPitch = -5.0f;
  constexpr float kStartPitch = -30.0f;
  constexpr float kMinDistance = 60.0f;
  constexpr float kMaxDistance = 600.0f;
  constexpr float kWheelStep = 25.0f;
  // Free walking: how far the shown position may run ahead of the cell the server was last asked for (in cells), and
  // the smallest interval between two move requests (the game itself sends at most one per 350 ms).
  constexpr float kMaxLead = 1.5f;
  constexpr DWORD kRequestInterval = 120;
  // Scan codes (set 1) of the W A S D positions, the same keys on every layout.
  constexpr UINT kForward = 0x11;
  constexpr UINT kLeft = 0x1E;
  constexpr UINT kBack = 0x1F;
  constexpr UINT kRight = 0x20;

  float g_sensitivity;
  bool g_invertY;
  float g_distance;

  bool g_dragging;
  POINT g_dragAnchor;

  // Free walking state: on while a key is held; the cell last requested from the server; when it was sent.
  bool g_walking;
  int g_requestedColumn = -1;
  int g_requestedRow = -1;
  DWORD g_lastRequest;
  LARGE_INTEGER g_lastFrame;

  void (CGameMode::*g_processInput)();
  void (CGameMode::*g_processRightButtonDrag)();
  void (CGameMode::*g_processMouseWheel)(int);
  void (CGameMode::*g_initializeCamera)();
  bool (CGameActor::*g_processState)();

  bool KeyDown(int key) {
    return (GetAsyncKeyState(key) & 0x8000) != 0;
  }

  // The key at a physical position, whatever the keyboard layout prints on it.
  bool PositionDown(UINT scanCode) {
    const UINT key = MapVirtualKeyA(scanCode, MAPVK_VSC_TO_VK_EX);
    return key != 0 && KeyDown(static_cast<int>(key));
  }

  bool GameHasFocus() {
    return GetForegroundWindow() == hWnd && !IsIconic(hWnd);
  }

  // Keys go to a text field when the window with the keyboard can be typed in (chat, any edit box). The game gives
  // the chat box the keyboard on entering a map even when the chat input is closed (Enter opens it, chatModeChanged):
  // the closed box is moved off screen (UINewChatWnd::ApplyInputLayout) and typing into it is not typing.
  bool Typing() {
    UIWindow* focus = g_windowMgr.GetHoverWindow();
    if (!focus || !focus->IsEditable()) {
      return false;
    }
    const UINewChatWnd* chat = g_windowMgr.chatWnd;
    const bool chatBox = chat && (focus == chat->m_chatEdit || focus == chat->m_whisperEdit);
    return !(chatBox && g_windowMgr.chatModeChanged && !g_windowMgr.inputSuggestionsEnabled);
  }

  // The direction the camera faces, on the ground. CView::Refresh places the eye at the target plus the orbit of
  // (0, 0, -distance), so the camera looks along +z rotated by yaw.
  void Facing(float yawDegrees, float& x, float& z) {
    const float yaw = yawDegrees / 180.0f * kPi;
    x = std::sin(yaw);
    z = std::cos(yaw);
  }

  // The cell at world (x, z): CWorld::WorldToCell.
  void Cell(const C3dAttr* terrain, float x, float z, int& column, int& row) {
    column = static_cast<int>(x) / terrain->cellSize + terrain->width / 2;
    row = static_cast<int>(z) / terrain->cellSize + terrain->height / 2;
  }

  // Ends free walking: the server is asked for the cell the player stands on, and the game's own movement takes over.
  void StopWalking(CGameMode* mode, CPlayer* player, C3dAttr* terrain) {
    if (!g_walking) {
      return;
    }
    g_walking = false;
    if (player && terrain) {
      int column = 0;
      int row = 0;
      Cell(terrain, player->placement.position.x, player->placement.position.z, column, row);
      if (column != g_requestedColumn || row != g_requestedRow) {
        mode->SendMsg(MM_REQUEST_MOVE, column, row, 0, 0);
      }
      player->SetState(ST_STAND, 1);
    }
    g_requestedColumn = g_requestedRow = -1;
  }

  // Moves the player's shown position for this frame while a key is held, and asks the server for each new cell.
  void Walk(CGameMode* mode) {
    CPlayer* player = mode->scene ? mode->scene->player : nullptr;
    C3dAttr* terrain = mode->scene ? mode->scene->terrain : nullptr;
    // Elapsed time from the high-resolution counter: GetTickCount steps by ~15.6 ms, which at a high frame rate moves
    // the player nothing on some frames and a double step on others (a visible shake against the smooth camera).
    LARGE_INTEGER counter;
    LARGE_INTEGER frequency;
    QueryPerformanceCounter(&counter);
    QueryPerformanceFrequency(&frequency);
    const float elapsed = g_lastFrame.QuadPart
                              ? std::min(static_cast<float>(counter.QuadPart - g_lastFrame.QuadPart) * 1000.0f /
                                             static_cast<float>(frequency.QuadPart),
                                         100.0f)
                              : 0.0f;
    g_lastFrame = counter;
    const DWORD now = GetTickCount();
    if (!player || !terrain || terrain->cellSize <= 0) {
      return;
    }
    float forward = 0.0f;
    float side = 0.0f;
    if (!Typing() && GameHasFocus()) {
      forward += PositionDown(kForward) ? 1.0f : 0.0f;
      forward -= PositionDown(kBack) ? 1.0f : 0.0f;
      side += PositionDown(kRight) ? 1.0f : 0.0f;
      side -= PositionDown(kLeft) ? 1.0f : 0.0f;
    }
    // Only from standing or walking: a skill, an attack or sitting keeps the game in charge.
    const int state = player->render.state;
    if ((forward == 0.0f && side == 0.0f) || (state != ST_STAND && state != ST_MOVE)) {
      StopWalking(mode, player, terrain);
      return;
    }
    float fx = 0.0f;
    float fz = 0.0f;
    Facing(mode->camera->camera.yaw, fx, fz);
    // Right of the camera's direction: a quarter turn on the ground.
    float dx = fx * forward + fz * side;
    float dz = fz * forward - fx * side;
    const float length = std::sqrt(dx * dx + dz * dz);
    dx /= length;
    dz /= length;

    const float cell = static_cast<float>(terrain->cellSize);
    const float speed = cell / static_cast<float>(std::max(g_session.m_moveSpeed, 50));  // world units per ms
    float x = player->placement.position.x + dx * speed * elapsed;
    float z = player->placement.position.z + dz * speed * elapsed;
    if (g_walking && g_requestedColumn >= 0) {
      // Never further ahead of the requested cell than kMaxLead cells: the server may be slower or refuse the cell.
      float centreX = 0.0f;
      float centreZ = 0.0f;
      mode->CellCenter(g_requestedColumn, g_requestedRow, centreX, centreZ);
      const float limit = kMaxLead * cell;
      x = std::clamp(x, centreX - limit, centreX + limit);
      z = std::clamp(z, centreZ - limit, centreZ + limit);
    }
    const float moved = std::sqrt((x - player->placement.position.x) * (x - player->placement.position.x) +
                                  (z - player->placement.position.z) * (z - player->placement.position.z));
    if (!g_walking) {
      g_walking = true;
      player->SetState(ST_MOVE, 0);
    }
    player->route.points.clear();
    player->placement.position.x = x;
    player->placement.position.z = z;
    player->placement.position.y = terrain->Height(x, z);
    float angle = std::atan2(dx, -dz) / kPi * 180.0f;
    if (angle < 0.0f) {
      angle += 360.0f;
    }
    player->render.angle = angle;
    player->render.previousAnimation = player->Get8Dir(angle) + player->render.animation;
    player->dist += moved;
    player->ProcessMotionWithDist();

    int column = 0;
    int row = 0;
    Cell(terrain, x, z, column, row);
    if ((column != g_requestedColumn || row != g_requestedRow) && now - g_lastRequest >= kRequestInterval) {
      g_requestedColumn = column;
      g_requestedRow = row;
      g_lastRequest = now;
      mode->SendMsg(MM_REQUEST_MOVE, column, row, 0, 0);
    }
  }

  struct ActorHook : CGameActor {
    bool ProcessStateDetour() {
      CGameMode* mode = g_modeMgr.GetGameMode();
      CPlayer* player = mode && mode->scene ? mode->scene->player : nullptr;
      if (g_walking && static_cast<CGameActor*>(player) == this) {
        // The server's route would pull the shown position back to cell centres; the walk is ours while keys are held.
        this->route.points.clear();
        if (this->render.state != ST_MOVE && this->render.state != ST_STAND) {
          // The server changed the state (hit, skill, death): free walking ends, the game takes over.
          g_walking = false;
          g_requestedColumn = g_requestedRow = -1;
          return (this->*g_processState)();
        }
        return true;
      }
      return (this->*g_processState)();
    }
  };

  struct GameModeHook : CGameMode {
    void ProcessInputDetour() {
      if (this->scene && this->camera) {
        Walk(this);
      }
      (this->*g_processInput)();
    }

    void ProcessRightButtonDragDetour() {
      if (!this->camera || !GameHasFocus() || !KeyDown(VK_RBUTTON)) {
        g_dragging = false;
        return;
      }
      POINT cursor;
      GetCursorPos(&cursor);
      if (!g_dragging) {
        g_dragging = true;
        g_dragAnchor = cursor;
        return;
      }
      const int dx = cursor.x - g_dragAnchor.x;
      const int dy = cursor.y - g_dragAnchor.y;
      CameraState& camera = this->camera->camera;
      camera.desiredYaw += static_cast<float>(dx) * g_sensitivity;
      // Mouse up raises the camera (a lower, more negative pitch looks down from higher), as in most 3D games.
      camera.desiredPitch = std::clamp(camera.desiredPitch + static_cast<float>(g_invertY ? dy : -dy) * g_sensitivity, kMinPitch, kMaxPitch);
      // The camera follows at once while turning (CView::Smooth eases it in tenths otherwise).
      camera.yaw = camera.desiredYaw;
      camera.pitch = camera.desiredPitch;
      SetCursorPos(g_dragAnchor.x, g_dragAnchor.y);
    }

    void ProcessMouseWheelDetour(int requireControl) {
      if (!this->camera || g_mouse.wheel == 0 || KeyDown(VK_CONTROL) || this->skillUseType != SUT_NOSKILL) {
        (this->*g_processMouseWheel)(requireControl);
        return;
      }
      CameraState& camera = this->camera->camera;
      camera.desiredDistance = std::clamp(camera.desiredDistance + (g_mouse.wheel > 0 ? -kWheelStep : kWheelStep), kMinDistance, kMaxDistance);
      g_distance = camera.desiredDistance;
    }

    void InitializeCameraDetour() {
      (this->*g_initializeCamera)();
      if (!this->camera) {
        return;
      }
      CameraState& camera = this->camera->camera;
      camera.pitch = camera.desiredPitch = kStartPitch;
      camera.distance = camera.desiredDistance = g_distance;
    }
  };
}

RO_PLUGIN_EXPORT bool RoPlugin_Init(const RoHostApi* host) {
  if (host->version < 6) {
    host->Log("%s: needs RoPluginHost API 6 for settings, found %u", kName, host->version);
    return false;
  }
  g_sensitivity = static_cast<float>(host->SettingFloat(kName, "Sensitivity"));
  g_invertY = host->SettingBool(kName, "InvertY");
  g_distance = static_cast<float>(host->SettingFloat(kName, "Distance"));
  host->Log("%s: sensitivity %.2f, starting distance %.0f", kName, g_sensitivity, g_distance);
  return ro::HookVirtual<&CGameActor::ProcessState>(host, &ActorHook::ProcessStateDetour, g_processState, kName) &&
         ro::Hook(host, &CGameMode::ProcessInput, &GameModeHook::ProcessInputDetour, g_processInput, kName) &&
         ro::Hook(host, &CGameMode::ProcessRightButtonDrag, &GameModeHook::ProcessRightButtonDragDetour, g_processRightButtonDrag, kName) &&
         ro::Hook(host, &CGameMode::ProcessMouseWheel, &GameModeHook::ProcessMouseWheelDetour, g_processMouseWheel, kName) &&
         ro::Hook(host, &CGameMode::InitializeCamera, &GameModeHook::InitializeCameraDetour, g_initializeCamera, kName);
}
