// The game side of the grass: once per frame the renderer draws (RenderLayer's publish callback, on the game's thread,
// after the game queued the frame) it reads the camera, the map, the water and the steps, and hands them to the render
// side in one of two slots by the publish index's parity. The stage callback (RenderLayerStage_Opaque: the map's models
// and ground drawn, no sprites yet) reads only the slot of the frame it draws. Run late so shadows see terrain depth,
// not blade edges, and the tufts sample the shaded ground regardless of plugin load order.
// World: the chunks of green ground within the Distance setting of the camera, and a ring of one chunk past it, are
// asked of the chunk cache (GrassMap.cpp builds them off the game's thread, the nearest first, at most kFetchesPerFrame
// asked a frame) and kept until the camera leaves them well behind; each frame lists those in the view's frustum, the
// farthest first, at the same density throughout.
// Profile: the game side's CPU time per frame and the cache's counters, logged every kProfileFrames frames.
#include "Grass.h"

#include "FoliageApi.h"
#include "RenderLayerApi.h"

#include "RoPlugin.h"

#include "Client/Application/Launcher.h"
#include "Client/Mode/CGameMode.h"
#include "Client/Mode/ModeMgr.h"
#include "Contents/Actors/GameActor.h"
#include "Contents/Actors/Pc.h"
#include "Contents/Camera/Camera.h"
#include "Contents/Ground/GroundGeometry.h"
#include "Contents/Jobs/JobId.h"
#include "Contents/World/World.h"
#include "Render/Projection/RenderProjection.h"
#include "Render/Renderer.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstring>
#include <deque>
#include <iterator>
#include <unordered_map>
#include <vector>

namespace grass {
  namespace {
    // Footprints: the characters' feet followed from frame to frame; one that has gone far enough since its last step
    // leaves another, left and right by turns, a little aside of its way.
    struct Step {
      float x, z, born;
    };

    // A foot: the actor it belongs to (its walker's key - an actor's address while it lives) and where it stands.
    struct Foot {
      const void* who;
      vector3d at;
      bool portal = false;
    };

    class Tracker {
    public:
      static constexpr size_t kMax = 64;       // the newest kept
      static constexpr float kStride = 4.5f;   // world units between steps

      void Update(const std::vector<Foot>& feet, float time, float life) {
        for (const Foot& foot : feet) {
          if (foot.portal) continue;
          const vector3d& f = foot.at;
          // Its walker by the actor it is, no search (100 monsters in one spot cost 100 lookups, not 100 x 100).
          // An address taken again by a new actor finds the old one's walker far off: a warp, no trail.
          auto [it, fresh] = walkers_.try_emplace(foot.who, Walker{f.x, f.z, time, false});
          Walker& w = it->second;
          w.seen = time;
          if (fresh) continue;
          const float dx = f.x - w.lastX, dz = f.z - w.lastZ, d2 = dx * dx + dz * dz;
          if (d2 < kStride * kStride) continue;  // most frames: not a stride yet, no square root
          if (d2 > kStride * kStride * 36.0f) {  // a warp, a jump of the camera: no trail across
            w.lastX = f.x;
            w.lastZ = f.z;
            continue;
          }
          const float side = (w.left ? -0.9f : 0.9f) / std::sqrt(d2);
          steps_.push_back({f.x - dz * side, f.z + dx * side, time});
          ++revision_;
          w.left = !w.left;
          w.lastX = f.x;
          w.lastZ = f.z;
        }
        for (auto it = walkers_.begin(); it != walkers_.end();)
          it = time - it->second.seen > 1.0f ? walkers_.erase(it) : std::next(it);
        while (!steps_.empty() && (time - steps_.front().born > life || steps_.size() > kMax)) {
          steps_.pop_front();
          ++revision_;
        }
      }
      const std::deque<Step>& Steps() const { return steps_; }
      // Changes whenever a step is added or dropped.
      unsigned Revision() const { return revision_; }
      void Clear() {
        walkers_.clear();
        if (!steps_.empty()) ++revision_;
        steps_.clear();
      }

