// CMsgEffect::Render preserves native movement. SP uses a separate row above the HP trajectory.
// Recovery depth follows the actor's spawn order so overlapping heals never sort by command address.
// Prism uses native indexed sprites. The impact skins bake the font, gradient, bevel and extrusion once;
// size, spacing and the optional impact pulse affect only the submitted quad. TextureCache::Clear releases
// our unnamed RGBA atlases before the renderer is destroyed.
#include "RoPlugin.h"
#include "DigitShader.h"
#include "ImpactShader.h"
#include "Client/Mode/GameModeEnums.h"
#include "Client/Session/Session.h"
#include "Contents/Actors/ActorEnums.h"
#include "Contents/Actors/GameActor.h"
#include "Contents/Effects/Core/MsgEffect.h"
#include "Render/Primitives/RenderPrimitive.h"
#include "Render/Primitives/SpriteQuad.h"
#include "Render/Primitives/TextureQuad.h"
#include "Render/Renderer.h"
#include "Render/Textures/SpritePixels.h"
#include "Render/Textures/Texture.h"
#include "Render/Textures/TextureCache.h"
#include "../../System/GameControl/GameControlApi.h"
#include <cstdio>
#include <iterator>
#include <vector>

extern "C" IMAGE_DOS_HEADER __ImageBase;
namespace {
  using namespace impact;
  constexpr const char* kName = "DamageDigits";
  decltype(&CMsgEffect::Render) g_render;
  decltype(&TextureCache::Clear) g_clear;
  const RoHostApi* g_host;
  digits::Glyph g_glyphs[12];
  SpriteRleImage g_images[12];
  float g_scale, g_spacing, g_pop;
  bool g_gleam, g_burst;
  bool g_custom = true;   // panel: false draws the game's digits
  bool g_installed;
  float g_startScale, g_startSpacing, g_startPop;
  bool g_startGleam;
  enum Kind { Hit, Critical, Total, Red, Blue, Heal, Sp, Count };
  constexpr const char* keys[] = {"Hit", "Critical", "Total", "Red", "Blue", "Heal", "Sp"};
  constexpr unsigned gradients[][5] = {
    {0xFFFFFF,0xAEFBFF,0x39DBFF,0x1885ED,0x6F49FF},
    {0xFFFBD9,0xFFF483,0xFFB31B,0xFF8120,0xFF3A22},
    {0xFFFFEE,0xFFF7A1,0xFFDF22,0xFFB000,0xF57908},
    {0xFFF5CE,0xFFAF99,0xFF5040,0xFA2442,0xB70039},
    {0xFBFFFF,0xDACBFF,0xA97BFF,0x7550F4,0x4030BE},
    {0xDCFFCD,0x79FF68,0x38FF25,0x00EA12,0x00900C},
    {0xE0F2FF,0x7ABEFF,0x3991FF,0x175AFF,0x0025CB}
  };
  constexpr unsigned candy[] = {0xFFFFFF,0xFFFAFF,0xFFC9F1,0xFF71B0,0xDF3697};
  struct Skin {
    Style style;
    digits::Palette palette;
    std::vector<std::uint32_t> pixels;
    CTexture* texture;
    bool failed;
  } skins[Count];

  struct CacheHook : TextureCache {
    void Clear() {
      for (auto& skin : skins) {
        delete skin.texture;
        skin.texture = nullptr;
        skin.failed = false;
      }
      (this->*g_clear)();
    }
  };

  unsigned Color(const char* key, unsigned fallback) {
    const char* s = g_host->SettingString(kName, key);
    if (*s == '#') ++s;
    if (std::strlen(s) == 6 && std::strspn(s, "0123456789abcdefABCDEF") == 6)
      return static_cast<unsigned>(std::strtoul(s, nullptr, 16));
    g_host->Log("%s: %s needs RRGGBB, using %06X", kName, key, fallback);
    return fallback;
  }

  Style Parse(const char* name) {
    if (!std::strcmp(name,"Storm")) return Storm;
    if (!std::strcmp(name,"Inferno")) return Inferno;
    if (!std::strcmp(name,"Candy")) return Candy;
    if (!std::strcmp(name,"Prism")) return Prism;
    return Original;
  }

