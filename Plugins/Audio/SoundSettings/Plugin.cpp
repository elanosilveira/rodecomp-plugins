// Audio tweaks, each switch hooking only what it needs (no hook is shared between switches):
// - NoBgm: CSession::GetBgmFileName (map BGM: mp3NameTable.txt lookup, default bgm\01.mp3) returns an empty name, and
//   CSoundMgr::PlayStream replaces the literal bgm\01.mp3 (CLoginMode::Initialize) with an empty name, as the original
//   patch blanked those strings. Server-driven BGM (CGameMode::PlayBgm types 0/1, ReceiveNpcBgm) still plays.
//   Switched from the GameControl "Sound" panel in game, CSoundMgr::SetDefaultName is called again with the map's BGM
//   name (as CGameMode::Initialize does), stopping or restarting the map music; server-driven BGM is left playing.
// - Force44kHz: CSoundMgr::Initialize maps g_soundConfiguration.digitalRateType to 22050 / 11025 / 8000 Hz (no 44100
//   case) and passes it to mss32!AIL_open_digital_driver, its one call. That import is hooked and, while Initialize runs
//   (a flag set by its detour), opens the driver at 44100 Hz and stores 44100 in CSoundMgr::rate (WARP Enable44kHzAudio).
// - ContinueWithoutAudio: when CSoundMgr::Initialize fails (no usable output device, e.g. a sleeping HDMI monitor),
//   g_soundConfiguration.mode becomes 0, the game's own "no sound" mode, and Initialize runs again: in mode 0 it
//   returns true right away, so CSoundMgr::Create keeps g_soundMgr, WinMain does not show "Audio System Init Failed"
//   and quit, and every sound call checks the mode and does nothing. Shares the Initialize detour with Force44kHz.
// - AutoMute: SetApplicationActive (called by WindowProc on activation changes): after the original, pauses g_soundMgr's
//   music stream when the window becomes inactive and resumes it when it becomes active. Sound effects are muted too
//   (WARP AutoMute): sampleVolume / volume3D are saved and set to 0 on deactivation and put back on activation, unless
//   the player changed them meanwhile. Turned off from the panel while muted, the next activation still restores.
// NoBgm and AutoMute hooks are installed whenever the plugin is enabled (small detours, flag checked first) so the
// panel can switch them at runtime; the other settings only act at audio initialization or are not on the panel.
// - FirstFrameSounds: CRenderObject::PlayFrameSounds rewinds its last-sounded-frame cursor to 0 when the animation
//   changed and then plays frames 1..curMotion, skipping frame 0. WARP rewinds it to -1 instead; the detour plays the
//   frame-0 sound itself (same lookup and PlayWave call as the original) in exactly that case (animation changed and
//   curMotion >= 0) before running the original, which plays the rest as before.
#include "RoPlugin.h"

#include "Client/Application/ApplicationActivation.h"
#include "Client/Mode/CGameMode.h"
#include "Client/Mode/ModeMgr.h"
#include "Client/Session/Session.h"
#include "Contents/Actors/Pc.h"
#include "Contents/Actors/RenderObject.h"
#include "Contents/Sound/SoundConfiguration.h"
#include "Contents/Sound/SoundMgr.h"
#include "Contents/World/World.h"
#include "Resource/Sprites/ActionResource.h"
#include "../../System/GameControl/GameControlApi.h"

#include <cstdio>
#include <cstring>
#include <cwchar>
#include <iterator>
#include <string>

namespace {
  constexpr const char* kName = "SoundSettings";

  const char* (CSession::*g_getBgmFileName)(const char*);
  void (CSoundMgr::*g_playStream)(const char*, int, bool);
  bool (CSoundMgr::*g_initialize)();
  bool g_noBgm, g_savedNoBgm;
  bool g_autoMute, g_savedAutoMute;
  bool g_force44kHz;
  bool g_initializing;
  using OpenDigitalDriver = void*(__stdcall*)(unsigned int, int, int, unsigned int);
  OpenDigitalDriver g_openDigitalDriver;

