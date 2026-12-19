// The game side of the creatures: once per frame the renderer draws (RenderLayer's publish callback, on the game's
// thread, after the game queued the frame) the creatures are moved on about the player (Life.cpp) from what the frame
// shows - the player's place, the characters' new steps, the map's torches, the water's level, the hour - then turned
// to the screen and handed to the render side in one of two slots by the publish index's parity, with the pollen's
// numbers.
#include "Critters.h"

#include "FoliageApi.h"
#include "RenderLayerApi.h"

#include "RoPlugin.h"

#include "Client/Mode/CGameMode.h"
#include "Client/Mode/ModeMessage.h"
#include "Client/Mode/ModeMgr.h"
#include "Contents/Actors/GameActor.h"
#include "Contents/Actors/Pc.h"
#include "Contents/Camera/Camera.h"
#include "Contents/Ground/GroundGeometry.h"
#include "Contents/World/World.h"
#include "Render/Projection/RenderProjection.h"
#include "Render/Renderer.h"
#include "Render/Textures/Texture.h"
#include "Resource/Bitmap/BitmapResource.h"
#include "Resource/Bitmap/TextureNames.h"
#include "Resource/ResourceMgr.h"
#include "Resource/World/WorldResource.h"
#include "Utility/Threading/CSyncObject.h"

#include <windows.h>

#include <algorithm>
#include <cmath>
#include <ctime>
#include <iterator>
#include <string>
#include <unordered_map>
#include <vector>

namespace critters {
  namespace {
    constexpr int kTorchEffect = 47;  // EF_TORCH: the map's torches
    constexpr float kStride = 4.5f;   // world units a step

    // A foot: the actor it belongs to (its walker's key - an actor's address while it lives) and where it stands.
    struct Foot {
      const void* who;
      vector3d at;
    };

    // The characters' feet followed from frame to frame: one gone a stride since its last step leaves another.
    class Steps {
    public:
      void Update(const std::vector<Foot>& feet, double now, std::vector<Point>& out) {
        for (const Foot& foot : feet) {
          const vector3d& f = foot.at;
          // Its walker by the actor it is, no search (100 monsters in one spot cost 100 lookups, not 100 x 100).
          // An address taken again by a new actor finds the old one's walker far off: a warp, no step.
          auto [it, fresh] = walkers_.try_emplace(foot.who, Walker{f.x, f.z, now});
          Walker& w = it->second;
          w.seen = now;
          if (fresh) continue;
          const float dx = f.x - w.x, dz = f.z - w.z, d2 = dx * dx + dz * dz;
          if (d2 < kStride * kStride) continue;  // most frames: not a stride yet
          if (d2 <= kStride * kStride * 36.0f) out.push_back(Point{f.x, f.y, f.z});  // farther: a warp, no step
          w.x = f.x;
          w.z = f.z;
        }
        for (auto it = walkers_.begin(); it != walkers_.end();)
          it = now - it->second.seen > 1.0 ? walkers_.erase(it) : std::next(it);
      }
      void Clear() { walkers_.clear(); }

    private:
      struct Walker {
        float x, z;   // where its last step was
        double seen;  // when it was last seen
      };
      std::unordered_map<const void*, Walker> walkers_;
    };

    // A ground texture's look, over the whole picture (the colour key's magenta skipped): its mean colour's hue
    // (degrees), the mean saturation of its texels (HSV, 0-1) and the share of them Grass's texel test calls green
    // (Grass/GrassMap.cpp, Green: green over red by 4 %, over blue by 15 %, not too dark).
    struct TextureLook {
      float hue = 0.0f, saturation = 0.0f, green = 0.0f;
      bool grass = false;
    };
    struct Building {
      World world;
      Place place;
      bool placeKnown = false;
      std::string map;
      std::vector<Point> torches;
      // TorchFire's flames (TorchFire_Flames, looked up when TorchFire is loaded): set on their braziers, so the embers
      // rise from where its flames burn; flameSerial its list's, as last read.
      unsigned (*flames)(float*, unsigned, unsigned*) = nullptr;
      bool flamesLookedFor = false;
      unsigned flameSerial = ~0u;
      const GroundGeometry* waterGround = nullptr;
      const GroundGeometry* meadowGround = nullptr;
      const GroundCell* meadowCells = nullptr;  // a new map may reuse the ground object: its cells are new
      Meadow meadow;
      std::unordered_map<std::string, TextureLook> textureLooks;  // by texture name
      bool waterKnown = false;
      float waterLevel = 0.0f;
      Steps steps;
      std::vector<Foot> feet;
      Frame frame;
      double last = -1.0;
      float drift = 0.0f;
      // GraphicsCore's sky (DayNightCycle), looked up at run time: no dependency for it.
      bool skyLookedFor = false;
      float (*skyNight)() = nullptr;
      void (*sunTowards)(float[3], float) = nullptr;
    } g_building;