  bool BakeSkin(Skin& skin, Finish finish, int kind) {
    const auto module = reinterpret_cast<HMODULE>(&__ImageBase);
    const auto resource = FindResourceW(module, MAKEINTRESOURCEW(101 + skin.style - Inferno), MAKEINTRESOURCEW(10));
    if (!resource || SizeofResource(module, resource) != 12*Width*Height) return false;
    auto* fields = static_cast<const std::uint8_t*>(LockResource(LoadResource(module, resource)));
    if (!fields) return false;
    finish.style = skin.style;
    const int palette = kind == Hit && skin.style == Inferno ? Critical : kind;
    const auto* colors = kind == Hit && skin.style == Candy ? candy : gradients[palette];
    std::copy_n(colors,5,finish.stops);
    const std::string key = std::string(keys[kind]) + "Gradient";
    const int count = g_host->SettingCount(kName,key.c_str());
    if (count == 5) {
      for (int j = 0; j < 5; ++j) {
        const char* text = g_host->SettingItem(kName,key.c_str(),j);
        if (*text == '#') ++text;
        if (std::strlen(text) != 6 || std::strspn(text,"0123456789abcdefABCDEF") != 6) {
          g_host->Log("%s: invalid %s stop %d, using preset colour", kName,key.c_str(),j+1);
        } else finish.stops[j] = static_cast<unsigned>(std::strtoul(text,nullptr,16));
      }
    } else if (count) g_host->Log("%s: %s needs five colours, using preset",kName,key.c_str());
    skin.pixels.resize(Atlas*Atlas);
    Bake(finish,fields,skin.pixels.data());
    if (kind == Critical && g_burst) BakeBurst(skin.pixels.data());
    return true;
  }

  // Same strip order and blend as DrawQuad, with UVs into a shared 4x3 sheet rather than a texture per digit.
  void Submit(CTexture* texture, int index, float x, float y, float unit, float rhw, unsigned color, bool flip, int flags,
              float start = 0.f, float end = 1.f) {
    const bool burst = index == 12;
    auto* p = g_renderer->AcquirePrimitive();
    p->texture = texture;
    p->sourceBlend = 5;
    p->destinationBlend = (start > 0 || end < 1) ? 2 : 6;
    p->depthTest = g_renderer->twoPass != 1;
    const float z = RhwToDepth(rhw);
    const float halfW = unit * (Width/2), halfH = unit * (Height/2);
    for (int j = 0; j < 4; ++j) {
      auto& v = p->vertices[j];
      v.x = x + .5f + ((j&1) ? halfW : -halfW);
      const float t = (j&2) ? end : start;
      v.y = y + .5f + (2*t-1)*halfH;
      v.rhw = rhw;
      v.z = z;
      v.diffuse = color;
      const int corner = flip ? 3-j : j;
      v.u = (index%4 + (corner&1)) * (float(Width)/Atlas);
      const float row = flip ? 1-t : t;
      v.v = burst ? (480 + 32*row)/Atlas : (index/4 + row) * (float(Height)/Atlas);
    }
    g_renderer->Submit(p,RSF_ALPHA | flags);
  }

  // The client uses the same effect for both recoveries and several unrelated coloured messages.
  constexpr Kind Recovery(unsigned color) {
    switch (color & 0xFFFFFF) {
      case 0x00FF00: return Heal;
      case 0x0000FF: return Sp;
      default: return Count;
    }
  }
  static_assert(Recovery(0xFF00FF00) == Heal && Recovery(0x800000FF) == Sp && Recovery(0xFFFF00FF) == Count);

  // Translate the entire SP trajectory by a constant for this camera, never derive movement from alpha.
  // Reserve the HP path even when HP is about to expire as SP appears. Both use the same style.
  float SpRowOffset(float travel, float restHeight, float peakScale) {
    return std::abs(travel) + restHeight*peakScale + 4.f;
  }

  // The follow camera interpolates its target, so even the player's gauge can wobble.
  // Use the viewport axis for self, but keep other actors' numbers over their own gauges.
  constexpr float RecoveryAnchor(bool self, int centre, int actorX) {
    return static_cast<float>(self ? centre : actorX);
  }