    private:
      struct Walker {
        float lastX, lastZ, seen;  // its last step; when it was last seen
        bool left;
      };
      std::unordered_map<const void*, Walker> walkers_;
      std::deque<Step> steps_;
      unsigned revision_ = 0;
    };

    float AgeOf(const Step& s, float now, float life) {
      return life > 0.0f ? std::clamp((now - s.born) / life, 0.0f, 1.0f) : 1.0f;
    }

    std::uint8_t Byte(float v) {  // -1..1 as 128 + round(v * 127), away from zero
      const float s = std::clamp(v, -1.0f, 1.0f) * 127.0f;
      return static_cast<std::uint8_t>(128 + static_cast<int>(s < 0.0f ? s - 0.5f : s + 0.5f));
    }

    // The steps' hold over the grid around them: how far each spot's blades are pushed aside (x, z) and the share of
    // their height left. A step pushes within sqrt(12) units.
    // The texel buffers built so far: one no frame still holds (only this list owns it) is written again, never one
    // a published frame or the render side may read.
    std::shared_ptr<std::vector<std::uint8_t>> FreeTexels(std::vector<std::shared_ptr<std::vector<std::uint8_t>>>& pool, size_t size) {
      for (auto& texels : pool)
        if (texels.use_count() == 1) return texels;
      pool.push_back(std::make_shared<std::vector<std::uint8_t>>(size));
      return pool.back();
    }

