#include "WindowLights.h"
#include "WindowTypes.h"
#include "WindowMask.h"
#include "WindowOcclusion.h"
#include "WindowPass.h"
#include "ModelTriangles.h"
#include "RoPlugin.h"
#include "Contents/Camera/Camera.h"
#include "Contents/Configuration/ServiceOptions.h"
#include "Contents/World/World.h"
#include "Render/Projection/RenderProjection.h"
#include "Render/Renderer.h"
#include "UI/GameSettings/TalkType.h"
#include "UI/Window/UIEnums.h"
#include "UI/Window/UIWindowMgr.h"
#include <algorithm>
#include <array>
#include <chrono>
#include <cstdio>
#include <cstring>

namespace litwindows {
  namespace {
    using Clock = std::chrono::steady_clock;
    struct Bounds {
      Vec lo{1e30f, 1e30f, 1e30f}, hi{-1e30f, -1e30f, -1e30f};
      void Include(Vec p) {
        lo = {std::min(lo.x, p.x), std::min(lo.y, p.y), std::min(lo.z, p.z)};
        hi = {std::max(hi.x, p.x), std::max(hi.y, p.y), std::max(hi.z, p.z)};
      }
      bool Touches(const Bounds& other) const {
        return lo.x <= other.hi.x + .5f && lo.y <= other.hi.y + .5f && lo.z <= other.hi.z + .5f && other.lo.x <= hi.x + .5f && other.lo.y <= hi.y + .5f &&
               other.lo.z <= hi.z + .5f;
      }
    };
    struct Group {
      Bounds box;
      Vec normal{};
      bool always = false;
      std::vector<Piece> pieces;
    };
    struct Lamp : Window {
      unsigned model, ordinal;
      float threshold, brightness, phase;
      bool always = false, stale = true;
      double made = 0;
    };
    struct Slot {
      int owner = -1;
      unsigned used = 0;
      std::unique_ptr<PlaneTile> planes;
    };
    struct Candidate {
      int index;
      float distance;
      bool visible;
    };
    struct Scene {
      CWorld* world = nullptr;
      int published = 0;
      std::vector<vector3d> scratch;
      std::vector<Lamp> lamps;
      std::vector<Candidate> nearby;
      std::vector<int> visible;
      std::array<Slot, kSlots> slots{};
      unsigned frame = 0;
      WindowView camera{};
      double last = 0;
      float dt = 0;
    } scene;
    WindowFrame published[2];
    unsigned drawStep, revision;
    bool enabled, all, dump, fliesPass;
    float chance, brightness, duskDelay, flicker;
    int flies;
    float flySpeed, flySize;

    // Channel 1 selects the same panes across frames and map reloads. A threshold of 1
    // is never crossed, but /windows all can still bypass it without rebuilding the scene.
    float Threshold(const Lamp& lamp) {
      return Random(lamp.model, lamp.ordinal, 1) < chance
               ? duskDelay * (.05f + (lamp.always ? .15f : .55f) * Random(lamp.model, lamp.ordinal, 2))
               : 1.f;
    }
    // Clip UV and world position with identical edge weights. A triangle clipped by a box has at most seven corners.
    int Clip(const Vertex* src, int count, Vertex* dst, float Vertex::* axis, float edge, float sign) {
      if (!count)
        return 0;
      Vertex a = src[count - 1];
      int n = 0;
      for (int i = 0; i < count; ++i) {
        const Vertex b = src[i];
        const float da = (a.*axis - edge) * sign, db = (b.*axis - edge) * sign;
        if ((da < 0) != (db < 0)) {
          const float t = da / (da - db);
          dst[n++] = {a.p + (b.p - a.p) * t, a.u + (b.u - a.u) * t, a.v + (b.v - a.v) * t};
        }
        if (db >= 0)
          dst[n++] = b;
        a = b;
      }
      return n;
    }