    // Grass: a green hue with some colour in it. Paving (Prontera's square) is a grey with a faint green cast: its
    // texels pass the green test but its saturation stays low; grass and its flowers are clearly coloured.
    constexpr float kGrassHueLow = 55.0f, kGrassHueHigh = 165.0f, kGrassSaturation = 0.28f, kGrassGreen = 0.3f;

    const TextureLook& LookOf(const CTexture* texture) {
      static const TextureLook kNone;
      if (!texture || !*texture->m_name) return kNone;
      const auto found = g_building.textureLooks.find(texture->m_name);
      if (found != g_building.textureLooks.end()) return found->second;
      TextureLook look;
      ResourceMgr& resources = ResourceMgr::Instance();
      {
        CSyncObject lock(&resources.m_lock);
        if (auto* bitmap = static_cast<CBitmapRes*>(resources.Load(Resolve(texture->m_name)))) {
          const BitmapImage& image = bitmap->image;
          const size_t n = image.pixels && image.width > 0 && image.height > 0 ? size_t(image.width) * image.height : 0;
          double sr = 0.0, sg = 0.0, sb = 0.0, saturation = 0.0;
          size_t counted = 0, green = 0;
          for (size_t i = 0; i < n; ++i) {
            const std::uint32_t c = image.pixels[i];
            if ((c & 0x00F8F8F8u) == 0x00F800F8u) continue;
            const float r = float((c >> 16) & 255), g = float((c >> 8) & 255), b = float(c & 255);
            const float hi = std::max(r, std::max(g, b)), lo = std::min(r, std::min(g, b));
            sr += r, sg += g, sb += b;
            saturation += hi > 0.0f ? (hi - lo) / hi : 0.0f;
            green += g >= r * 1.04f && g >= b * 1.15f && g >= 0.12f * 255.0f;
            ++counted;
          }
          if (counted) {
            const float r = float(sr / counted), g = float(sg / counted), b = float(sb / counted);
            const float hi = std::max(r, std::max(g, b)), lo = std::min(r, std::min(g, b)), d = hi - lo;
            float hue = 0.0f;
            if (d > 1e-3f) {
              hue = hi == r ? 60.0f * std::fmod((g - b) / d, 6.0f) : hi == g ? 60.0f * ((b - r) / d + 2.0f) : 60.0f * ((r - g) / d + 4.0f);
              if (hue < 0.0f) hue += 360.0f;
            }
            look.hue = hue;
            look.saturation = float(saturation / counted);
            look.green = float(double(green) / counted);
            look.grass = hue >= kGrassHueLow && hue <= kGrassHueHigh && look.saturation >= kGrassSaturation && look.green >= kGrassGreen;
          }
          if (!bitmap->references) resources.Remove(bitmap);
        }
      }
      return g_building.textureLooks.emplace(texture->m_name, look).first->second;
    }