    void BuildTrample(const std::deque<Step>& steps, const std::vector<Foot>& feet, const vector3d& target, float now, float life,
                      TrampleGrid& out, std::vector<float>& sums, std::vector<std::shared_ptr<std::vector<std::uint8_t>>>& pool) {
      constexpr float kReach = 3.4641016f;
      constexpr float kStandReach = 1.35f;
      constexpr float kNearActors2 = 48.0f * 48.0f;
      constexpr int n = TrampleGrid::kSide;
      out.texels.reset();
      float x0 = 0, z0 = 0, x1 = 0, z1 = 0;
      bool any = false;
      for (const Step& s : steps) {
        if (AgeOf(s, now, life) >= 1.0f) continue;
        x0 = any ? std::min(x0, s.x) : s.x;
        x1 = any ? std::max(x1, s.x) : s.x;
        z0 = any ? std::min(z0, s.z) : s.z;
        z1 = any ? std::max(z1, s.z) : s.z;
        any = true;
      }
      for (const Foot& f : feet) {
        const float dx = f.at.x - target.x, dz = f.at.z - target.z;
        if (!f.portal && dx * dx + dz * dz > kNearActors2) continue;
        x0 = any ? std::min(x0, f.at.x) : f.at.x;
        x1 = any ? std::max(x1, f.at.x) : f.at.x;
        z0 = any ? std::min(z0, f.at.z) : f.at.z;
        z1 = any ? std::max(z1, f.at.z) : f.at.z;
        any = true;
      }
      if (!any) return;
      constexpr float kPortalReach = 10.0f;
      const float span = std::max(x1 - x0, z1 - z0) + 2.0f * kPortalReach;
      out.cell = std::max(0.5f, span / static_cast<float>(n - 4));
      out.originX = 0.5f * (x0 + x1) - 0.5f * n * out.cell;
      out.originZ = 0.5f * (z0 + z1) - 0.5f * n * out.cell;
      sums.assign(static_cast<size_t>(n) * n * 3, 0.0f);
      for (size_t i = 2; i < sums.size(); i += 3) sums[i] = 1.0f;
      const float reach = kReach + out.cell;
      for (const Step& s : steps) {
        const float age = AgeOf(s, now, life);
        if (age >= 1.0f) continue;
        const int ix0 = std::max(0, static_cast<int>(std::floor((s.x - reach - out.originX) / out.cell)));
        const int ix1 = std::min(n - 1, static_cast<int>(std::ceil((s.x + reach - out.originX) / out.cell)));
        const int iz0 = std::max(0, static_cast<int>(std::floor((s.z - reach - out.originZ) / out.cell)));
        const int iz1 = std::min(n - 1, static_cast<int>(std::ceil((s.z + reach - out.originZ) / out.cell)));
        for (int iz = iz0; iz <= iz1; ++iz)
          for (int ix = ix0; ix <= ix1; ++ix) {
            float* t = &sums[(static_cast<size_t>(iz) * n + ix) * 3];
            const float dx = out.originX + (ix + 0.5f) * out.cell - s.x, dz = out.originZ + (iz + 0.5f) * out.cell - s.z;
            const float dd = dx * dx + dz * dz;
            if (dd < 12.0f && dd > 1e-4f) {
              const float k = (1.0f - age) * (1.0f - dd / 12.0f) / std::sqrt(dd);
              t[0] += dx * k;
              t[1] += dz * k;
            }
            t[2] *= 1.0f + (std::clamp(dd / 9.0f, 0.0f, 1.0f) - 1.0f) * (1.0f - age);
          }
      }
      // Standing sole & ground-shadow clearance: flatten blades right beneath shadow-casting soles so the game's
      // round shadow never Z-fights/flashes while surrounding blades still stand in front of the boots.
      for (const Foot& f : feet) {
        const float radius = f.portal ? kPortalReach : kStandReach;
        const float sReach = radius + out.cell;
        const float tx = f.at.x - target.x, tz = f.at.z - target.z;
        if (!f.portal && tx * tx + tz * tz > kNearActors2) continue;
        const int ix0 = std::max(0, static_cast<int>(std::floor((f.at.x - sReach - out.originX) / out.cell)));
        const int ix1 = std::min(n - 1, static_cast<int>(std::ceil((f.at.x + sReach - out.originX) / out.cell)));
        const int iz0 = std::max(0, static_cast<int>(std::floor((f.at.z - sReach - out.originZ) / out.cell)));
        const int iz1 = std::min(n - 1, static_cast<int>(std::ceil((f.at.z + sReach - out.originZ) / out.cell)));
        for (int iz = iz0; iz <= iz1; ++iz)
          for (int ix = ix0; ix <= ix1; ++ix) {
            float* t = &sums[(static_cast<size_t>(iz) * n + ix) * 3];
            const float dx = out.originX + (ix + 0.5f) * out.cell - f.at.x, dz = out.originZ + (iz + 0.5f) * out.cell - f.at.z;
            const float dd = dx * dx + dz * dz;
            if (dd >= radius * radius) continue;
            const float d = std::sqrt(dd);
            if (f.portal) {
              // Keep the luminous disc open, with a two-unit transition to full height.
              t[2] = std::min(t[2], std::max(0.0f, 1.0f - (radius - d) * 0.5f));
              continue;
            }
            if (d > 0.01f) {
              const float k = 0.65f * (1.0f - d / kStandReach) / d;
              t[0] += dx * k;
              t[1] += dz * k;
            }
            const float ramp = std::clamp((d - 0.65f) / (kStandReach - 0.65f), 0.0f, 1.0f);
            t[2] *= ramp;
          }
      }
      auto texels = FreeTexels(pool, static_cast<size_t>(n) * n * 4);
      for (size_t i = 0, j = 0; i < sums.size(); i += 3, j += 4) {
        (*texels)[j] = Byte(0.5f * sums[i]);
        (*texels)[j + 1] = Byte(0.5f * sums[i + 1]);
        (*texels)[j + 2] = Byte(sums[i + 2]);
        (*texels)[j + 3] = 128;
      }
      out.texels = std::move(texels);
    }


    struct Building {
      Tracker tracker;
      std::vector<Foot> feet, trampleFeet;
      std::vector<float> sums;
      std::vector<std::shared_ptr<std::vector<std::uint8_t>>> texels;  // BuildTrample's buffers, reused
      const GroundGeometry* waterGround = nullptr;
      float waterTop = 1e9f;
      TrampleGrid lastTrample;   // the steps' grid last built, and its revision
      unsigned trampleSteps = 0;  // the tracker's revision it was built from
      float trampleBuilt = 0.0f;  // and when
    } g_building;