  constexpr unsigned RecoveryAlpha(unsigned alpha) {
    return alpha <= 10 ? 0 : alpha >= 90 ? 255 : (alpha-10)*255/80;
  }

  struct EffectHook : CMsgEffect {
    // SpawnDamageDigits appends every digit in order. Count from the newest end so the newest
    // number stays in front even when two casts share a timestamp. At rhw ~0.1 one float step
    // is 2^-27; reserve the intervening step for the digit's glint.
    float RecoveryDepth() const {
      unsigned newer = 0;
      if (m_owner) {
        const auto& effects = m_owner->msgEffectList;
        for (auto it = effects.rbegin(); it != effects.rend() && *it != this; ++it) ++newer;
      }
      return .1f - 22.f*g_cameraScaleY - newer*0x1p-26f;
    }

    Kind Category() const {
      if (m_type == MET_NUMBER_HEAL) return Recovery(render.color);
      if (m_type != MET_NUMBER && m_type != MET_NUMBER_HALF && m_type != MET_NUMBER_CRITICAL && m_type != MET_NUMBER_TOTAL) return Count;
      const unsigned tint = render.color & 0xFFFFFF;
      if (tint == 0x1E90FF) return Blue;
      if (tint == 0xFF0000) return Red;
      if (m_type == MET_NUMBER_CRITICAL) return Critical;
      return m_type == MET_NUMBER_TOTAL ? Total : Hit;
    }

    void RenderDetour(int argument) {
      const Kind kind = Category();
      const unsigned index = render.curMotion;
      if (!g_custom || kind == Count || index >= 12 || skins[kind].style == Original) {
        (this->*g_render)(argument);
        return;
      }
      if (!g_msgEffectShowSpecial || !m_visible || !render.visible) return;
      auto& skin = skins[kind];
      float x, y, depth;
      const bool recovery = kind == Heal || kind == Sp;
      const auto* matrix = reinterpret_cast<const float*>(argument);
      g_renderer->ProjectViewport(&placement.position.x,matrix,&x,&y,&depth);
      if (recovery && m_owner) {
        x = RecoveryAnchor(static_cast<unsigned>(m_value) == g_session.m_aid,
                           g_renderer->viewport.clipCenterX,m_owner->render.screenX);
      }
      const float distance = g_renderer->ScaleDistance(depth);
      if (kind == Sp) {
        // CMsgEffect::OnProcess moves recovery by 0.18 world units per frame for 120 frames.
        auto point = placement.position;
        float unusedX, startY, endY, startDepth, endDepth;
        point.y = m_baseY;
        g_renderer->ProjectViewport(&point.x,matrix,&unusedX,&startY,&startDepth);
        point.y -= .18f*120.f;
        g_renderer->ProjectViewport(&point.x,matrix,&unusedX,&endY,&endDepth);
        const float maxScale = g_renderer->ScaleDistance(std::max(startDepth,endDepth));
        const bool prism = skin.style == Prism;
        const float restHeight = prism ? digits::Height*.2f*maxScale*g_scale
                                       : Height*.078125f*1.35f*std::max(maxScale,1.65f)*g_scale;
        y -= SpRowOffset(endY-startY,restHeight,prism ? 5.f : 1.f+g_pop);
      }
      const unsigned alpha = render.colorChannels.alpha;
      const float offset = static_cast<int>(render.spriteOffsetX) * g_spacing;
      if (skin.style == Prism) {
        const float scale = distance*g_scale;
        if (recovery) {
          y = std::round(y);
          x += offset*scale*render.scale;
        }
        DrawPrism(skin,x,y,scale,recovery ? 0.f : offset,index,recovery);
      } else {
        if (!skin.texture && !skin.failed) {
          skin.texture = g_texMgr.Upload(Atlas,Atlas,skin.pixels.data(),A8R8G8B8,0,true,false,false);
          if (!skin.texture) {
            skin.failed = true;
            g_host->Log("%s: cannot upload %s, using game digits",kName,keys[kind]);
          }
        }
        if (!skin.texture) { (this->*g_render)(argument); return; }
        const float age = GetElapsedFrames();
        const float rest = kind == Total ? 2.15f : kind == Critical ? 1.65f : 1.35f;
        // The face spans 112 texels. Limit zoom shrinkage before applying the player's size preference.
        const float scale = std::max(distance, 1.65f) * g_scale;
        const float pulse = age < 12.f ? std::cos(age*.53f)*std::exp(-age*.32f) : 0.f;
        const float size = scale * rest * (1.f + g_pop*pulse);
        const bool flip = g_session.IsScreenShakeActive();
        const float shift = (flip ? -offset : offset)*size;
        const float unit = size * .078125f;
        // Keep fractional spacing: rounding each digit separately makes the outer
        // digits jump a pixel as the projected scale changes during the rise.
        x += shift;
        if (recovery) y = std::round(y);
        if (x + Width/2*unit < 0 || x - Width/2*unit > g_renderer->viewport.width ||
            y + Height/2*unit < 0 || y - Height/2*unit > g_renderer->viewport.height) return;
        const float rhw = recovery ? RecoveryDepth() : .1f - 20*g_cameraScaleY + static_cast<int>(render.depthLayer)*g_cameraScaleY;
        const unsigned color = ((recovery ? RecoveryAlpha(alpha) : alpha) << 24) | 0xFFFFFF;
        // The middle digit (right of centre for even lengths) owns the burst, not every digit.
        if (g_burst && kind == Critical && age < 8 && (m_digit == 0 || m_digit == 4)) {
          const float centre = x - (flip ? -offset : offset)*size;
          const auto alpha = static_cast<unsigned>(215*(1-age/8));
          Submit(skin.texture,12,centre,y,unit*(2.2f+.18f*age),rhw,0xFFFFFF | (alpha<<24),flip,blendFlags);
        }
        Submit(skin.texture,index,x,y,unit,rhw,color,flip,blendFlags);
        if (g_gleam && age < 12.f) {
          const float line = .05f + age*.073f;
          Submit(skin.texture,index,x,y,unit,recovery ? rhw + 0x1p-27f : rhw,0x55FFFFFF,flip,blendFlags,line,line+.07f);
        }
      }
      render.flagsResetPending = 1;
    }