  void* __stdcall OpenDigitalDriverDetour(unsigned int rate, int bits, int channels, unsigned int flags) {
    if (g_initializing) {
      rate = 44100;
    }
    return g_openDigitalDriver(rate, bits, channels, flags);
  }
  bool g_continueWithoutAudio;
  const RoHostApi* g_host;
  decltype(&SetApplicationActive) g_setApplicationActive;
  void (CRenderObject::*g_playFrameSounds)();

  struct SessionHook : CSession {
    const char* GetBgmFileNameDetour(const char* rswName) {
      return g_noBgm ? "" : (this->*g_getBgmFileName)(rswName);
    }
  };

  struct SoundMgrHook : CSoundMgr {
    void PlayStreamDetour(const char* name, int loopCount, bool fade) {
      if (g_noBgm && name != nullptr && std::strcmp(name, "bgm\\01.mp3") == 0) {
        name = "";
      }
      (this->*g_playStream)(name, loopCount, fade);
    }

    bool InitializeDetour() {
      g_initializing = g_force44kHz;
      bool result = (this->*g_initialize)();
      g_initializing = false;
      if (result && g_force44kHz && this->driver != nullptr) {
        this->rate = 44100;
      }
      if (!result && g_continueWithoutAudio && g_soundConfiguration.mode != 0) {
        g_host->Log("%s: audio initialization failed, the game runs without sound", kName);
        g_soundConfiguration.mode = 0;
        result = (this->*g_initialize)();
      }
      return result;
    }
  };

  int g_savedSample = -1;
  int g_saved3D = -1;

  void SetApplicationActiveDetour(int value) {
    g_setApplicationActive(value);
    if (g_soundMgr == nullptr) {
      return;
    }
    if (!g_autoMute && (value == 0 || g_savedSample < 0)) {
      return;
    }
    g_soundMgr->Pause(value != 0 ? 0 : 1);
    if (value == 0) {
      if (g_savedSample < 0) {
        g_savedSample = g_soundMgr->sampleVolume;
        g_saved3D = g_soundMgr->volume3D;
        g_soundMgr->SetSampleVolume(0);
        g_soundMgr->Set3DVolume(0);
      }
    } else if (g_savedSample >= 0) {
      if (g_soundMgr->sampleVolume == 0 && g_soundMgr->volume3D == 0) {
        g_soundMgr->SetSampleVolume(g_savedSample);
        g_soundMgr->Set3DVolume(g_saved3D);
      }
      g_savedSample = -1;
    }
  }

  struct RenderObjectHook : CRenderObject {
    void PlayFrameSoundsDetour() {
      CActRes* action = this->render.action;
      if (this->render.lastSoundAnimation != static_cast<std::uint32_t>(this->render.animation) && this->render.curMotion >= 0 &&
          action != nullptr) {
        const ActionFrame& frame = action->Frame(this->render.previousAnimation, 0);
        if (frame.sound != -1) {
          const std::string sound = action->Sound(frame.sound);
          CGameMode* gameMode = g_modeMgr.GetGameMode();
          if (sound.find(".wav") != std::string::npos && gameMode != nullptr && gameMode->scene != nullptr &&
              gameMode->scene->player != nullptr && g_soundMgr != nullptr) {
            const vector3d& player = static_cast<const CRenderObject*>(gameMode->scene->player)->placement.position;
            g_soundMgr->PlayWave(
              sound.c_str(), this->placement.position.x - player.x, 0.0f, this->placement.position.z - player.z, 250, 40, 1.0f, 0
            );
          }
        }
      }
      (this->*g_playFrameSounds)();
    }
  };