    bool FeetMoved(const std::vector<Foot>& prev, const std::vector<Foot>& cur, const vector3d& target) {
      constexpr float kNear2 = 48.0f * 48.0f;
      size_t count = 0;
      for (const Foot& f : cur) {
        const float dx = f.at.x - target.x, dz = f.at.z - target.z;
        if (!f.portal && dx * dx + dz * dz > kNear2) continue;
        if (count >= prev.size() || prev[count].who != f.who || prev[count].portal != f.portal ||
            std::fabs(prev[count].at.x - f.at.x) > 0.30f || std::fabs(prev[count].at.z - f.at.z) > 0.30f)
          return true;
        ++count;
      }
      return count != prev.size();
    }
    constexpr float kFadeSteps = 64.0f;

    // The highest the map's water comes (its level less its waves; up is -y), when some ground lies under it (the
    // game draws a water cell only there); none: far below.
    float WaterTop(const GroundGeometry& ground) {
      float top = 1e9f;
      for (const GroundWater& water : ground.waterSurfaces) top = std::min(top, water.parameters.level - std::fabs(water.parameters.height));
      if (top >= 1e9f) return top;
      for (const GroundCell& cell : ground.cells) {
        if (!cell.top) continue;
        for (const GroundVertex& v : cell.top->vertices)
          if (v.position[1] > top) return top;
      }
      return 1e9f;
    }

    GrassFrame g_published[2];

    // The steps' life: the footprints' (dust 0.9 s, snow 25 s, sand 14 s).
    float StepLife(const FoliagePlace& place) {
      return place.snow ? 25.0f : place.sand ? 14.0f : 0.9f;
    }

    // World: the chunks kept, by column + row * across.
    struct Residency {
      const GroundGeometry* ground = nullptr;
      const GroundCell* cells = nullptr;
      float waterTop = 0.0f;
      float flowers = 0.0f;
      std::unordered_map<int, std::shared_ptr<const GrassChunk>> chunks;  // null: built, no blades
      std::shared_ptr<const std::vector<std::shared_ptr<const GrassChunk>>> list;
      unsigned revision = 0;
      bool changed = true;
      float cx = 0, cz = 0, reach = 0;
      std::vector<std::pair<float, int>> wanted;
      std::vector<std::pair<float, ChunkDraw>> draws;
    } g_residency;
    bool g_rebuild;

    constexpr size_t kFetchesPerFrame = 64;  // the nearest missing chunks asked of the cache a frame
    constexpr float kPrefetchRing = 1.0f;    // chunks asked past the reach

    // Profile: the game side's time in each part, summed over kProfileFrames frames.
    constexpr unsigned kProfileFrames = 600;
    struct Profile {
      using Clock = std::chrono::steady_clock;
      enum Part { Total, Trample, Residency, Visible, Count };
      double seconds[Count] = {};
      double worst = 0.0;
      unsigned frames = 0;
      size_t resident = 0, draws = 0;
    } g_profile;

    // Times a part while profiling (nothing read off the clock otherwise).
    class Timed {
    public:
      explicit Timed(Profile::Part part) : part_(part) {
        if (g_settings.profile) start_ = Profile::Clock::now();
      }
      ~Timed() {
        if (!g_settings.profile) return;
        const double s = std::chrono::duration<double>(Profile::Clock::now() - start_).count();
        g_profile.seconds[part_] += s;
        if (part_ == Profile::Total) g_profile.worst = std::max(g_profile.worst, s);
      }
      Timed(const Timed&) = delete;
      Timed& operator=(const Timed&) = delete;

    private:
      Profile::Part part_;
      Profile::Clock::time_point start_{};
    };

