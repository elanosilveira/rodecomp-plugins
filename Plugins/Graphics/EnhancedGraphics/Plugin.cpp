// Rendering upgrades for the DirectX 9 renderer and RendererDX12's DirectX 12 renderer.
// This file reads the settings and installs the modules. Every module is installed whatever the settings are, and
// reads them each frame: the in-game panel (/graphics) turns each effect on and off while the game runs.
//   Panel            CSession::GetTalkType: /graphics opens the settings panel, which saves to the settings file
//   WorldFrame       CView::Render: scopes the world, measures the frame (FrameState) for post-processing
//   PostEffect       post-processing passes (PassConstants, ColorLut) on RenderLayer's world callback, DirectX 9 and 12,
//                    before the interface is drawn
//   WorldSubmit      CRenderer::Submit, shared by Shadows and Water
//   Water            continuous waves; the water pass (WaterEffect) on RenderLayer's draw callbacks, DirectX 9 and 12
//   Shadows          real-time shadows of the ground, the map's models and sprites (ShadowEffect), on RenderLayer's
//                    stages: DirectX 9 and 12
//   Precipitation    world-space rain and snow, drawn from WorldFrame
//   RainOcclusion    CWorld::OnExitFrame: the height map that stops rain and snow on roofs, trees and water;
//                    also tells Shadows and SpriteInterpolation the map is unloading
//   Animation        smooth RSM2 map-object animation
//   SpriteInterpolation  generated in-between images for monster and NPC sprite animations (SpriteMorph)
#include "RoPlugin.h"

#include "Animation.h"
#include "Panel.h"
#include "PostEffect.h"
#include "RainOcclusion.h"
#include "Settings.h"
#include "Shadows.h"
#include "SpriteInterpolation.h"
#include "Water.h"
#include "WorldFrame.h"
#include "WorldSubmit.h"

RO_PLUGIN_EXPORT bool RoPlugin_Init(const RoHostApi* host) {
  using namespace enhanced;
  if (host->version < 6) {
    host->Log("%s: needs RoPluginHost API 6 for settings, found %u", kName, host->version);
    return false;
  }
  ReadSettings(host);
  LogSettings();
  return InstallWorldFrame(host) && InstallPostEffect() && InstallWorldSubmit(host) && InstallShadows(host) && InstallWater(host) &&
         InstallRainOcclusion(host) && InstallAnimation(host) && InstallSpriteInterpolation(host) &&
         InstallPanel(host);
}
