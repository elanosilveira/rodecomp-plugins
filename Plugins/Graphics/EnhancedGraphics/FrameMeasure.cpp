// MeasureFrame: the camera of this frame against the last one, the ground plane, the player and the grey amount.
#include "FrameState.h"

#include "CameraProjection.h"
#include "Settings.h"

#include "Client/Mode/CGameMode.h"
#include "Client/Mode/ModeMgr.h"
#include "Contents/Actors/Pc.h"
#include "Contents/Camera/Camera.h"
#include "Contents/World/World.h"
#include "Render/Projection/RenderProjection.h"
#include "Render/Renderer.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstring>

namespace enhanced {
  namespace {
    // The previous frame's camera, to tell motion from a cut.
    struct LastView {
      unsigned frame;
      int width, height;
      char mapName[16];
      vector3d target;
      double seconds;
      bool valid;
    };
    LastView g_last;

    void MeasureFocus(const CView& view, const float* matrix) {
      const RendererViewport& vp = g_renderer->viewport;
      const CPlayer* player = view.scene ? view.scene->player : nullptr;
      g_frame.focus[2] = 0.0f;
      const vector3d& focused = player ? player->placement.position : view.camera.target;
      g_frame.focusDepth = std::max(matrix[2] * focused.x + matrix[5] * focused.y + matrix[8] * focused.z + matrix[11], 1.0f);
      g_frame.depthDecode[0] = g_projectionDepthOffset;
      g_frame.depthDecode[1] = 1.0067114f * g_projectionDepthNumerator;
      // view = B p + t. The way the camera looks, laid on the ground, is the axis distances are measured along.
      std::fill_n(g_frame.focusAlong, 4, 0.0f);
      const float* m = matrix;
      const double b[3][3] = {{m[0], m[3], m[6]}, {m[1], m[4], m[7]}, {m[2], m[5], m[8]}};
      const double det = b[0][0] * (b[1][1] * b[2][2] - b[1][2] * b[2][1]) - b[0][1] * (b[1][0] * b[2][2] - b[1][2] * b[2][0]) +
                         b[0][2] * (b[1][0] * b[2][1] - b[1][1] * b[2][0]);
      const double sx = vp.scaleX * g_projectionDepthNumerator, sy = vp.scaleY * g_projectionDepthNumerator;
      if (std::fabs(det) > 1e-12 && std::fabs(sx) > 1e-9 && std::fabs(sy) > 1e-9) {
        double inverse[3][3];
        for (int i = 0; i < 3; ++i) {
          for (int j = 0; j < 3; ++j) {
            const int r0 = (j + 1) % 3, r1 = (j + 2) % 3, c0 = (i + 1) % 3, c1 = (i + 2) % 3;
            inverse[i][j] = (b[r0][c0] * b[r1][c1] - b[r0][c1] * b[r1][c0]) / det;
          }
        }
        const double length = std::sqrt(inverse[0][2] * inverse[0][2] + inverse[2][2] * inverse[2][2]);
        if (length > 1e-3) {
          const double gx = inverse[0][2] / length, gz = inverse[2][2] / length;
          // The distance of a view-space point: a . view + c; then view = depth * ((x - cx) / sx, (y - cy) / sy, 1).
          const double a[3] = {gx * inverse[0][0] + gz * inverse[2][0], gx * inverse[0][1] + gz * inverse[2][1], gx * inverse[0][2] + gz * inverse[2][2]};
          g_frame.focusAlong[0] = static_cast<float>(a[0] * vp.width / sx);
          g_frame.focusAlong[1] = static_cast<float>(a[1] * vp.height / sy);
          g_frame.focusAlong[2] = static_cast<float>(a[2] - a[0] * vp.centerX / sx - a[1] * vp.centerY / sy);
          g_frame.focusAlong[3] = static_cast<float>(-(a[0] * m[9] + a[1] * m[10] + a[2] * m[11]) - (gx * focused.x + gz * focused.z));
        }
      }
      if (!player || vp.height <= 0) return;
      // Feet and a point a character height above them (world y grows downwards).
      vector3d feet = player->placement.position, head = feet;
      head.y -= 70.0f;
      float fx, fy, hx, hy, rhw;
      g_renderer->ProjectViewport(&feet.x, matrix, &fx, &fy, &rhw);
      g_renderer->ProjectViewport(&head.x, matrix, &hx, &hy, &rhw);
      const float tall = std::fabs(fy - hy);
      if (tall <= 1.0f) return;
      g_frame.focus[0] = (fx + hx) * 0.5f / vp.width;
      g_frame.focus[1] = (fy + hy) * 0.5f / vp.height;
      g_frame.focus[2] = std::max(tall * 0.8f, 24.0f) / vp.height;  // half the body height plus margin
    }

    void MeasureGray(const CView& view, bool continuous, double dt) {
      const CPlayer* player = view.scene ? view.scene->player : nullptr;
      const Gray mode = g_settings.gray;
      const float target = mode == Gray::Always || (mode == Gray::WhenDead && player && player->render.state == ST_DEAD) ? 1.0f : 0.0f;
      g_frame.gray = continuous ? static_cast<float>(target + (g_frame.gray - target) * std::exp(-6.0 * dt)) : target;
    }
  }

  void MeasureFrame(const CView& view) {
    const double seconds = std::chrono::duration<double>(std::chrono::steady_clock::now().time_since_epoch()).count();
    const double dt = seconds - g_last.seconds;
    const RendererViewport& vp = g_renderer->viewport;
    const vector3d& target = view.camera.target;
    const CGameMode* mode = g_modeMgr.GetGameMode();
    const float (&matrix)[12] = view.frame.view.values;
    const double sx = vp.scaleX * g_projectionDepthNumerator, sy = vp.scaleY * g_projectionDepthNumerator;

    // The ground plane through the camera target, in this frame's camera.
    PlaneProjection inverse;
    const bool plane = PlaneProjection::FromView(matrix, target.y, sx, sy, vp.centerX, vp.centerY).Invert(inverse);
    if (plane) {
      g_frame.groundDepth[0] = static_cast<float>(inverse.m[2][0] * vp.width);
      g_frame.groundDepth[1] = static_cast<float>(inverse.m[2][1] * vp.height);
      g_frame.groundDepth[2] = static_cast<float>(inverse.m[2][2]);
    } else {
      g_frame.groundDepth[0] = g_frame.groundDepth[1] = 0.0f;
      g_frame.groundDepth[2] = 1.0f / std::max(view.camera.distance, 1.0f);
    }

    // Map load, teleport, resize, a skipped or paused view: cuts, not motion.
    const float dx = g_last.target.x - target.x, dy = g_last.target.y - target.y, dz = g_last.target.z - target.z;
    const bool continuous = plane && g_last.valid && g_last.frame + 1 == g_renderer->frame && dt > 0.0 && dt < 0.2 && g_last.width == vp.width &&
                            g_last.height == vp.height && dx * dx + dy * dy + dz * dz < 100.0f * 100.0f && mode &&
                            std::memcmp(g_last.mapName, mode->mapName, sizeof(g_last.mapName)) == 0;
    MeasureFocus(view, matrix);
    MeasureGray(view, continuous, dt);

    g_last.valid = mode && plane;
    g_last.seconds = seconds;
    g_last.frame = g_renderer->frame;
    g_last.width = vp.width;
    g_last.height = vp.height;
    g_last.target = target;
    if (mode) std::memcpy(g_last.mapName, mode->mapName, sizeof(g_last.mapName));
  }
}
