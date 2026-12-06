#ifndef RAGEXE_PLUGIN_ENHANCEDGRAPHICS_CAMERAPROJECTION_H
#define RAGEXE_PLUGIN_ENHANCEDGRAPHICS_CAMERAPROJECTION_H

#include <cmath>

namespace enhanced {
  // Homography from (world x, world z, 1) to (screen x * depth, screen y * depth, depth).
  struct PlaneProjection {
    double m[3][3];

    static PlaneProjection FromView(const float (&v)[12], double y, double sx, double sy, double cx, double cy) {
      PlaneProjection h;
      for (int j = 0; j < 3; ++j) {
        double x = j == 0 ? v[0] : j == 1 ? v[6] : y * v[3] + v[9];
        double hgt = j == 0 ? v[1] : j == 1 ? v[7] : y * v[4] + v[10];
        double depth = j == 0 ? v[2] : j == 1 ? v[8] : y * v[5] + v[11];
        h.m[0][j] = sx * x + cx * depth;
        h.m[1][j] = sy * hgt + cy * depth;
        h.m[2][j] = depth;
      }
      return h;
    }

    bool Invert(PlaneProjection& out) const {
      for (int i = 0; i < 3; ++i) {
        const int a = (i + 1) % 3, b = (i + 2) % 3;
        for (int j = 0; j < 3; ++j) {
          const int c = (j + 1) % 3, d = (j + 2) % 3;
          out.m[j][i] = m[a][c] * m[b][d] - m[a][d] * m[b][c];
        }
      }
      const double det = m[0][0]*out.m[0][0] + m[0][1]*out.m[1][0] + m[0][2]*out.m[2][0];
      if (std::abs(det) < 1e-8) return false; // camera eye is on the reference plane
      for (auto& row : out.m) for (double& value : row) value /= det;
      return true;
    }
  };
}

#endif