    void ProfileFrame() {
      if (!g_settings.profile || ++g_profile.frames < kProfileFrames) return;
      const double ms = 1000.0 / g_profile.frames;
      const GrassCacheStats s = GrassMapStats();
      g_host->Log("%s: profile %u frames: %.3f ms a frame (worst %.3f; trample %.3f, chunks %.3f of which visible %.3f), %zu chunks kept, "
                  "%zu drawn; cache %llu hits, %llu misses, %llu from disk, %llu built, %llu dropped, %zu queued, %zu building, %.1f MiB",
                  kName, g_profile.frames, g_profile.seconds[Profile::Total] * ms, g_profile.worst * 1000.0,
                  g_profile.seconds[Profile::Trample] * ms, g_profile.seconds[Profile::Residency] * ms,
                  g_profile.seconds[Profile::Visible] * ms, g_profile.resident / g_profile.frames, g_profile.draws / g_profile.frames,
                  static_cast<unsigned long long>(s.hits), static_cast<unsigned long long>(s.misses),
                  static_cast<unsigned long long>(s.diskHits), static_cast<unsigned long long>(s.built),
                  static_cast<unsigned long long>(s.dropped), s.queued, s.inFlight, s.memoryBytes / (1024.0 * 1024.0));
      g_profile = Profile{};
    }

    // Transform the five clip planes once per view. A box is outside only when even its
    // most positive corner fails a plane. The near plane also supplies the draw sort key.
    struct GrassFrustum {
      struct Plane {
        float x, y, z, w;
        float Maximum(const float* box) const {
          return x * box[x >= 0 ? 3 : 0] + y * box[y >= 0 ? 4 : 1] + z * box[z >= 0 ? 5 : 2] + w;
        }
      } depth, sides[4];
      float nearZ;

      GrassFrustum() = default;
      explicit GrassFrustum(const GrassFrame& f) : nearZ(f.nearZ) {
        const float* m = f.fromWorld;
        depth = {m[2], m[5], m[8], m[11]};
        const float margin = 0.1f * f.gameWidth;
        auto side = [&](int axis, float scale, float offset) {
          return Plane{scale * m[axis] + offset * depth.x, scale * m[axis + 3] + offset * depth.y,
                       scale * m[axis + 6] + offset * depth.z, scale * m[axis + 9] + offset * depth.w};
        };
        sides[0] = side(0, f.f0, f.cx + margin);
        sides[1] = side(0, -f.f0, f.gameWidth + margin - f.cx);
        sides[2] = side(1, f.f1, f.cy + margin);
        sides[3] = side(1, -f.f1, f.gameHeight + margin - f.cy);
      }

      bool InView(const float* box, float& farthest) const {
        farthest = depth.Maximum(box);
        if (farthest < nearZ) return false;
        for (const Plane& plane : sides)
          if (plane.Maximum(box) < 0.0f) return false;
        return true;
      }
    };

    // Outside a grassy map: let go of the chunks and the map (a later map may reuse its memory).
    void ForgetResidency() {
      g_building.waterGround = nullptr;
      g_residency.chunks.clear();
      g_residency.list.reset();
      g_residency.ground = nullptr;
      g_residency.cells = nullptr;
      g_residency.changed = true;
      GrassMapUse(nullptr, 0.0f);
    }

