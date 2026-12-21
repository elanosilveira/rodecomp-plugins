// Gather terrain and sprites through GraphicsCore' world callbacks. InstallShadows hooks
// Lightmap, DrawQuad and both DrawShadow paths only when replacing the game's shadows.
// Contact tightens the receiver comparison without changing sprite cards or requiring more samples.
#include "RoPlugin.h"
#include "GraphicsCoreApi.h"
#include "Shadows.h"
#include "ShadowEffect.h"
#include "../../System/GameControl/GameControlApi.h"
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>

namespace enhanced {
  const RoHostApi* g_host;
  float g_opacity, g_softness, g_contact;
  bool g_verify;
  float g_radius = 0.75f;
  namespace {
    float initialOpacity, initialSoftness, initialRadius, initialContact;
    bool initialVerify;
    const char* qualityName;
    using gamecontrol::ControlKind;
    const gamecontrol::PanelControl controls[] = {
      {L"Opacity (%)",ControlKind::Range,nullptr,0,100,
       [](CGameMode&){return int(std::round(g_opacity*100));},[](CGameMode&,int v){g_opacity=v/100.f;}},
      {L"Softness (%)",ControlKind::Range,nullptr,0,200,
       [](CGameMode&){return int(std::round(g_softness*100));},[](CGameMode&,int v){g_softness=v/100.f;}},
      {L"Shadow contact (%)",ControlKind::Range,nullptr,0,100,
       [](CGameMode&){return int(std::round(g_contact*100));},[](CGameMode&,int v){g_contact=v/100.f;}},
      {L"Normal radius (% of cell)",ControlKind::Range,nullptr,0,150,
       [](CGameMode&){return int(std::round(g_radius*100));},[](CGameMode&,int v){g_radius=v/100.f;}},
      {L"Verify sprite shadows (slow)",ControlKind::Toggle,nullptr,0,1,
       [](CGameMode&){return int(g_verify);},[](CGameMode&,int v){g_verify=v!=0;}},
      {L"Restore saved values",ControlKind::Action,nullptr,0,0,nullptr,[](CGameMode&,int){
        g_opacity=initialOpacity;g_softness=initialSoftness;g_radius=initialRadius;g_verify=initialVerify;
        g_contact=initialContact;
      }},
    };
    const gamecontrol::ExtensionPanel panel={L"Shadows",L"Changes fade in; Save keeps them. Zero opacity hides dynamic shadows.",controls,unsigned(std::size(controls)),
      [](CGameMode&,wchar_t* text,unsigned size){
        swprintf_s(text,size,L"Quality: %hs (startup)   |   Radius requires SmoothTerrain",qualityName);
      }};
  }
}

RO_PLUGIN_EXPORT const gamecontrol::ExtensionPanel* GameControl_GetPanelV1() {
  return enhanced::initialOpacity>0 ? &enhanced::panel : nullptr;
}

// Verify is a diagnostic: it is never saved.
RO_PLUGIN_EXPORT const char* GameControl_PanelSettingsV1(bool written) {
  using namespace enhanced;
  static char text[128];
  if (written) {
    initialOpacity = g_opacity, initialSoftness = g_softness, initialRadius = g_radius;
    initialContact = g_contact;
    return text;
  }
  std::snprintf(text, sizeof(text), "{\"Shadows\":%.2f,\"ShadowSoftness\":%.2f,\"NormalRadius\":%.2f,\"Contact\":%.2f}",
                std::max(g_opacity, 0.01f), g_softness, g_radius, g_contact);
  return text;
}

RO_PLUGIN_EXPORT bool RoPlugin_Init(const RoHostApi* host) {
  using namespace enhanced;
  if (host->version < 6) return false;
  g_host = host;
  g_opacity = static_cast<float>(host->SettingFloat(kName, "Shadows"));
  if (g_opacity == 0.0f) {
    host->Log("%s: shadows off, keeping the game's shadows", kName);
    return true;
  }
  g_softness = static_cast<float>(host->SettingFloat(kName, "ShadowSoftness"));
  g_radius = static_cast<float>(host->SettingFloat(kName, "NormalRadius"));
  initialRadius = g_radius;
  initialContact = g_contact = static_cast<float>(host->SettingFloat(kName, "Contact"));
  g_verify = host->SettingBool(kName, "Verify");
  const char* quality = host->SettingString(kName, "ShadowQuality");
  initialOpacity=g_opacity; initialSoftness=g_softness; initialVerify=g_verify; qualityName=quality;
  SetShadowQuality(std::strcmp(quality, "Low") == 0 ? 2 : std::strcmp(quality, "Medium") == 0 ? 1 : 0);
  host->Log("%s: opacity %.2f, softness %.2f, quality %s%s", kName, g_opacity, g_softness, quality, g_verify ? ", verifying sprite cards" : "");
  return InstallShadows(host) && GraphicsCore_RegisterShadows({BeginShadowFrame, OnShadowSubmit, FinishShadowFrame, ForgetShadowWorld});
}