    void AddFace(std::vector<Group>& groups, const CTexture* texture, const float uv[3][2], const Vec p[3]) {
      const auto& mask = MaskFor(texture);
      if (!mask || mask->boxes.empty())
        return;
      const float pad = 1.0f / mask->size;
      const float u0 = std::min({uv[0][0], uv[1][0], uv[2][0]}), u1 = std::max({uv[0][0], uv[1][0], uv[2][0]});
      const float v0 = std::min({uv[0][1], uv[1][1], uv[2][1]}), v1 = std::max({uv[0][1], uv[1][1], uv[2][1]});
      if (u1 - u0 > 8 || v1 - v0 > 8)
        return;
      for (int y = static_cast<int>(std::floor(v0)); y <= v1; ++y) {
        for (int x = static_cast<int>(std::floor(u0)); x <= u1; ++x) {
          for (const auto& m : mask->boxes) {
            if (u1 - x < m.u0 || u0 - x > m.u1 || v1 - y < m.v0 || v0 - y > m.v1)
              continue;
            Vertex a[10], b[10];
            for (int i = 0; i < 3; ++i)
              a[i] = {p[i], uv[i][0] - x, uv[i][1] - y};
            int n = Clip(a, 3, b, &Vertex::u, m.u0 - pad, 1);
            n = Clip(b, n, a, &Vertex::u, m.u1 + pad, -1);
            n = Clip(a, n, b, &Vertex::v, m.v0 - pad, 1);
            n = Clip(b, n, a, &Vertex::v, m.v1 + pad, -1);
            if (n < 3)
              continue;
            Group g;
            for (int i = 0; i < n; ++i)
              g.box.Include(a[i].p);
            for (int i = 2; i < n; ++i)
              g.normal = g.normal + Cross(a[i - 1].p - a[0].p, a[i].p - a[0].p);
            if (Length(g.normal) < .001f)
              continue;
            g.always = m.always;
            g.pieces.push_back({mask, std::vector<Vertex>(a, a + n)});
            groups.push_back(std::move(g));
          }
        }
      }
    }

    void Discover(C3dActor& model, unsigned index) {
      std::vector<Group> groups;
      enhanced::VisitModelFaces(model, scene.scratch, [&](const C3dNode& node, int face, const vector3d& a, const vector3d& b, const vector3d& c) {
        if (node.textures.empty() || static_cast<size_t>(face) >= node.faceState.size())
          return;
        const auto* texture = node.textures[node.mesh->faces[face].texture % node.textures.size()];
        const Vec p[] = {{a.x, a.y, a.z}, {b.x, b.y, b.z}, {c.x, c.y, c.z}};
        if (texture)
          AddFace(groups, texture, node.faceState[face].uv, p);
      });
      const float* m = scene.camera.view;
      // Projected front faces have negative signed area. Correct for view handedness and mirrored models.
      const bool reflected = Dot(Cross({m[0], m[1], m[2]}, {m[3], m[4], m[5]}), {m[6], m[7], m[8]}) < 0;
      const bool mirrored = (model.scale.x < 0) ^ (model.scale.y < 0) ^ (model.scale.z < 0);
      unsigned ordinal = 0;
      for (size_t i = 0; i < groups.size(); ++i) {
        Group& g = groups[i];
        if (g.pieces.empty())
          continue;
        // Restart after each join: a diagonal can bridge pieces visited earlier.
        for (size_t j = i + 1; j < groups.size();) {
          Group& other = groups[j++];
          if (other.pieces.empty() || !g.box.Touches(other.box))
            continue;
          g.normal = g.normal + other.normal;
          g.always |= other.always;
          g.box.Include(other.box.lo);
          g.box.Include(other.box.hi);
          for (auto& piece : other.pieces)
            g.pieces.push_back(std::move(piece));
          other.pieces.clear();
          j = i + 1;
        }
        Lamp lamp{};
        lamp.n = Unit(g.normal) * (mirrored != reflected ? -1.f : 1.f);
        if (std::fabs(lamp.n.y) > .9f || Length(lamp.n) < .5f)
          continue;
        lamp.t = Unit(Cross({0, -1, 0}, lamp.n));
        lamp.b = Cross(lamp.n, lamp.t);
        const Vec ext = g.box.hi - g.box.lo;
        lamp.width = std::fabs(ext.x * lamp.t.x) + std::fabs(ext.z * lamp.t.z);
        lamp.height = ext.y;
        lamp.size = std::max(lamp.height, lamp.width);
        if (lamp.size < 5)
          continue;
        lamp.origin = (g.box.lo + g.box.hi) * .5f + lamp.n;
        lamp.model = index;
        lamp.ordinal = ordinal++;
        auto hash = [&](unsigned channel) { return Random(index, lamp.ordinal, channel); };
        lamp.always = g.always;
        lamp.threshold = Threshold(lamp);
        lamp.swarmSeed = static_cast<unsigned>(hash(6) * 16777216.f);
        lamp.warmth = hash(3);
        lamp.brightness = .75f + .35f * hash(4);  // times the brightness setting when lit
        lamp.phase = 6.2831853f * hash(5);
        ClipShutters(model, lamp, g.pieces);
        if (!g.pieces.empty()) {
          lamp.pieces = std::make_shared<const std::vector<Piece>>(std::move(g.pieces));
          scene.lamps.push_back(std::move(lamp));
        }
      }
    }