    // Keeps the chunks about the camera, then lists those in view.
    void PublishWorld(GrassFrame& out, const GroundGeometry& ground, const vector3d& target, float flowers) {
      Residency& r = g_residency;
      Timed timedResidency(Profile::Residency);
      if (g_rebuild || r.ground != &ground || r.cells != ground.cells.data() || r.waterTop != out.waterTop || r.flowers != flowers) {
        g_rebuild = false;
        r.flowers = flowers;
        r.ground = &ground;
        r.cells = ground.cells.data();
        r.waterTop = out.waterTop;
        GrassMapUse(&ground, out.waterTop);
        r.chunks.clear();
        r.changed = true;
      }
      const float cx = (target.x / ground.cellSize + ground.width / 2) / kChunkCells, cz = (target.z / ground.cellSize + ground.height / 2) / kChunkCells;
      const float reach = static_cast<float>(g_settings.distance) / kChunkCells;
      // Only a completed search is reusable: pending worker requests still need collecting.
      if (r.changed || !r.wanted.empty() || cx != r.cx || cz != r.cz || reach != r.reach) {
        r.cx = cx;
        r.cz = cz;
        r.reach = reach;
        const int across = GrassMapAcross(), down = GrassMapDown();
        const float ask = reach + 0.75f + kPrefetchRing;
        const float retain = ask + reach * 0.25f;
        // Leave the chunks well behind.
        for (auto it = r.chunks.begin(); it != r.chunks.end();) {
          const float dx = it->first % across + 0.5f - cx, dz = it->first / across + 0.5f - cz;
          if (dx * dx + dz * dz > retain * retain) {
            it = r.chunks.erase(it);
            r.changed = true;
          } else {
            ++it;
          }
        }
        // Ask the cache for the nearest missing ones, the reach's and a ring past it; those it has are kept at once,
        // the rest it builds by these frames' priorities (a request not asked again is dropped from its queue).
        r.wanted.clear();
        float box[6];
        const int c0 = std::max(0, static_cast<int>(cx - ask - 1.0f)), c1 = std::min(across - 1, static_cast<int>(cx + ask + 1.0f));
        const int r0 = std::max(0, static_cast<int>(cz - ask - 1.0f)), r1 = std::min(down - 1, static_cast<int>(cz + ask + 1.0f));
        for (int row = r0; row <= r1; ++row)
          for (int column = c0; column <= c1; ++column) {
            const float dx = column + 0.5f - cx, dz = row + 0.5f - cz, d2 = dx * dx + dz * dz;
            if (d2 > ask * ask || r.chunks.count(column + row * across) || !GrassMapChunk(column, row, box)) continue;
            r.wanted.emplace_back(d2, column + row * across);
          }
        GrassMapPrefetchBegin();
        if (!r.wanted.empty()) {
          const size_t n = std::min(r.wanted.size(), kFetchesPerFrame);
          std::partial_sort(r.wanted.begin(), r.wanted.begin() + n, r.wanted.end());
          std::shared_ptr<const GrassChunk> chunk;
          for (size_t i = 0; i < n; ++i) {
            const int key = r.wanted[i].second;
            if (!GrassMapFetch(key % across, key / across, flowers, g_settings.amount, r.wanted[i].first, chunk)) continue;
            r.chunks.emplace(key, std::move(chunk));
            r.changed = true;
          }
        }
        GrassMapPrefetchEnd();
      }
      if (r.changed || !r.list) {
        r.changed = false;
        auto list = std::make_shared<std::vector<std::shared_ptr<const GrassChunk>>>();
        for (const auto& entry : r.chunks)
          if (entry.second) list->push_back(entry.second);
        r.list = std::move(list);
        ++r.revision;
      }
      out.resident = r.list;
      const bool sameResident = out.residentRevision == r.revision;
      out.residentRevision = r.revision;
      // In view: farthest first. Only the explicit Thin option reduces density.
      Timed timedVisible(Profile::Visible);
      out.target[0] = target.x;
      out.target[1] = target.z;
      out.reach = static_cast<float>(g_settings.distance) * ground.cellSize;
      const auto& list = *r.list;
      // Each publication slot owns its draw list. Wind, time and actors only
      // affect shaders, not chunk visibility or the ordering of transparent tips.
      const GrassFrustum frustum(out);
      struct VisibilityKey {
        GrassFrustum frustum;
        float x, z, reach, keep;
      };
      static_assert(sizeof(VisibilityKey) == 25 * sizeof(float));
      static VisibilityKey previous[2]{};
      const VisibilityKey key{frustum, target.x, target.z, out.reach, out.keep};
      auto& last = previous[&out - g_published];
      if (sameResident && std::memcmp(&key, &last, sizeof(key)) == 0) {
        if (g_settings.profile) {
          g_profile.resident += list.size();
          g_profile.draws += out.draws.size();
        }
        return;
      }
      last = key;
      r.draws.clear();
      for (std::uint32_t i = 0; i < list.size(); ++i) {
        const GrassChunk& chunk = *list[i];
        float farthest;
        if (!frustum.InView(chunk.box, farthest)) continue;
        const float dx = std::max({chunk.box[0] - target.x, 0.0f, target.x - chunk.box[3]});
        const float dz = std::max({chunk.box[2] - target.z, 0.0f, target.z - chunk.box[5]});
        const float distanceSq = dx * dx + dz * dz;
        if (distanceSq > out.reach * out.reach) continue;
        const size_t tufts = out.thin ? static_cast<size_t>(std::upper_bound(chunk.keys.begin(), chunk.keys.end(), 1.25f * out.keep) - chunk.keys.begin())
                                      : chunk.vertices.size();
        if (!tufts) continue;
        r.draws.push_back({farthest, {i, static_cast<std::uint32_t>(tufts), distanceSq > kEdgeReach * kEdgeReach}});
      }
      std::sort(r.draws.begin(), r.draws.end(), [](const auto& a, const auto& b) { return a.first > b.first; });
      out.draws.clear();
      for (const auto& d : r.draws) out.draws.push_back(d.second);
      if (g_settings.profile) {
        g_profile.resident += list.size();
        g_profile.draws += out.draws.size();
      }
    }

