#pragma once
#include <cstdint>

class C3dActor;
class CGameMode;

namespace modeldebug {
  using MeshLine = void (*)(float ax, float ay, float bx, float by, float width, std::uint32_t color);
  using MeshRect = void (*)(float x, float y, float width, float height, std::uint32_t color);

  // Append to the inspector's screen-space gizmo batch on the game thread.
  void DrawMeshOverlay(CGameMode& game, C3dActor& actor, bool vertices, bool faces, MeshLine line, MeshRect rect);
}