    void DrawPrism(const Skin& skin,float x,float y,float scale,float offset,unsigned index,bool recovery) {
      const auto* image = &g_images[index];
      SpriteFrameCell cell{};
      cell.x = -digits::Width / 2;
      cell.y = -digits::Height / 2;
      cell.scaleX = cell.scaleY = 0.2f;
      cell.color = 0xFFFFFFFF;
      SpriteQuad quad{};
      RECT bounds;
      float bottom, top;
      std::uint32_t color;
      if (PrepareSprite(0,0,scale,cell,x+offset*scale*render.scale,y,&placement.position.x,0,&bottom,&top,image,
                        &quad,&bounds,&color,0,0,false)) {
        quad.image = image;
        quad.color = ((recovery ? RecoveryAlpha(color >> 24) : color >> 24) << 24) | 0xFFFFFF;
        if (recovery) quad.topRhw = quad.bottomRhw = RecoveryDepth();
        const int blend = RSF_ALPHA | (!recovery && quad.colorChannels.alpha == 255 ? RSF_DEPTH_SORTED : 0);
        if (g_session.IsScreenShakeActive()) DrawFlippedQuad(quad,skin.palette.colors,blend,x,y,0);
        else DrawQuad(quad,skin.palette.colors,blend,0,0,0);
      }
    }
  };