    // Loading dialogs can publish UI-only frames while the old scene is still alive.
    // Consume the view's spatial collection once; retained world replays skip it.
    const WorldViewSpatial* collected;
    decltype(&WorldViewSpatial::Collect) collect;
    struct SpatialHook : WorldViewSpatial {
      void CollectDetour(float horizontal, float vertical, const float* matrix, WorldSpatialTree& root) {
        (this->*collect)(horizontal, vertical, matrix, root);
        collected = this;
      }
    };

    void PublishFrame();

    void Publish(void*) {
      {
        Timed timed(Profile::Total);
        PublishFrame();
      }
      ProfileFrame();
    }

    void PublishFrame() {
      GrassFrame& out = g_published[RenderLayer_PublishIndex() & 1];
      out.valid = false;
      out.resident.reset();
      const auto* submitted = collected;
      collected = nullptr;
      CGameMode* mode = g_modeMgr.GetGameMode();
      CWorld* world = mode ? mode->scene : nullptr;
      const CView* view = mode ? mode->camera : nullptr;
      if (!g_settings.shown || !g_settings.amount || !world || !view || !world->ground || !g_renderer ||
          !RenderLayer_Active() || !Foliage_GrassGrows()) {
        g_building.trampleFeet.clear();
        g_building.tracker.Clear();
        ForgetResidency();
        return;
      }
      if (submitted != &view->spatial && !RenderLayer_ReplayingWorld()) return;
      const GroundGeometry& ground = *world->ground;
      if (ground.width <= 0 || ground.height <= 0 || ground.cellSize <= 0.0f || ground.cells.size() != static_cast<size_t>(ground.width) * ground.height) {
        ForgetResidency();
        return;
      }
      const RendererViewport& vp = g_renderer->viewport;
      if (vp.width <= 0 || vp.height <= 0) return;
      std::copy_n(view->frame.view.values, 12, out.fromWorld);
      out.f0 = g_projectionDepthNumerator * vp.scaleX;
      out.f1 = g_projectionDepthNumerator * vp.scaleY;
      out.cx = static_cast<float>(vp.centerX);
      out.cy = static_cast<float>(vp.centerY);
      out.nearZ = g_projectionDepthOffset;
      out.farScale = 1.0067114f * g_projectionDepthNumerator;
      out.gameWidth = vp.width;
      out.gameHeight = vp.height;
      out.thin = g_settings.thin;
      out.keep = g_settings.thin ? 0.5f : 1.0f;
      out.time = Foliage_ShaderTime();
      const FoliagePlace place = Foliage_Place(false);
      out.flowers = g_settings.flowers && place.flowers >= 0 ? 0.22f : 0.0f;
      out.palette = std::max(place.flowers, 0);
      out.wind[0] = out.wind[1] = 0.0f;
      if (Foliage_SharedWind()) {
        const FoliageWind wind = Foliage_WindAt(out.time);
        out.wind[0] = wind.x * wind.strength;
        out.wind[1] = wind.z * wind.strength;
      }
      if (g_building.waterGround != &ground) {
        g_building.waterGround = &ground;
        g_building.waterTop = WaterTop(ground);
      }
      out.waterTop = g_building.waterTop;

      // The steps: the player and every visible actor that casts a round shadow (characters, NPCs and monsters).
      const float now = static_cast<float>(Foliage_Seconds());
      const float life = StepLife(place);
      auto& feet = g_building.feet;
      feet.clear();
      if (world->player && world->player->render.visible && world->player->render.shadowVisible)
        feet.push_back({world->player, world->player->placement.position});
      for (CGameActor* actor : world->actors) {
        if (!actor) continue;
        // EF_WARPZONE2 is visible even though its owning NPC has no visible sprite.
        const bool portal = actor->GetEffectiveJob(-1) == JT_WARPNPC;
        if (portal || (actor->render.visible && actor->render.shadowVisible && feet.size() < 256))
          feet.push_back({actor, actor->placement.position, portal});
      }
      const vector3d& target = view->camera.target;
      if (life > 0.0f) g_building.tracker.Update(feet, now, life);
      // The steps' grid rebuilt only when a step came/went, a standing actor moved noticeably, or steps fade
      // (a byte's fade is 1/127 of it: steps of under 2 %, unseen) - not every frame.
      TrampleGrid& grid = g_building.lastTrample;
      const std::deque<Step>& steps = g_building.tracker.Steps();
      const unsigned stepsSeen = g_building.tracker.Revision();
      const bool fading = !steps.empty() && grid.texels && now - g_building.trampleBuilt >= life / kFadeSteps;
      if (stepsSeen != g_building.trampleSteps || fading || FeetMoved(g_building.trampleFeet, feet, target)) {
        Timed timed(Profile::Trample);
        g_building.trampleSteps = stepsSeen;
        g_building.trampleBuilt = now;
        g_building.trampleFeet.clear();
        for (const Foot& f : feet) {
          const float dx = f.at.x - target.x, dz = f.at.z - target.z;
          if (f.portal || dx * dx + dz * dz <= 48.0f * 48.0f) g_building.trampleFeet.push_back(f);
        }
        BuildTrample(steps, g_building.trampleFeet, target, now, life, grid, g_building.sums, g_building.texels);
        ++grid.revision;
      }
      out.trample = grid;  // the texels shared, not copied

      PublishWorld(out, ground, target, out.flowers);
      out.diagnostic = g_settings.diagnostic;
      out.valid = true;
      RenderLayer_RequestDepth();
    }

