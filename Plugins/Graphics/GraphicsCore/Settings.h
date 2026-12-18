#pragma once

#include "GraphicsCoreApi.h"

struct RoHostApi;

namespace enhanced {
  constexpr const char* kName = "GraphicsCore";
  extern const RoHostApi* g_host;

  // Each edit starts from the weights already visible, including interrupted fades.
  template<class Mode, int Count>
  struct Mix {
    float weight[Count]{};
    float from[Count]{};
    Mode target{};
    float strength=-1;
    unsigned long long start=0;
    bool active=false;
    float progress=-1;
    unsigned generation=0;
    bool Step(Mode mode, float amount, unsigned long long now) {
      if(target!=mode || strength!=amount) {
        start=strength<0?0:now;
        ++generation;
        for(int i=0;i<Count;++i) from[i]=weight[i];
        target=mode;
        strength=amount;
      } else if(!start) return false;
      const float t=start && now-start<650?float(now-start)/650.f:1.f;
      if(t==1) start=0;
      const float u=t*t*(3-2*t);
      if(progress==u && u!=0) return false;
      progress=u;
      active=false;
      for(int i=1;i<Count;++i) {
        weight[i]=(1-u)*from[i]+(int(mode)==i?amount*u:0.f);
        active|=weight[i]>0;
      }
      return true;
    }
  };
  // Shared compositor inputs. Until a provider registers, all adjustments are neutral.
  struct Settings : PostControls {
    Weather weather = Weather::Off;
    float weatherStrength = 0;
    Mix<Weather,int(Weather::Moonlight)+1> weatherMix;
    Mix<Grade,int(Grade::Vintage)+1> gradeMix;
    float previousNightFade=0, visibleNightFade=0;
    bool PostProcessing() const;
    bool Bloom(bool skyRays) const;
  };
  // Main-thread controls and change counter. Draw callbacks use copies published for their frame.
  extern Settings g_settings;
  extern unsigned g_settingsRevision;
  bool HasGrayProvider();
  float MeasureGray(const CView& view, bool continuous, double dt);

  constexpr int kMaxSettings = 32;
  extern float g_savedSettings[kMaxSettings];
  extern int kSettingCount;
  extern SettingInfo kSettingInfo[kMaxSettings];
  extern const char* g_settingPlugins[kMaxSettings];
  float GetSetting(int index);
  float PersistentSetting(int index);
  void SetSetting(int index, float value);
  bool DefaultSettings();
  bool SaveSettings();
}
