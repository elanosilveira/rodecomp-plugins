#include "PassConstants.h"

#include <algorithm>

namespace enhanced {
  void FillFinalConstants(Constants& constants, unsigned width, unsigned height, const PostFrame& post) {
    const Settings& s = post.settings;
    const FrameState& view = post.view;
    FillPassConstants(constants, width, height, 0.0f, 0.0f);
    // Sharpening is tuned for 720 lines: higher resolutions have finer detail per pixel and get proportionally less,
    // so the same setting looks the same at any size.
    constants.k[1][0] = s.sharpen * std::clamp(720.0f / static_cast<float>(height), 0.5f, 1.5f);
    constants.k[1][1] = s.diffusion;
    constants.k[1][3] = s.vignette;
    constants.k[2][0] = view.gray;
    constants.k[2][1] = post.seconds;
    constants.k[2][2] = s.tiltShift;
    constants.k[2][3] = view.focusDepth;
    std::copy_n(view.focusAlong, 4, constants.k[10]);
    constants.k[4][3] = view.groundDepth[0];
    constants.k[5][3] = view.groundDepth[1];
    constants.k[6][3] = view.groundDepth[2];
    std::copy_n(view.focus, 3, constants.k[9]);
    const float night = post.skyNight;
    constants.k[7][2] = s.gradeMix.active ? 1.f-s.visibleNightFade*night : 0.f;
    constants.k[7][3] = s.weatherMix.active ? 1.0f : 0.0f;
    const DayLook& day = post.skyLook;
    if (post.skyActive) {
      // The authored gains are display-space ratios. Square them for the shader's gamma-2 working space.
      for (int i = 0; i < 3; ++i) {
        const float gain = day.light[i] * day.scale[i];
        constants.k[11][i] = gain * gain;
        constants.k[12][i] = (day.splitShadows[i] - 0.5f) * day.split;
        constants.k[13][i] = (day.splitHighlights[i] - 0.5f) * day.split;
      }
      constants.k[11][3] = day.saturation;
      constants.k[12][3] = day.contrast;
      constants.k[13][3] = day.gamma;
      constants.k[1][2] = night;
    }
    float fog = 0.0f;
    float fogColor[3] = {0.0f, 0.0f, 0.0f};
    if (post.skyActive && day.rays > 0.0f) {
      constants.k[8][0] = day.raysX;
      constants.k[8][1] = 0.08f;
      constants.k[8][2] = day.rays;
    }
    const float skyRay = constants.k[8][2], skyX = constants.k[8][0];
    float coverage=0, shafts=0, shaftX=0;
    for(int i=1;i<=int(Weather::Moonlight);++i) {
      const float weight=s.weatherMix.weight[i];
      if(!weight) continue;
      const auto mode=Weather(i);
      switch (mode) {
      case Weather::Sunrise:
      case Weather::Sunset: {
        const bool dawn = mode == Weather::Sunrise;
        fogColor[0] = 1.0f, fogColor[1] = dawn ? 0.80f : 0.62f, fogColor[2] = dawn ? 0.65f : 0.41f;
        fog = 0.11f;
        shaftX += weight*(dawn ? 0.16f : 0.84f);
        shafts += weight;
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
      if(mode==Weather::Sunny) continue;
      coverage+=weight;
      for(int j=0;j<3;++j) constants.k[3][j]+=weight*fogColor[j];
      constants.k[3][3]+=weight*fog;
    }
    if(post.skyActive) {
      for(int j=0;j<3;++j) constants.k[3][j]+=(1-coverage)*day.veilColor[j];
      constants.k[3][3]+=(1-coverage)*day.veil;
    } else if(coverage>0) {
      for(int j=0;j<3;++j) constants.k[3][j]/=coverage;
    }
    if(shafts>0) {
      const float base=(1-shafts)*skyRay;
      constants.k[8][0]=(base*skyX+shaftX)/(base+shafts);
      constants.k[8][1]=0.08f;
      constants.k[8][2]=base+shafts;
    }
  }

  void FillPassConstants(Constants& constants, unsigned width, unsigned height, float stepU, float stepV) {
    // Bloom only samples its source(s); sky, grade and focus belong to the final pass.
    constants = {};
    constants.k[0][0] = 1.0f / static_cast<float>(width);
    constants.k[0][1] = 1.0f / static_cast<float>(height);
    constants.k[0][2] = static_cast<float>(width);
    constants.k[0][3] = static_cast<float>(height);
    constants.k[4][0] = stepU;
    constants.k[4][1] = stepV;
  }
}
