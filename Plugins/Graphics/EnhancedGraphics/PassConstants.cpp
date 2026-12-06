#include "PassConstants.h"

#include "FrameState.h"
#include "Settings.h"

#include <windows.h>

#include <algorithm>

namespace enhanced {
  void FillFinalConstants(Constants& constants, unsigned width, unsigned height) {
    const Settings& s = g_settings;
    constants = {};
    constants.k[0][0] = 1.0f / static_cast<float>(width);
    constants.k[0][1] = 1.0f / static_cast<float>(height);
    constants.k[0][2] = static_cast<float>(width);
    constants.k[0][3] = static_cast<float>(height);
    // Sharpening is tuned for 720 lines: higher resolutions have finer detail per pixel and get proportionally less,
    // so the same setting looks the same at any size.
    constants.k[1][0] = s.sharpen * std::clamp(720.0f / static_cast<float>(height), 0.5f, 1.5f);
    constants.k[1][1] = s.diffusion;
    constants.k[1][3] = s.vignette;
    constants.k[2][0] = g_frame.gray;
    constants.k[2][2] = s.tiltShift;
    constants.k[2][3] = g_frame.focusDepth;
    std::copy_n(g_frame.focusAlong, 4, constants.k[10]);
    static const ULONGLONG start = GetTickCount64();
    constants.k[2][1] = static_cast<float>(GetTickCount64() - start) * 0.001f;
    constants.k[4][3] = g_frame.groundDepth[0];
    constants.k[5][3] = g_frame.groundDepth[1];
    constants.k[6][3] = g_frame.groundDepth[2];
    std::copy_n(g_frame.focus, 3, constants.k[9]);
    float fog = 0.0f;
    float fogColor[3] = {0.0f, 0.0f, 0.0f};
    switch (s.weather) {
      case Weather::Sunrise:
      case Weather::Sunset: {
        const bool dawn = s.weather == Weather::Sunrise;
        fogColor[0] = 1.0f, fogColor[1] = dawn ? 0.80f : 0.62f, fogColor[2] = dawn ? 0.65f : 0.41f;
        fog = 0.11f;
        constants.k[8][0] = dawn ? 0.16f : 0.84f;
        constants.k[8][1] = 0.08f;
        constants.k[8][2] = s.weatherStrength;
        break;
      }
      case Weather::Snow:
        fog = 0.30f;
        fogColor[0] = 0.78f, fogColor[1] = 0.85f, fogColor[2] = 0.94f;
        break;
      case Weather::Fog:
        fog = 0.55f;
        fogColor[0] = 0.78f, fogColor[1] = 0.8f, fogColor[2] = 0.82f;
        break;
      case Weather::Overcast:
        fog = 0.2f;
        fogColor[0] = 0.7f, fogColor[1] = 0.72f, fogColor[2] = 0.75f;
        break;
      case Weather::Rain:
        fog = 0.25f;
        fogColor[0] = 0.55f, fogColor[1] = 0.6f, fogColor[2] = 0.66f;
        break;
      case Weather::Night:
      case Weather::Moonlight:
        fog = 0.2f;
        fogColor[0] = 0.05f, fogColor[1] = 0.07f, fogColor[2] = 0.14f;
        break;
      default:
        break;
    }
    constants.k[3][0] = fogColor[0];
    constants.k[3][1] = fogColor[1];
    constants.k[3][2] = fogColor[2];
    constants.k[3][3] = fog * s.weatherStrength;
  }

  void FillPassConstants(Constants& constants, unsigned width, unsigned height, float stepU, float stepV) {
    FillFinalConstants(constants, width, height);
    constants.k[4][0] = stepU;
    constants.k[4][1] = stepV;
  }
}