    void DiscoverPublishedModels(CWorld& world) {
      const int end = std::min(world.published, static_cast<int>(world.models.size()));
      const auto deadline = Clock::now() + std::chrono::milliseconds(3);
      for (; scene.published < end; ++scene.published) {
        C3dActor* model = world.models[scene.published];
        if (!model)
          continue;
        for (const Slot& slot : scene.slots) {
          if (slot.owner < 0)
            continue;
          Lamp& lamp = scene.lamps[slot.owner];
          Vec p = lamp.origin;
          if (p.x >= model->minimum[0] - 75 && p.x <= model->maximum[0] + 75 && p.z >= model->minimum[2] - 75 && p.z <= model->maximum[2] + 75)
            lamp.stale = true;
        }
        // Old RSWs store -1 instead of a placement index. Publication order depends on spawn position,
        // so mix the placement coordinates into the seed even when the file supplies an index.
        unsigned placement = model->color;
        for (float axis : {model->position.x, model->position.y, model->position.z}) {
          const int coordinate = static_cast<int>(std::round(axis * 16.0f));
          placement = (placement ^ static_cast<unsigned>(coordinate)) * 16777619u;
        }
        Discover(*model, placement);
        if (Clock::now() >= deadline) {
          ++scene.published;
          break;
        }
      }
      if (scene.published == static_cast<int>(world.models.size()))
        g_host->Log("%s: %zu windows on %d published models", kName, scene.lamps.size(), scene.published);
    }

    void Dump(float night) {
      FILE* file = nullptr;
      if (fopen_s(&file, "plugins\\LitWindows.windows.txt", "w") || !file) {
        g_host->Log("%s: cannot write window diagnostics", kName);
        return;
      }
      std::fprintf(file, "%zu windows, %zu nearby, %zu visible\n", scene.lamps.size(), scene.nearby.size(), scene.visible.size());
      const auto& camera = scene.camera;
      DumpMaterials(file);
      std::fprintf(file, "focus %g %g %g night %g\n", camera.focus[0], camera.focus[1], camera.focus[2], night);
      for (const Lamp& w : scene.lamps) {
        std::fprintf(file, "place %u %u at %g %g %g normal %g %g %g threshold %g\n", w.model, w.ordinal,
                     w.origin.x, w.origin.y, w.origin.z, w.n.x, w.n.y, w.n.z, w.threshold);
      }
      for (const auto& candidate : scene.nearby) {
        const auto& w = scene.lamps[candidate.index];
        if (w.slot < 0)
          continue;
        std::fprintf(file, "model %u window %u slot %d size %g level %g\n", w.model, w.ordinal, w.slot, w.size, w.level);
        for (Vec v : {w.origin, w.t, w.b, w.n})
          std::fprintf(file, "%g %g %g\n", v.x, v.y, v.z);
        const auto& planes = *scene.slots[w.slot].planes;
        for (unsigned y = 0; y < kTile; ++y)
          for (unsigned x = 0; x < kTile; ++x) {
            const float* p = planes.data() + y * kTilePitch + x * 4;
            std::fprintf(file, "%d %d %g %g %g %g\n", x, y, p[0], p[1], p[2], p[3]);
          }
        DumpOcclusion(*scene.world, w, file);
      }
      std::fclose(file);
      g_host->Log("%s: dumped %zu nearby windows", kName, scene.nearby.size());
    }

    void PublishFrame(void*) {
      auto& frame = published[RenderLayer_PublishIndex() & 1];
      frame.camera = scene.camera;
      frame.dt = scene.dt;
      frame.drawStep = drawStep;
      frame.visible.clear();
      for (int index : scene.visible) {
        auto& lamp = scene.lamps[index];
        frame.visible.push_back(lamp);
        lamp.fresh = false;
        auto& tile = frame.atlas[lamp.slot];
        // Only copy tiles with a new revision in this buffer. Hidden slots are not read by the pass.
        if (!tile.planes || tile.revision != lamp.mapRevision) {
          const auto& planes = *scene.slots[lamp.slot].planes;
          if (tile.planes) *tile.planes = planes;
          else tile.planes.reset(new PlaneTile(planes));
          tile.revision = lamp.mapRevision;
        }
      }
      scene.visible.clear();
    }

    void Stage(const RenderLayerFrame& frame, RenderLayerStage stage, void*) {
      if (stage == RenderLayerStage_Opaque)
        DrawWindows(frame, published[frame.publishedIndex & 1]);
    }
    void Release(reshade::api::device* device, void*) {
      ReleaseWindows(device);
    }
  }