  using gamecontrol::ControlKind;
  template<float* value>
  constexpr gamecontrol::PanelControl Percent(const wchar_t* label, int minimum, int maximum) {
    return {label,ControlKind::Range,nullptr,minimum,maximum,
            [](CGameMode&){return int(std::lround(*value*100));},[](CGameMode&,int v){*value=v/100.f;}};
  }
  const gamecontrol::PanelControl controls[] = {
    {L"Custom digits",ControlKind::Toggle,nullptr,0,1,[](CGameMode&){return int(g_custom);},[](CGameMode&,int v){g_custom=v!=0;}},
    Percent<&g_scale>(L"Size (%)",50,300),
    Percent<&g_spacing>(L"Spacing (%)",100,160),
    Percent<&g_pop>(L"Impact bounce (%)",0,100),
    {L"Moving glint",ControlKind::Toggle,nullptr,0,1,[](CGameMode&){return int(g_gleam);},[](CGameMode&,int v){g_gleam=v!=0;}},
    {L"Restore startup values",ControlKind::Action,nullptr,0,0,nullptr,[](CGameMode&,int){
      g_custom=true;g_scale=g_startScale;g_spacing=g_startSpacing;g_pop=g_startPop;g_gleam=g_startGleam;
    }},
  };
  const gamecontrol::ExtensionPanel panel={L"Digits",L"Applies to new and rising numbers. Bounce and glint: impact skins.",controls,unsigned(std::size(controls)),
    [](CGameMode&,wchar_t* text,unsigned size){
      static constexpr const wchar_t* names[]={L"Original",L"Prism",L"Inferno",L"Candy",L"Storm"};
      const auto name=[](Kind kind){const unsigned s=skins[kind].style;return s<std::size(names)?names[s]:L"?";};
      swprintf_s(text,size,L"Hit %ls, critical %ls, total %ls, heal %ls",name(Hit),name(Critical),name(Total),name(Heal));
    }};
}

RO_PLUGIN_EXPORT const gamecontrol::ExtensionPanel* GameControl_GetPanelV1() { return g_installed ? &panel : nullptr; }

RO_PLUGIN_EXPORT bool RoPlugin_Init(const RoHostApi* host) {
  if (host->version < 6) return false;
  g_host = host;
  const char* mode = host->SettingString(kName,"Style");
  const bool mixed = !std::strcmp(mode,"Custom");
  bool prism = false, impactSkin = false;
  for (int i = 0; i < Count; ++i) {
    const int styleKey = i == Sp ? Heal : i;
    const auto style = mixed ? Parse(host->SettingString(kName,(std::string(keys[styleKey])+"Style").c_str()))
                             : (styleKey == Heal ? Original : Parse(mode));
    skins[i].style = style;
    prism |= style == Prism;
    impactSkin |= style >= Inferno;
  }
  if (!prism && !impactSkin) {
    host->Log("%s: custom digits off, nothing to do", kName);
    return true;
  }
  const auto number = [host](const char* key) { return static_cast<float>(host->SettingFloat(kName,key)); };
  g_scale = number("Size");
  g_spacing = number("Spacing");
  g_pop = number("Impact");
  g_gleam = host->SettingBool(kName,"Gleam");
  g_burst = host->SettingBool(kName,"Burst");
  Finish finish{};
  finish.ink = Color("Ink",0x160F32);
  finish.weight = number("Weight");
  finish.outline = number("Outline");
  finish.gloss = number("Gloss");
  finish.slant = number("Slant");
  finish.extrusion = static_cast<int>(host->SettingInt(kName,"Depth"));
  if (prism) {
    for (int i = 0; i < 12; ++i) {
      g_glyphs[i].Bake(i,finish.weight,finish.outline,finish.gloss,finish.slant);
      g_images[i].width = digits::Width;
      g_images[i].height = digits::Height;
      g_images[i].runs = g_glyphs[i].runs;
    }
    const unsigned top = Color("Highlight",0xFFFFEF);
    constexpr unsigned base[] = {0x23BCF8,0xFF511C,0xFFAB00,0xF01754,0x4343FF,0x00FF00,0x0000FF};
    for (int i = 0; i < Count; ++i)
      if (skins[i].style == Prism) skins[i].palette.Bake(top,Color(keys[i],base[i]),finish.ink);
  }
  if (impactSkin) {
    for (int i = 0; i < Count; ++i) {
      if (skins[i].style >= Inferno && !BakeSkin(skins[i],finish,i)) {
        host->Log("%s: missing glyph resource for %s",kName,keys[i]);
        return false;
      }
    }
    if (!ro::Hook(host,&TextureCache::Clear,&CacheHook::Clear,g_clear,kName)) return false;
  }
  host->Log("%s: %s, size %.2f, spacing %.2f", kName,mode,g_scale,g_spacing);
  g_startScale = g_scale; g_startSpacing = g_spacing; g_startPop = g_pop; g_startGleam = g_gleam;
  g_installed = ro::HookVirtual<&CMsgEffect::Render>(host,&EffectHook::RenderDetour,g_render,kName);
  return g_installed;
}