    // The map's grassy cells, once a map: a cell whose top's texture looks like grass (LookOf) and stands above the
    // water, on a map where Grass would grow (Foliage_GrassGrows). Logs how many cells and textures pass.
    void ReadMeadow(const GroundGeometry& ground) {
      g_building.meadowGround = &ground;
      g_building.meadowCells = ground.cells.data();
      Meadow& m = g_building.meadow;
      m = {};
      if (!g_settings.on.butterflies || !Foliage_GrassGrows() || ground.width <= 0 || ground.height <= 0) return;
      float waterTop = 1e9f;
      for (const GroundWater& water : ground.waterSurfaces) waterTop = std::min(waterTop, water.parameters.level);
      m.cell = ground.cellSize;
      m.originX = -float(ground.width / 2) * ground.cellSize;
      m.originZ = -float(ground.height / 2) * ground.cellSize;
      m.width = ground.width;
      m.height = ground.height;
      m.grassy.assign(size_t(ground.width) * ground.height, 0);
      int count = 0;
      std::vector<std::pair<const CTexture*, int>> used;  // each texture the tops use, how many cells
      for (int r = 0; r < ground.height; ++r)
        for (int c = 0; c < ground.width; ++c) {
          const GroundCell& cell = ground.cells[size_t(r) * ground.width + c];
          if (!cell.top) continue;
          const CTexture* texture = cell.top->texture;
          auto at = std::find_if(used.begin(), used.end(), [&](const auto& u) { return u.first == texture; });
          if (at == used.end()) used.emplace_back(texture, 1); else ++at->second;
          if (!LookOf(texture).grass) continue;
          bool dry = false;
          for (const GroundVertex& v : cell.top->vertices) dry |= v.position[1] <= waterTop;
          if (!dry) continue;
          if (count == 0) {  // the grid's corner from a real cell's first vertex
            m.originX = cell.top->vertices[0].position[0] - float(c) * ground.cellSize;
            m.originZ = cell.top->vertices[0].position[2] - float(r) * ground.cellSize;
          }
          m.grassy[size_t(r) * ground.width + c] = 1;
          ++count;
        }
      if (count == 0) m.grassy.clear();
      int grassTextures = 0;
      for (const auto& u : used) grassTextures += LookOf(u.first).grass;
      g_host->Log("%s: %d of %d ground cells with grass for the butterflies (%d of %zu ground textures look like grass)", kName,
                  count, ground.width * ground.height, grassTextures, used.size());
    }

    void FindSky() {
      if (g_building.skyLookedFor) return;
      g_building.skyLookedFor = true;
      if (const HMODULE core = GetModuleHandleA("GraphicsCore.dll")) {
        g_building.skyNight = reinterpret_cast<float (*)()>(GetProcAddress(core, "GraphicsCore_SkyNight"));
        g_building.sunTowards = reinterpret_cast<void (*)(float[3], float)>(GetProcAddress(core, "GraphicsCore_SunTowards"));
      }
      g_host->Log(g_building.skyNight ? "%s: the creatures follow the sky's day and night" : "%s: no sky: day and night by the clock",
                  kName);
    }

    CrittersFrame g_published[2];

    bool Invert(const float* m, float* out) {
      const double b[3][3] = {{m[0], m[1], m[2]}, {m[3], m[4], m[5]}, {m[6], m[7], m[8]}};
      const double det = b[0][0] * (b[1][1] * b[2][2] - b[1][2] * b[2][1]) - b[0][1] * (b[1][0] * b[2][2] - b[1][2] * b[2][0]) +
                         b[0][2] * (b[1][0] * b[2][1] - b[1][1] * b[2][0]);
      if (!(std::fabs(det) > 1e-12)) return false;
      double n[3][3];
      for (int i = 0; i < 3; ++i)
        for (int j = 0; j < 3; ++j) {
          const int r0 = (j + 1) % 3, r1 = (j + 2) % 3, c0 = (i + 1) % 3, c1 = (i + 2) % 3;
          n[i][j] = (b[r0][c0] * b[r1][c1] - b[r0][c1] * b[r1][c0]) / det;
        }
      for (int i = 0; i < 3; ++i)
        for (int j = 0; j < 3; ++j) out[3 * i + j] = static_cast<float>(n[i][j]);
      for (int j = 0; j < 3; ++j) out[9 + j] = static_cast<float>(-(m[9] * n[0][j] + m[10] * n[1][j] + m[11] * n[2][j]));
      return true;
    }

    int MonthNow() {
      const std::time_t now = std::time(nullptr);
      std::tm t;
      return localtime_s(&t, &now) == 0 ? t.tm_mon + 1 : 1;
    }

    // Embers start this far over a flame's base, in its body (its tip is some 12 units up).
    constexpr float kEmberRise = 6.0f;

