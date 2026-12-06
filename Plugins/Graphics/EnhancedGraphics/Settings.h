// The player's settings: read from plugins\EnhancedGraphics.toml in RoPlugin_Init, then changed live by the in-game
// panel (Panel.h), which writes them back to that file. Every module reads g_settings each frame.
#ifndef RAGEXE_PLUGIN_ENHANCEDGRAPHICS_SETTINGS_H
#define RAGEXE_PLUGIN_ENHANCEDGRAPHICS_SETTINGS_H

struct RoHostApi;

namespace enhanced {
  constexpr const char* kName = "EnhancedGraphics";

  enum class Grade { Off, Cinematic, Vivid, Warm, Cold, Noir, Vintage };
  enum class Weather { Off, Sunny, Sunrise, Sunset, Overcast, Fog, Rain, Snow, Night, Moonlight };
  enum class Gray { Off, Always, WhenDead };

  struct Settings {
    // Post-processing.
    float sharpen = 0.0f;
    float diffusion = 0.0f;
    float vignette = 0.0f;
    float tiltShift = 0.0f;
    Grade grade = Grade::Off;
    float gradeStrength = 1.0f;
    Weather weather = Weather::Off;
    float weatherStrength = 1.0f;
    Gray gray = Gray::Off;
    // World.
    float shadows = 0.0f;         // opacity of the real-time shadows; 0 keeps the game's picture
    float shadowSoftness = 1.0f;  // penumbra scale
    float water = 0.0f;
    bool smoothAnimations = false;
    bool smoothSprites = false;

    bool PostProcessing() const;
    // The bloom passes are needed: light diffusion, or the light shafts of a weather with a low sun.
    bool Bloom() const;
  };

  // The settings as a list, in plugin.toml order: what the panel shows and the settings file stores.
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
  constexpr int kSettingCount = 14;
  extern const SettingInfo kSettingInfo[kSettingCount];
  // An Amount's value, a Choice's index, or a Toggle's 0 / 1.
  float GetSetting(const Settings& settings, int index);
  void SetSetting(Settings& settings, int index, float value);

  extern Settings g_settings;
  extern const RoHostApi* g_host;
  // Grows each time g_settings changes after start: resources built from the settings (the colour transforms, the
  // bloom targets) are rebuilt when they were built for another revision.
  extern unsigned g_settingsRevision;

  void ReadSettings(const RoHostApi* host);
  // One line describing what is on, for RoPluginHost.log.
  void LogSettings();

  // SettingsFile.cpp: plugins\EnhancedGraphics.toml, next to this DLL.
  // Fills `settings` with each setting's `default`; false when the file cannot be read.
  bool DefaultSettings(Settings& settings);
  // Stores g_settings as the file's `value` lines, as the plugin manager does; false when it cannot be written.
  bool SaveSettings();
}

#endif