    void Stage(const RenderLayerFrame& frame, RenderLayerStage stage, void*) {
      const GrassFrame& in = g_published[frame.publishedIndex & 1];
      if (!in.valid || stage != RenderLayerStage_Opaque) return;
      DrawGrassWorld(frame, in);
    }

    void (CGameMode::*g_end)();
    struct ModeHook : CGameMode {
      void EndDetour() {
        collected = nullptr;
        ForgetResidency();
        g_building.trampleFeet.clear();
        g_building.tracker.Clear();
        (this->*g_end)();
      }
    };

    void (*g_shutdownManagers)();
    void Shutdown() {
      ForgetResidency();
      GrassMapShutdown();
      g_shutdownManagers();
    }

    void Release(reshade::api::device* device, void*) {
      ReleaseGrassWorld(device);
    }
  }

  void RebuildGrass() { g_rebuild = true; }


  bool InstallGrass(const RoHostApi* host) {
    if (!ro::Hook(host, &ShutdownManagers, &Shutdown, g_shutdownManagers, kName) ||
        !ro::Hook(host, &WorldViewSpatial::Collect, &SpatialHook::CollectDetour, collect, kName) ||
        !ro::HookVirtual<&CGameMode::End>(host, &ModeHook::EndDetour, g_end, kName))
      return false;
    RenderLayer_SetStageDemand(&Stage, [](unsigned published, unsigned stage) {
      return stage == RenderLayerStage_Opaque && g_published[published & 1].valid;
    });
    PrepareGrassWorld();
    return RenderLayer_AddPublishCallback(&Publish, nullptr) && RenderLayer_AddLateStageCallback(&Stage, nullptr) &&
           RenderLayer_AddReleaseCallback(&Release, nullptr);
  }
}