    // TorchFire's flames, when it is loaded and its list changed since the last read: true when read (none yet is a
    // list too: the map's holders are not found yet).
    bool ReadFlames() {
      if (!g_building.flamesLookedFor) {
        g_building.flamesLookedFor = true;
        if (const HMODULE torches = GetModuleHandleA("TorchFire.dll"))
          g_building.flames = reinterpret_cast<unsigned (*)(float*, unsigned, unsigned*)>(GetProcAddress(torches, "TorchFire_Flames"));
        g_host->Log(g_building.flames ? "%s: embers rise from TorchFire's flames" : "%s: embers rise from the map's torches", kName);
      }
      if (!g_building.flames) return false;
      unsigned serial = 0;
      const unsigned count = g_building.flames(nullptr, 0, &serial);
      if (serial == g_building.flameSerial) return true;
      std::vector<float> places(size_t(count) * 3);
      const unsigned read = std::min(count, g_building.flames(places.data(), count, &serial));
      g_building.flameSerial = serial;
      g_building.torches.clear();
      for (unsigned i = 0; i < read; ++i)
        g_building.torches.push_back(Point{places[3 * i], places[3 * i + 1] - kEmberRise, places[3 * i + 2]});
      return true;
    }

    // The map's torches from its file (its effects of kind 47), once a map, without TorchFire. Embers rise from a flame:
    // the effect stands at the flame's base, as the game draws it.
    void ReadTorches(CGameMode& mode) {
      g_building.torches.clear();
      g_building.flameSerial = ~0u;
      if (!g_settings.on.embers || ReadFlames()) return;
      const char* rsw = reinterpret_cast<const char*>(mode.SendMsg(MM_QUERYRSWNAME, 0, 0, 0, 0));
      if (!rsw || !*rsw) return;
      ResourceMgr& resources = ResourceMgr::Instance();
      CSyncObject lock(&resources.m_lock);
      auto* resource = static_cast<C3dWorldRes*>(resources.Load(rsw));
      if (!resource) return;
      for (const WorldEffectRecord* record : resource->effects)
        if (record && record->id == kTorchEffect)
          g_building.torches.push_back(Point{record->position.x, record->position.y - kEmberRise, record->position.z});
    }

    // The highest the map's water comes, when some ground lies under it (up is -y).
    void ReadWater(const GroundGeometry& ground) {
      g_building.waterGround = &ground;
      g_building.waterKnown = false;
      float level = 1e9f;
      for (const GroundWater& water : ground.waterSurfaces) level = std::min(level, water.parameters.level);
      if (level >= 1e9f) return;
      for (const GroundCell& cell : ground.cells) {
        if (!cell.top) continue;
        for (const GroundVertex& v : cell.top->vertices)
          if (v.position[1] > level) {
            g_building.waterKnown = true;
            g_building.waterLevel = level;
            return;
          }
      }
    }