  static void Forget() {
    scene = {};
    ClearMasks();
    ++drawStep;
  }
  static bool Command(const char* text) {
    if (!_stricmp(text, "/windows all"))
      all = true;
    else if (!_stricmp(text, "/windows auto"))
      all = false;
    else if (!_stricmp(text, "/windows dump"))
      dump = true;
    else
      return false;
    const char* message = !enabled ? "Window lights disabled in LitWindows."
                          : dump   ? "Window diagnostics requested: plugins\\LitWindows.windows.txt"
                          : all    ? "Windows: all supported panes lit at night."
                                   : "Windows: automatic lighting restored.";
    g_host->Log("%s: %s", kName, message);
    g_windowMgr.SendNotice(UIM_PUSHINTOCHATHISTORY, reinterpret_cast<std::intptr_t>(message), 0x00FFFF, 0, 0, 0);
    return true;
  }

  static void Prepare(const CView& view, bool skyActive, float night) {
    ++drawStep;
    auto& s = scene;
    s.visible.clear();
    if ((!all && chance == 0.f && !dump) || !skyActive || !view.scene || !view.scene->ground || !g_renderer || !ServiceOptions::Get(TT_EFFECT_ON_OFF) ||
        ServiceOptions::Get(TT_MIN_EFFECT_ON_OFF))
      return;
    if (s.world != view.scene) {
      Forget();
      s.world = view.scene;
    }
    auto& camera = s.camera;
    std::copy_n(view.frame.view.values, 12, camera.view);
    const auto& vp = g_renderer->viewport;
    camera.scaleX = vp.scaleX;
    camera.scaleY = vp.scaleY;
    camera.centerX = static_cast<float>(vp.centerX);
    camera.centerY = static_cast<float>(vp.centerY);
    camera.numerator = g_projectionDepthNumerator;
    camera.offset = g_projectionDepthOffset;
    const auto& target = view.camera.target;
    camera.focus[0] = target.x;
    camera.focus[1] = target.y;
    camera.focus[2] = target.z;
    if (s.published < view.scene->published)
      DiscoverPublishedModels(*view.scene);
    if (night < .02f && !dump)
      return;
    const double now = std::chrono::duration<double>(Clock::now().time_since_epoch()).count();
    camera.flies = flies;
    camera.flySize = flySize;
    camera.flightTime = now * flySpeed;
    s.dt = static_cast<float>(now - s.last);
    s.last = now;
    ++s.frame;
    s.nearby.clear();
    const float* m = camera.view;
    for (int i = 0; i < static_cast<int>(s.lamps.size()); ++i) {
      Lamp& w = s.lamps[i];
      if (!all && night <= w.threshold)
        continue;
      const Vec p = w.origin, d = p - Vec{target.x, target.y, target.z};
      const float distance = Dot(d, d);
      if (distance > 900 * 900)
        continue;
      const Vec v{p.x * m[0] + p.y * m[3] + p.z * m[6] + m[9], p.x * m[1] + p.y * m[4] + p.z * m[7] + m[10], p.x * m[2] + p.y * m[5] + p.z * m[8] + m[11]};
      const float reach = std::max(75.f, w.size * 1.6f);
      const bool visible = v.z + reach > 0 && std::fabs(v.x) < reach + (v.z + reach) * camera.centerX / std::fabs(vp.scaleX * camera.numerator) &&
                           std::fabs(v.y) < reach + (v.z + reach) * camera.centerY / std::fabs(vp.scaleY * camera.numerator);
      if (visible || distance < 300 * 300)
        s.nearby.push_back({i, distance, visible});
    }
    std::sort(s.nearby.begin(), s.nearby.end(), [](const Candidate& a, const Candidate& b) {
      if (a.visible != b.visible)
        return a.visible;
      return a.distance != b.distance ? a.distance < b.distance : a.index < b.index;
    });
    const auto deadline = Clock::now() + std::chrono::milliseconds(3);
    bool built = false;
    // Reserve all resident candidates before assigning slots, including those drawn later this frame.
    const auto visibleEnd = std::find_if(s.nearby.begin(), s.nearby.end(), [](const Candidate& c) { return !c.visible; });
    if (visibleEnd - s.nearby.begin() > 64)
      s.nearby.erase(s.nearby.begin() + 64, visibleEnd);
    if (s.nearby.size() > s.slots.size())
      s.nearby.resize(s.slots.size());
    for (const auto& c : s.nearby) {
      auto& w = s.lamps[c.index];
      if (w.slot < 0)
        continue;
      auto& slot = s.slots[w.slot];
      if (slot.used + 1 != s.frame)
        w.fresh = true;
      slot.used = s.frame;
    }
    for (const auto& c : s.nearby) {
      Lamp& w = s.lamps[c.index];
      if (w.stale && (!built || Clock::now() < deadline)) {
        if (w.slot < 0) {
          auto it = std::min_element(s.slots.begin(), s.slots.end(), [](const Slot& a, const Slot& b) { return a.used < b.used; });
          // A nonresident candidate always has a free or unreserved slot in the bounded set.
          if (it->owner >= 0) {
            auto& prev = s.lamps[it->owner];
            prev.slot = -1;
            prev.stale = true;
          }
          w.slot = static_cast<int>(it - s.slots.begin());
          it->owner = c.index;
          it->used = s.frame;
          w.fresh = true;
          w.made = now - (c.visible ? 0.0 : .4);
        }
        auto& planes = s.slots[w.slot].planes;
        if (!planes)
          planes.reset(new PlaneTile);
        BuildOcclusion(*s.world, w, planes->data(), kTilePitch);
        w.mapRevision = ++revision;
        w.stale = false;
        built = true;
      }
      if (w.slot < 0)
        continue;
      if (!c.visible) {
        w.fresh = true;
        continue;
      }
      w.on = std::clamp((night - (all ? 0.f : w.threshold)) / .12f, 0.f, 1.f) * std::min(1.f, static_cast<float>((now - w.made) / .4));
      const double variation = flicker == 0.f ? 0.0 : flicker * (.05 * std::sin(2.3 * now + w.phase) + .03 * std::sin(6.1 * now + 1.7 * w.phase));
      w.level = w.on * brightness * w.brightness * static_cast<float>(.92 + variation);
      s.visible.push_back(c.index);
    }
    if (!s.visible.empty())
      RenderLayer_RequestDepth();
    if (dump) {
      Dump(night);
      dump = false;
    }
  }

