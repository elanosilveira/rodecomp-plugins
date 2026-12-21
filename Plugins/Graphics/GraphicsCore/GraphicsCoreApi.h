#pragma once

#ifdef GRAPHICSCORE_EXPORTS
#define GRAPHICSCORE_API __declspec(dllexport)
#else
#define GRAPHICSCORE_API __declspec(dllimport)
#endif

#include "ShadowApi.h"
#include "SkyApi.h"
#include "WindowApi.h"

class CRenderer;

namespace enhanced {
  enum class Grade { Off, Cinematic, Vivid, Warm, Cold, Noir, Vintage };
  enum class Weather { Off, Sunny, Sunrise, Sunset, Overcast, Fog, Rain, Snow, Night, Moonlight };
  enum class Gray { Off, Always, WhenDead };

  enum class Kind { Amount, Choice, Toggle };
  struct SettingInfo {
    const char* key;            // [settings.<key>] in plugin.toml
    const char* label;          // in the panel
    Kind kind;
    float max;                  // Amount: 0..max in `step`s
    float step;
    const char* const* names;   // Choice: the stored names
    int count;
  };

  // Register during RoPlugin_Init. Metadata and callback storage must live for the process.
  // The setter receives each initial value, then panel edits, indexed within this registration.
  extern "C" {
    GRAPHICSCORE_API bool GraphicsCore_RegisterSettings(const char* plugin, const SettingInfo* settings, int count,
                                                        void (*set)(int index, float value));
    GRAPHICSCORE_API bool GraphicsCore_InWorldRender();
    GRAPHICSCORE_API bool GraphicsCore_RegisterCleanup(void (*forget)());
    // (1.10.0) Adjust world sprite Z before shadow receivers read the submitted vertices.
    GRAPHICSCORE_API bool GraphicsCore_RegisterSpriteDepth(void (*submit)(CRenderer&, RenderCommand*, int));
    // (1.11.0) World contact for this submission only, before shadow capture.
    GRAPHICSCORE_API void GraphicsCore_SetSpriteContact(float x, float y, float z);
    GRAPHICSCORE_API bool GraphicsCore_GetSpriteContact(float xyz[3]);
    GRAPHICSCORE_API bool GraphicsCore_RegisterWater(void (*submit)(CRenderer&, RenderCommand*, int));
    GRAPHICSCORE_API bool GraphicsCore_RegisterWeather(void (*draw)(const CView&));
    GRAPHICSCORE_API Weather GraphicsCore_Weather();
    GRAPHICSCORE_API float GraphicsCore_WeatherStrength();
    GRAPHICSCORE_API void GraphicsCore_SetWeather(Weather mode, float strength);
    GRAPHICSCORE_API const DayLook& GraphicsCore_SkyLook();
    // (1.3.0) Day (0) to night (1) for the current world frame. Zero without an active sky provider.
    GRAPHICSCORE_API float GraphicsCore_SkyNight();
    GRAPHICSCORE_API void GraphicsCore_SunTowards(float towards[3], float maxY);
    GRAPHICSCORE_API bool GraphicsCore_RegisterGray(float (*measure)(const CView&, bool continuous, double dt));
  }
}

#include "PostApi.h"
