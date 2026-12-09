#include "ColorLut.h"

#include "Settings.h"

#include <algorithm>
#include <cmath>

namespace enhanced {
  namespace {
    struct Color {
      float r, g, b;
    };

    float Luma(const Color& c) {
      return c.r * 0.2126f + c.g * 0.7152f + c.b * 0.0722f;
    }

    Color Mix(const Color& a, const Color& b, float t) {
      return {a.r + (b.r - a.r) * t, a.g + (b.g - a.g) * t, a.b + (b.b - a.b) * t};
    }

    Color Saturation(const Color& c, float amount) {
      const float y = Luma(c);
      return {y + (c.r - y) * amount, y + (c.g - y) * amount, y + (c.b - y) * amount};
    }

    // Contrast around mid grey with a smooth toe and shoulder, so neither end clips.
    float Curve(float x, float contrast) {
      x = std::clamp(x, 0.0f, 1.0f);
      const float s = x * x * (3.0f - 2.0f * x);
      return x + (s - x) * contrast;
    }

    Color Contrast(const Color& c, float contrast) {
      return {Curve(c.r, contrast), Curve(c.g, contrast), Curve(c.b, contrast)};
    }

    // Shadows towards one colour, highlights towards another (split toning), by luminance.
    Color SplitTone(const Color& c, const Color& shadows, const Color& highlights, float amount) {
      const float y = Luma(c);
      const float s = (1.0f - y) * amount;
      const float h = y * amount;
      return {c.r + (shadows.r - 0.5f) * s + (highlights.r - 0.5f) * h, c.g + (shadows.g - 0.5f) * s + (highlights.g - 0.5f) * h,
              c.b + (shadows.b - 0.5f) * s + (highlights.b - 0.5f) * h};
    }

    Color Scale(const Color& c, const Color& m) {
      return {c.r * m.r, c.g * m.g, c.b * m.b};
    }

    Color Lift(const Color& c, float black) {
      return {black + c.r * (1.0f - black), black + c.g * (1.0f - black), black + c.b * (1.0f - black)};
    }

    Color Gamma(const Color& c, float gamma) {
      return {std::pow(std::max(c.r, 0.0f), gamma), std::pow(std::max(c.g, 0.0f), gamma), std::pow(std::max(c.b, 0.0f), gamma)};
    }

    Color WeatherLook(Color c, Weather weather) {
      switch (weather) {
        case Weather::Sunny:
          c = Scale(c, {1.06f, 1.02f, 0.94f});
          c = Saturation(c, 1.15f);
          c = Contrast(c, 0.15f);
          return Gamma(c, 0.95f);
        case Weather::Sunrise:
          return Contrast(Gamma(SplitTone(c, {0.40f, 0.42f, 0.58f}, {0.74f, 0.58f, 0.46f}, 0.45f), 1.04f), 0.18f);
        case Weather::Sunset:
          return Contrast(SplitTone(c, {0.44f, 0.35f, 0.55f}, {0.86f, 0.53f, 0.31f}, 0.65f), 0.16f);
        case Weather::Snow:
          return Lift(Scale(Saturation(c, 0.77f), {0.91f, 0.98f, 1.06f}), 0.05f);
        case Weather::Overcast:
          c = Saturation(c, 0.7f);
          c = Scale(c, {0.94f, 0.96f, 1.0f});
          return Lift(Contrast(c, -0.1f), 0.04f);
        case Weather::Fog:
          c = Saturation(c, 0.6f);
          return Lift(Contrast(c, -0.25f), 0.12f);
        case Weather::Rain:
          c = Saturation(c, 0.65f);
          c = Scale(c, {0.82f, 0.88f, 0.95f});
          return Contrast(c, 0.1f);
        case Weather::Night:
          c = Saturation(c, 0.45f);
          c = Scale(c, {0.45f, 0.55f, 0.85f});
          return Gamma(c, 1.25f);
        case Weather::Moonlight:
          c = Saturation(c, 0.35f);
          c = Scale(c, {0.6f, 0.72f, 1.0f});
          c = Gamma(c, 1.12f);
          return Contrast(c, 0.12f);
        default:
          return c;
      }
    }

    Color GradeLook(Color c, Grade grade) {
      switch (grade) {
        case Grade::Cinematic:
          // Teal shadows, warm highlights, gentle S-curve.
          c = SplitTone(c, {0.38f, 0.52f, 0.58f}, {0.62f, 0.54f, 0.44f}, 0.35f);
          c = Contrast(c, 0.25f);
          return Saturation(c, 1.05f);
        case Grade::Vivid:
          c = Saturation(c, 1.35f);
          return Contrast(c, 0.2f);
        case Grade::Warm:
          c = Scale(c, {1.08f, 1.0f, 0.88f});
          return Contrast(c, 0.1f);
        case Grade::Cold:
          c = Scale(c, {0.9f, 0.98f, 1.1f});
          return Contrast(c, 0.1f);
        case Grade::Noir: {
          const float y = Curve(Luma(c), 0.5f);
          return {y, y, y};
        }
        case Grade::Vintage:
          c = Saturation(c, 0.7f);
          c = SplitTone(c, {0.45f, 0.5f, 0.55f}, {0.6f, 0.55f, 0.42f}, 0.4f);
          return Lift(Contrast(c, -0.05f), 0.05f);
        default:
          return c;
      }
    }
  }

  void BuildLut(Lut which, std::uint32_t* texels) {
    const float last = static_cast<float>(LutSize - 1);
    for (unsigned b = 0; b < LutSize; ++b) {
      for (unsigned g = 0; g < LutSize; ++g) {
        for (unsigned r = 0; r < LutSize; ++r) {
          const Color in{r / last, g / last, b / last};
          const Color out = which == Lut::Weather ? Mix(in, WeatherLook(in, g_settings.weather), g_settings.weatherStrength)
                                       : Mix(in, GradeLook(in, g_settings.grade), g_settings.gradeStrength);
          const auto byte = [](float v) { return static_cast<std::uint32_t>(std::clamp(v, 0.0f, 1.0f) * 255.0f + 0.5f); };
          texels[(b * LutSize + g) * LutSize + r] = 0xFF000000u | (byte(out.b) << 16) | (byte(out.g) << 8) | byte(out.r);
        }
      }
    }
  }
}