  // Replays the map's BGM lookup unless server-driven BGM is playing instead of the map's.
  void SetNoBgm(CGameMode& game, bool value) {
    if (g_noBgm == value) {
      return;
    }
    g_noBgm = value;
    if (g_soundMgr != nullptr && g_soundMgr->currentName == g_soundMgr->defaultName) {
      g_soundMgr->SetDefaultName(g_session.GetBgmFileName(game.mapName));
    }
  }

  using gamecontrol::ControlKind;
  const gamecontrol::PanelControl controls[] = {
    {L"Disable map BGM", ControlKind::Toggle, nullptr, 0, 1, [](CGameMode&) { return g_noBgm ? 1 : 0; },
     [](CGameMode& game, int v) { SetNoBgm(game, v != 0); }},
    {L"Mute when inactive", ControlKind::Toggle, nullptr, 0, 1, [](CGameMode&) { return g_autoMute ? 1 : 0; },
     [](CGameMode&, int v) { g_autoMute = v != 0; }},
    {L"Restore saved values", ControlKind::Action, nullptr, 0, 0, nullptr,
     [](CGameMode& game, int) {
       SetNoBgm(game, g_savedNoBgm);
       g_autoMute = g_savedAutoMute;
     }},
  };
  const gamecontrol::ExtensionPanel panel = {
    L"Sound", L"Changes apply now; Save keeps them.", controls, unsigned(std::size(controls)),
    [](CGameMode&, wchar_t* text, unsigned size) {
      swprintf_s(text, size, L"Map BGM %s   |   Mute when inactive %s", g_noBgm ? L"off" : L"on", g_autoMute ? L"on" : L"off");
    }};
}

RO_PLUGIN_EXPORT const gamecontrol::ExtensionPanel* GameControl_GetPanelV1() { return &panel; }

RO_PLUGIN_EXPORT const char* GameControl_PanelSettingsV1(bool written) {
  static char text[48];
  if (written) {
    g_savedNoBgm = g_noBgm;
    g_savedAutoMute = g_autoMute;
    return text;
  }
  std::snprintf(text, sizeof(text), "{\"NoBgm\":%s,\"AutoMute\":%s}", g_noBgm ? "true" : "false", g_autoMute ? "true" : "false");
  return text;
}

RO_PLUGIN_EXPORT bool RoPlugin_Init(const RoHostApi* host) {
  if (host->version < 6) {
    host->Log("%s: needs RoPluginHost API 6 for settings, found %u", kName, host->version);
    return false;
  }
  g_host = host;
  g_savedNoBgm = g_noBgm = host->SettingBool(kName, "NoBgm");
  g_force44kHz = host->SettingBool(kName, "Force44kHz");
  g_continueWithoutAudio = host->SettingBool(kName, "ContinueWithoutAudio");
  g_savedAutoMute = g_autoMute = host->SettingBool(kName, "AutoMute");
  const bool firstFrameSounds = host->SettingBool(kName, "FirstFrameSounds");
  return ro::Hook(host, &CSession::GetBgmFileName, &SessionHook::GetBgmFileNameDetour, g_getBgmFileName, kName) &&
         ro::Hook(host, &CSoundMgr::PlayStream, &SoundMgrHook::PlayStreamDetour, g_playStream, kName) &&
         (!(g_force44kHz || g_continueWithoutAudio) ||
          ro::Hook(host, &CSoundMgr::Initialize, &SoundMgrHook::InitializeDetour, g_initialize, kName)) &&
         (!g_force44kHz || ro::HookSystem(host, "mss32.dll", "_AIL_open_digital_driver@16", &OpenDigitalDriverDetour,
                                          g_openDigitalDriver, kName)) &&
         ro::Hook(host, &SetApplicationActive, &SetApplicationActiveDetour, g_setApplicationActive, kName) &&
         (!firstFrameSounds ||
          ro::Hook(host, &CRenderObject::PlayFrameSounds, &RenderObjectHook::PlayFrameSoundsDetour, g_playFrameSounds, kName));
}