  LiveSettings Live() { return {enabled, all, fliesPass, chance, brightness, duskDelay, flicker, flies, flySpeed, flySize}; }

  void SetLive(const LiveSettings& live) {
    all = live.all;
    brightness = live.brightness;
    flicker = live.flicker;
    flySpeed = live.flySpeed;
    flySize = live.flySize;
    if (fliesPass) flies = live.flies;  // the fireflies' pass exists only when they were on at startup
    if (chance != live.chance || duskDelay != live.duskDelay) {
      chance = live.chance;
      duskDelay = live.duskDelay;
      for (Lamp& lamp : scene.lamps) lamp.threshold = Threshold(lamp);
    }
  }

  bool Install() {
    enabled = g_host->SettingBool(kName, "WindowLights");
    if (!enabled)
      return enhanced::GraphicsCore_RegisterWindows({Command, nullptr, nullptr, nullptr});
    flies = static_cast<int>(g_host->SettingInt(kName, "Flies"));
    flySpeed = static_cast<float>(g_host->SettingFloat(kName, "FlySpeed"));
    flySize = static_cast<float>(g_host->SettingFloat(kName, "FlySize"));
    chance = static_cast<float>(g_host->SettingInt(kName, "LightChance")) / 100.f;
    brightness = static_cast<float>(g_host->SettingFloat(kName, "Brightness"));
    duskDelay = static_cast<float>(g_host->SettingFloat(kName, "DuskDelay"));
    flicker = static_cast<float>(g_host->SettingFloat(kName, "Flicker"));
    g_host->Log("%s: chance %.0f%%, brightness %.1f, dusk delay %.1f, flicker %.1f", kName, chance * 100.f, brightness, duskDelay, flicker);
    PrepareWindows();
    fliesPass = flies > 0;
    if (flies && !RenderLayer_AddWorldCallback(DrawFireflies, nullptr)) return false;
    if (!RenderLayer_AddStageCallback(Stage, nullptr)) {
      if (flies) RenderLayer_RemoveWorldCallback(DrawFireflies, nullptr);
      return false;
    }
    if (RenderLayer_AddReleaseCallback(Release, nullptr)) {
      if (RenderLayer_AddPublishCallback(PublishFrame, nullptr)) {
        if (enhanced::GraphicsCore_RegisterWindows({Command, Prepare, Forget, Targets})) return true;
        RenderLayer_RemovePublishCallback(PublishFrame, nullptr);
      }
      RenderLayer_RemoveReleaseCallback(Release, nullptr);
    }
    RenderLayer_RemoveStageCallback(Stage, nullptr);
    if (flies) RenderLayer_RemoveWorldCallback(DrawFireflies, nullptr);
    return false;
  }
}
