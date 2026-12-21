// Grade builds the colour lookup table. GraphicsCore applies it with sharpening, bloom,
// vignette and depth-based tilt-shift to the world before the interface is drawn.
// GameControl previews every setting live (page Graphics/Post-processing); Save writes them.
#include "GraphicsCoreApi.h"
#include "LutMath.h"
#include "RoPlugin.h"
#include "../../System/GameControl/GameControlApi.h"

#include <cstdio>
#include <cwchar>
#include <iterator>

namespace enhanced {
  namespace {
    using namespace lut;

    constexpr const char* kName = "PostProcessing";
    constexpr const char* kGrades[] = {"Off", "Cinematic", "Vivid", "Warm", "Cold", "Noir", "Vintage"};
    constexpr SettingInfo kSettings[] = {
      {"Sharpen", "Sharpening", Kind::Amount, 1.0f, 0.05f, nullptr, 0},
      {"LightDiffusion", "Light diffusion", Kind::Amount, 1.0f, 0.05f, nullptr, 0},
      {"Vignette", "Vignette", Kind::Amount, 1.0f, 0.05f, nullptr, 0},
      {"TiltShift", "Tilt-shift", Kind::Amount, 1.0f, 0.05f, nullptr, 0},
      {"Grade", "Colour grade", Kind::Choice, 0, 0, kGrades, std::size(kGrades)},
      {"GradeStrength", "Colour grade strength", Kind::Amount, 1.0f, 0.05f, nullptr, 0},
    };
    PostControls g_post;
    // Panel values in percent / grade index, mirrored into g_post through SetPost.
    int g_values[6];
    int g_startup[6];

    void SetPost(int index, float value) {
      g_values[index] = index == 4 ? static_cast<int>(value) : static_cast<int>(value * 100.f + 0.5f);
      switch (index) {
        case 0: g_post.sharpen = value; break;
        case 1: g_post.diffusion = value; break;
        case 2: g_post.vignette = value; break;
        case 3: g_post.tiltShift = value; break;
        case 4:
          g_post.grade = static_cast<Grade>(static_cast<int>(value));
          g_post.gradeNightFade = g_post.grade == Grade::Cinematic ? 0.75f : 0.0f;
          break;
        case 5: g_post.gradeStrength = value; break;
      }
      GraphicsCore_SetPost(g_post);
    }

    Color GradeLook(Color c, Grade grade) {
      switch (grade) {
        case Grade::Cinematic: {
          // Keep ink outlines black and bright spell cores white. Tint the two shoulders
          // of the curve instead of adding a cast to the entire luminance range.
          const float y = Luma(c);
          const float weight = 4.0f * y * (1.0f - y);
          const float warm = Curve(y, 1.0f);
          const Color tone = Mix({-0.058f, 0.012f, 0.051f}, {0.062f, 0.017f, -0.058f}, warm);
          c = Saturation(Contrast(c, 0.22f), 1.0f + 0.045f * weight);
          return {c.r + weight * tone.r, c.g + weight * tone.g, c.b + weight * tone.b};
        }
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

    void BuildGrade(Grade grade, float strength, std::uint32_t* texels) {
      Fill(texels, strength, [grade](Color c) { return GradeLook(c, grade); });
    }

    void Apply(int index, int v) { SetPost(index, index == 4 ? static_cast<float>(v) : v / 100.f); }
    using gamecontrol::ControlKind;
    constexpr const wchar_t* kGradeLabels[] = {L"Off", L"Cinematic", L"Vivid", L"Warm", L"Cold", L"Noir", L"Vintage"};
    const gamecontrol::PanelControl controls[] = {
      {L"Sharpening (%)", ControlKind::Range, nullptr, 0, 100,
       [](CGameMode&) { return g_values[0]; }, [](CGameMode&, int v) { Apply(0, v); }},
      {L"Light diffusion (%)", ControlKind::Range, nullptr, 0, 100,
       [](CGameMode&) { return g_values[1]; }, [](CGameMode&, int v) { Apply(1, v); }},
      {L"Vignette (%)", ControlKind::Range, nullptr, 0, 100,
       [](CGameMode&) { return g_values[2]; }, [](CGameMode&, int v) { Apply(2, v); }},
      {L"Tilt-shift (%)", ControlKind::Range, nullptr, 0, 100,
       [](CGameMode&) { return g_values[3]; }, [](CGameMode&, int v) { Apply(3, v); }},
      {L"Colour grade", ControlKind::Choice, kGradeLabels, 0, 6,
       [](CGameMode&) { return g_values[4]; }, [](CGameMode&, int v) { Apply(4, v); }},
      {L"Colour grade strength (%)", ControlKind::Range, nullptr, 0, 100,
       [](CGameMode&) { return g_values[5]; }, [](CGameMode&, int v) { Apply(5, v); }},
      {L"Restore saved values", ControlKind::Action, nullptr, 0, 0, nullptr,
       [](CGameMode&, int) { for (int i = 0; i < 6; ++i) Apply(i, g_startup[i]); }},
    };
    const gamecontrol::ExtensionPanel panel{L"Post-processing",
      L"Live preview of the picture adjustments. Save keeps them.", controls, unsigned(std::size(controls)),
      [](CGameMode&, wchar_t* text, unsigned size) {
        swprintf_s(text, size, L"%s grade, sharpen %d%%, diffusion %d%%, vignette %d%%", kGradeLabels[g_values[4]],
                   g_values[0], g_values[1], g_values[2]);
      }};
  }
}

RO_PLUGIN_EXPORT const wchar_t* GameControl_PageV1() { return L"Graphics"; }

RO_PLUGIN_EXPORT const gamecontrol::ExtensionPanel* GameControl_GetPanelV1() { return &enhanced::panel; }

RO_PLUGIN_EXPORT const char* GameControl_PanelSettingsV1(bool written) {
  using namespace enhanced;
  static char text[256];
  if (written) {
    std::copy_n(g_values, 6, g_startup);
    return text;
  }
  std::snprintf(text, sizeof(text),
                "{\"Sharpen\":%.2f,\"LightDiffusion\":%.2f,\"Vignette\":%.2f,\"TiltShift\":%.2f,\"Grade\":\"%s\",\"GradeStrength\":%.2f}",
                g_values[0] / 100.0, g_values[1] / 100.0, g_values[2] / 100.0, g_values[3] / 100.0, kGrades[g_values[4]],
                g_values[5] / 100.0);
  return text;
}

RO_PLUGIN_EXPORT bool RoPlugin_Init(const RoHostApi*) {
  using namespace enhanced;
  const bool ok = GraphicsCore_RegisterPost(BuildGrade) && GraphicsCore_RegisterSettings(kName, kSettings, std::size(kSettings), SetPost);
  std::copy_n(g_values, 6, g_startup);
  return ok;
}