    void Publish(void*) {
      CrittersFrame& out = g_published[RenderLayer_PublishIndex() & 1];
      out.valid = false;
      out.sprites.clear();
      out.pollen = {};
      out.seaLight = false;
      CGameMode* mode = g_modeMgr.GetGameMode();
      CWorld* world = mode ? mode->scene : nullptr;
      const CView* view = mode ? mode->camera : nullptr;
      if (!world || !view || !world->ground || !world->player || !g_renderer || !RenderLayer_Active()) {
        g_building.steps.Clear();
        g_building.last = -1.0;
        return;
      }
      const RendererViewport& vp = g_renderer->viewport;
      const float* toView = view->frame.view.values;  // world -> view, row vectors
      float toWorld[12];
      if (vp.width <= 0 || !Invert(toView, toWorld)) return;
      const std::string map = Foliage_MapName();
      const bool outdoors = Foliage_Outdoors();
      if (map != g_building.map) {
        g_building.map = map;
        ReadTorches(*mode);
        g_building.steps.Clear();
      }
      if (g_building.waterGround != world->ground) ReadWater(*world->ground);
      if (g_building.meadowGround != world->ground || g_building.meadowCells != world->ground->cells.data())
        ReadMeadow(*world->ground);
      const int month = MonthNow();
      const FoliagePlace fp = Foliage_Place(month >= 9 && month <= 11);
      Place place;
      place.cave = fp.cave;
      place.underwater = fp.underwater;
      place.insects = fp.insects;
      if (!g_building.placeKnown || place != g_building.place) {
        g_building.world.SetPlace(place);
        g_building.place = place;
        g_building.placeKnown = true;
      }

      const double now = Foliage_Seconds();
      Frame& f = g_building.frame;
      f.now = now;
      f.dt = g_building.last >= 0.0 ? static_cast<float>(std::clamp(now - g_building.last, 0.0, 0.1)) : 0.0f;
      g_building.last = now;
      const vector3d& me = world->player->placement.position;
      f.centre = Point{me.x, me.y, me.z};
      f.steps.clear();
      if (g_settings.on.splashes) {
        g_building.feet.clear();
        for (CGameActor* actor : world->actors)
          if (actor && actor->render.visible && actor->render.shadowVisible && g_building.feet.size() < 256)
            g_building.feet.push_back({actor, actor->placement.position});
        g_building.steps.Update(g_building.feet, now, f.steps);
      }
      if (g_settings.on.embers) ReadFlames();
      f.fires.clear();
      for (const Point& t : g_building.torches)
        if (f.fires.size() < 32 && std::hypot(t.x - me.x, t.z - me.z) < 90.0f) f.fires.push_back(t);
      f.waterKnown = g_building.waterKnown;
      f.waterLevel = g_building.waterLevel;
      f.day = Daytime(Foliage_LocalMinute());
      FindSky();
      // The sky's night when DayNightCycle runs; without it, always day.
      f.night = g_building.skyNight && outdoors ? std::clamp(g_building.skyNight(), 0.0f, 1.0f) : 0.0f;
      f.meadow = &g_building.meadow;
      g_building.world.Update(g_settings.on, f);

      // To the screen: the game's projection (game pixels).
      const float f0 = g_projectionDepthNumerator * vp.scaleX, f1 = g_projectionDepthNumerator * vp.scaleY;
      const float cx = static_cast<float>(vp.centerX), cy = static_cast<float>(vp.centerY);
      const float nearZ = g_projectionDepthOffset;
      const auto viewOf = [&](const Point& w, float v[3]) {
        v[0] = w.x * toView[0] + w.y * toView[3] + w.z * toView[6] + toView[9];
        v[1] = w.x * toView[1] + w.y * toView[4] + w.z * toView[7] + toView[10];
        v[2] = w.x * toView[2] + w.y * toView[5] + w.z * toView[8] + toView[11];
      };
      const auto screenOf = [&](const float v[3], float& sx, float& sy) {
        sx = v[0] / v[2] * f0 + cx + 0.5f;
        sy = v[1] / v[2] * f1 + cy + 0.5f;
      };
      const float squash = std::clamp(std::fabs(toWorld[7]), 0.2f, 1.0f);  // a circle on the ground seen from the camera
      const float gw = static_cast<float>(vp.width), gh = static_cast<float>(vp.height);
      for (const Sprite& s : g_building.world.Sprites()) {
        float v[3];
        viewOf(s.at, v);
        if (v[2] < nearZ + 1.0f) continue;
        Drawn d{};
        screenOf(v, d.x, d.y);
        const float size = s.size * f0 / v[2];
        if (d.x < -4.0f * size || d.y < -4.0f * size || d.x > gw + 4.0f * size || d.y > gh + 4.0f * size) continue;
        d.size = size;
        d.depth = v[2];
        d.kind = float(s.kind), d.p1 = s.p1, d.p2 = s.p2, d.alpha = s.alpha;
        d.squash = squash;
        if (s.headingX != 0.0f || s.headingZ != 0.0f) {  // the heading turned to the screen
          float tip[3];
          viewOf(Point{s.at.x + s.headingX, s.at.y, s.at.z + s.headingZ}, tip);
          if (tip[2] > nearZ) {
            float tx, ty;
            screenOf(tip, tx, ty);
            d.angle = std::atan2(ty - d.y, tx - d.x);
          }
        }
        if (s.kind == Butterfly) {  // its body's axes in the view, the bank turned in
          const auto dirOf = [&](float x, float y, float z, float o[3]) {
            o[0] = x * toView[0] + y * toView[3] + z * toView[6];
            o[1] = x * toView[1] + y * toView[4] + z * toView[7];
            o[2] = x * toView[2] + y * toView[5] + z * toView[8];
            const float n = std::sqrt(o[0] * o[0] + o[1] * o[1] + o[2] * o[2]);
            if (n > 1e-6f) o[0] /= n, o[1] /= n, o[2] /= n;
          };
          float fw[3], rt[3], up[3];
          dirOf(s.headingX, 0.0f, s.headingZ, fw);
          dirOf(-s.headingZ, 0.0f, s.headingX, rt);
          dirOf(0.0f, -1.0f, 0.0f, up);
          const float cb = std::cos(s.p3), sb = std::sin(s.p3);
          for (int k = 0; k < 3; ++k) {
            d.forward[k] = fw[k];
            d.right[k] = rt[k] * cb + up[k] * sb;
            d.up[k] = up[k] * cb - rt[k] * sb;
          }
          d.lag = s.p4;
        }
        if (s.kind == Dragonfly && f.waterKnown) {  // over the water only: its point on the surface
          float q[3];
          viewOf(Point{s.at.x, f.waterLevel, s.at.z}, q);
          if (q[2] > nearZ) {
            screenOf(q, d.waterX, d.waterY);
            d.waterDepth = q[2];
            d.water = 1.0f;
          }
        }
        out.sprites.push_back(d);
        if (out.sprites.size() >= kMaxSprites) break;
      }
      out.seaLight = g_settings.on.underwater && place.underwater;

      // Pollen: under the open sky where the map has no weather of its own (Payon's leaves, Niflheim's and Einbroch's
      // rain, Lutie's snow, the desert's sand); the camera's moves and the shared wind carry it.
      const bool ownWeather = map == "xmas" || map == "xmas_fild01" || fp.sand || map == "payon" ||
                              map.compare(0, 8, "pay_fild") == 0 || map == "niflheim" || map.compare(0, 8, "nif_fild") == 0 ||
                              map == "einbroch" || map.compare(0, 8, "ein_fild") == 0;
      if (g_settings.pollen && g_settings.pollenAmount > 0 && outdoors && !ownWeather) {
        out.pollen.amount = g_settings.pollenAmount / 100.0f;
        const float perUnit = f0 / 250.0f;
        const float* m = toWorld;
        out.pollen.shift[0] = (m[9] * m[0] + m[10] * m[1] + m[11] * m[2]) * perUnit;
        out.pollen.shift[1] = (m[9] * m[3] + m[10] * m[4] + m[11] * m[5]) * perUnit;
        if (Foliage_SharedWind()) {
          const FoliageWind wind = Foliage_WindAt(Foliage_ShaderTime());
          const float axis = std::sqrt(m[0] * m[0] + m[2] * m[2]);
          const float across = axis > 1e-4f ? (wind.x * m[0] + wind.z * m[2]) / axis : 0.0f;
          g_building.drift += across * wind.strength * 60.0f * std::min(f.dt, 0.25f);
          if (std::fabs(g_building.drift) > 100000.0f) g_building.drift = std::fmod(g_building.drift, 100000.0f);
          out.pollen.drift = g_building.drift;
          out.pollen.blow = across * wind.strength * 60.0f;
        }
      }
      if (out.sprites.empty() && !out.seaLight && out.pollen.amount <= 0.0f) return;
      out.gameWidth = vp.width;
      out.nearZ = nearZ;
      out.farScale = 1.0067114f * g_projectionDepthNumerator;
      out.time = Foliage_ShaderTime();
      out.light = 1.0f - 0.65f * f.night;
      out.night = f.night;
      if (g_building.sunTowards) {
        float towards[3] = {0.0f, -1.0f, 0.0f};
        g_building.sunTowards(towards, -0.25f);
        for (int k = 0; k < 3; ++k)
          out.sun[k] = towards[0] * toView[k] + towards[1] * toView[3 + k] + towards[2] * toView[6 + k];
      } else {
        for (int k = 0; k < 3; ++k) out.sun[k] = -toView[3 + k];
      }
      out.valid = true;
      RenderLayer_RequestDepth();
    }

    void Stage(const RenderLayerFrame& frame, RenderLayerStage stage, void*) {
      if (stage != RenderLayerStage_Alpha) return;
      const CrittersFrame& in = g_published[frame.publishedIndex & 1];
      if (in.valid) DrawCritters(frame, in);
    }

    void Release(reshade::api::device* device, void*) { ReleaseCrittersEffect(device); }
  }

  bool InstallCritters(const RoHostApi*) {
    PrepareCrittersEffect();
    return RenderLayer_AddPublishCallback(&Publish, nullptr) && RenderLayer_AddStageCallback(&Stage, nullptr) &&
           RenderLayer_AddReleaseCallback(&Release, nullptr);
  }
}
