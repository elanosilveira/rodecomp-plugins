#include "Wake.h"

#include "PointerTable.h"
#include "Water.h"

#include "GraphicsCoreApi.h"
#include "RoPlugin.h"

#include "Client/Mode/CGameMode.h"
#include "Client/Mode/ModeMgr.h"
#include "Client/Mode/ModeMessage.h"
#include "Contents/Actors/GameActor.h"
#include "Contents/Actors/Pc.h"
#include "Contents/Ground/GroundGeometry.h"
#include "Contents/Models/ModelActor.h"
#include "Contents/World/World.h"
#include "Resource/ResourceMgr.h"
#include "Render/Renderer.h"
#include "Resource/World/WorldResource.h"
#include "Utility/Math/AffineMatrix.h"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <unordered_map>
#include <windows.h>

namespace enhanced {
  namespace {
    constexpr int N = kWakeSize;
    constexpr int kPad = 4;              // the kernel's reach, in samples
    constexpr int kStride = N + 2 * kPad;
    constexpr float kStep = 1.0f / 30.0f;
    // In samples: heights are kept in samples too, so a slope is a plain difference. g = 49 world units / s^2.
    constexpr float kGravity = 49.0f / kWakeCell;
    constexpr float kDamping = 0.8f;     // per second: a ring fades over a few seconds, as on calm water
    constexpr float kChurnLife = 1.2f;   // seconds for churned water to settle by 1/e

    // iWave's kernel G(r) = sum q^2 exp(-q^2) J0(q r) / G0, sampled on the grid out to r = 4.6 (Tessendorf 2004,
    // section 3; computed with dq = 0.001 to q = 10). By |dx|, |dy|; the taps past the radius are zero.
    struct Tap { int x, y; float weight; };
    constexpr Tap kHalfTaps[] = {
      {0, 0, 1.000000f}, {1, 0, 0.678277f}, {1, 1, 0.444565f}, {2, 0, 0.156421f}, {2, 1, 0.072258f},
      {2, 2, -0.049939f}, {3, 0, -0.065327f}, {3, 1, -0.073775f}, {3, 2, -0.075938f}, {3, 3, -0.055537f},
      {4, 0, -0.064448f}, {4, 1, -0.059965f}, {4, 2, -0.047263f},
    };

    struct Kernel {
      int offset[81];
      float weight[81];
      int count = 0;
      Kernel() {
        for (int dy = -kPad; dy <= kPad; ++dy)
          for (int dx = -kPad; dx <= kPad; ++dx) {
            const int a = std::max(std::abs(dx), std::abs(dy)), b = std::min(std::abs(dx), std::abs(dy));
            for (const Tap& tap : kHalfTaps)
              if (tap.x == a && tap.y == b) {
                offset[count] = dy * kStride + dx;
                weight[count++] = tap.weight;
              }
          }
      }
    };
    const Kernel kKernel;

    struct Grid {
      std::vector<float> height = std::vector<float>(kStride * kStride);
      std::vector<float> previous = std::vector<float>(kStride * kStride);
      std::vector<float> churn = std::vector<float>(N * N);
      std::vector<float> vertical = std::vector<float>(N * N);
      int cellX = 0, cellZ = 0;  // world sample of the grid's first corner
      bool placed = false, active = false;
      double carried = 0.0;      // simulated time owed
      LARGE_INTEGER last = {};
      unsigned revision = 0;
    } g_grid;

    float& At(std::vector<float>& field, int x, int z) { return field[(z + kPad) * kStride + x + kPad]; }

    // Moves the grid by whole samples to keep `x`, `z` (world) at its centre; the water it leaves is forgotten.
    void Follow(float x, float z) {
      const int cellX = static_cast<int>(std::floor(x / kWakeCell)) - N / 2;
      const int cellZ = static_cast<int>(std::floor(z / kWakeCell)) - N / 2;
      if (g_grid.placed && cellX == g_grid.cellX && cellZ == g_grid.cellZ) return;
      const int dx = cellX - g_grid.cellX, dz = cellZ - g_grid.cellZ;
      const bool keep = g_grid.placed && g_grid.active && std::abs(dx) < N && std::abs(dz) < N;
      g_grid.cellX = cellX;
      g_grid.cellZ = cellZ;
      g_grid.placed = true;
      if (!keep) {
        std::fill(g_grid.height.begin(), g_grid.height.end(), 0.0f);
        std::fill(g_grid.previous.begin(), g_grid.previous.end(), 0.0f);
        std::fill(g_grid.churn.begin(), g_grid.churn.end(), 0.0f);
        return;
      }
      static std::vector<float> scratch;
      const auto shift = [&](std::vector<float>& field, bool padded) {
        scratch.assign(field.size(), 0.0f);
        const int stride = padded ? kStride : N, pad = padded ? kPad : 0;
        for (int z = 0; z < N; ++z) {
          const int from = z + dz;
          if (from < 0 || from >= N) continue;
          for (int x = 0; x < N; ++x) {
            const int fromX = x + dx;
            if (fromX >= 0 && fromX < N) scratch[(z + pad) * stride + x + pad] = field[(from + pad) * stride + fromX + pad];
          }
        }
        field.swap(scratch);
      };
      shift(g_grid.height, true);
      shift(g_grid.previous, true);
      shift(g_grid.churn, false);
    }

    // Adds amount * exp(-r^2 / 2 sigma^2) around world x, z; sigma in samples.
    void Stamp(std::vector<float>& field, bool padded, float x, float z, float sigma, float amount) {
      const float u = x / kWakeCell - g_grid.cellX - 0.5f, v = z / kWakeCell - g_grid.cellZ - 0.5f;
      const int reach = static_cast<int>(std::ceil(sigma * 3.0f));
      const int x0 = std::max(static_cast<int>(u) - reach, 2), x1 = std::min(static_cast<int>(u) + reach, N - 3);
      const int z0 = std::max(static_cast<int>(v) - reach, 2), z1 = std::min(static_cast<int>(v) + reach, N - 3);
      if (x0 > x1 || z0 > z1) return;  // outside the patch around the player
      const float spread = -0.5f / (sigma * sigma);
      for (int j = z0; j <= z1; ++j)
        for (int i = x0; i <= x1; ++i) {
          const float r2 = (i - u) * (i - u) + (j - v) * (j - v);
          float& cell = padded ? At(field, i, j) : field[j * N + i];
          cell += amount * std::exp(r2 * spread);
        }
      g_grid.active = true;
    }

    // One step of iWave: h' = (h (2 - a dt) - h_prev - g dt^2 (G * h)) / (1 + a dt). The last 8 samples towards
    // each edge absorb what reaches them, so the grid's edge sends nothing back.
    float Advance() {
      auto& h = g_grid.height;
      auto& vd = g_grid.vertical;
      // Row by row, so the row being summed stays in L1; each sample still adds the taps in kernel order.
      for (int z = 0; z < N; ++z) {
        float* out = vd.data() + z * N;
        const float* row = h.data() + (z + kPad) * kStride + kPad;
        std::fill(out, out + N, 0.0f);
        for (int t = 0; t < kKernel.count; ++t) {
          const float w = kKernel.weight[t];
          const float* source = row + kKernel.offset[t];
          for (int x = 0; x < N; ++x) out[x] += w * source[x];
        }
      }
      const float keep = 2.0f - kDamping * kStep, divide = 1.0f / (1.0f + kDamping * kStep);
      const float pull = kGravity * kStep * kStep;
      float largest = 0.0f;
      for (int z = 0; z < N; ++z) {
        const int edgeZ = std::min(z, N - 1 - z);
        float* now = h.data() + (z + kPad) * kStride + kPad;
        float* before = g_grid.previous.data() + (z + kPad) * kStride + kPad;
        const float* v = vd.data() + z * N;
        for (int x = 0; x < N; ++x) {
          float next = (now[x] * keep - before[x] - pull * v[x]) * divide;
          const int edge = std::min(edgeZ, std::min(x, N - 1 - x));
          if (edge < 8) {
            const float absorb = 0.86f + 0.0175f * edge;
            next *= absorb;
            now[x] *= absorb;
          }
          before[x] = now[x];
          now[x] = next;
          largest = std::max(largest, std::abs(next));
        }
      }
      const float settle = std::exp(-kStep / kChurnLife);
      float foam = 0.0f;
      for (float& c : g_grid.churn) {
        c *= settle;
        foam = std::max(foam, c);
      }
      return std::max(largest, foam);
    }

    unsigned char Byte(float value) { return static_cast<unsigned char>(std::clamp(value, 0.0f, 255.0f) + 0.5f); }

    // ---- What stirs the water --------------------------------------------------------------------------------------

    struct Tracked {
      float x, z;
      bool wet;
      unsigned seen;
      float idle;  // seconds standing still in water
    };
    std::unordered_map<const CGameActor*, Tracked> g_actors;
    unsigned g_pass;

    struct Bob { float x, z, sigma, velocity; };
    std::vector<Bob> g_bobs;   // floating models drawn since the last publish
    float g_floating = 0.0f;   // the panel's amounts, eased (0..2): boats, sea plants
    float g_swaying = 0.0f;

    const GroundGeometry* Ground() {
      CGameMode* mode = g_modeMgr.GetGameMode();
      return mode && mode->scene ? mode->scene->ground : nullptr;
    }

    bool CellOf(const GroundGeometry& ground, float x, float z, int& column, int& row) {
      column = static_cast<int>(std::floor(x / ground.cellSize + ground.width / 2));
      row = static_cast<int>(std::floor(z / ground.cellSize + ground.height / 2));
      return column >= 0 && row >= 0 && column < ground.width && row < ground.height;
    }

    // World y grows downwards: the bed is deeper than the water where its y is larger.
    bool WaterAt(const GroundGeometry& ground, float x, float z, float& level, float& bed) {
      int column, row;
      if (!CellOf(ground, x, z, column, row)) return false;
      const GroundCell& cell = ground.cells[row * ground.width + column];
      level = ground.WaterLevel(column, row);
      bed = (cell.heights[0] + cell.heights[1] + cell.heights[2] + cell.heights[3]) * 0.25f;
      return bed > level;
    }

    void Stir(const CGameActor& actor, const GroundGeometry& ground, float dt, float amount) {
      Tracked& track = g_actors[&actor];
      if (track.seen == g_pass) return;  // the player can be listed twice
      const bool known = track.seen == g_pass - 1;
      track.seen = g_pass;
      const vector3d& p = actor.placement.position;
      float level, bed;
      const bool wet = WaterAt(ground, p.x, p.z, level, bed) && p.y > level + 0.2f;
      const float moved = known ? std::hypot(p.x - track.x, p.z - track.z) : 0.0f;
      const bool entering = known && wet && !track.wet;
      track.x = p.x;
      track.z = p.z;
      track.wet = wet;
      if (!wet || amount <= 0.0f) return;
      const float depth = std::clamp((p.y - level) / 3.0f, 0.3f, 1.0f);
      // A teleport or a map change is not a walk.
      const float speed = moved < 30.0f && dt > 0.0f ? std::min(moved / dt, 60.0f) : 0.0f;
      if (entering) {
        Stamp(g_grid.height, true, p.x, p.z, 1.2f, -1.0f * depth * amount);
        Stamp(g_grid.churn, false, p.x, p.z, 1.4f, 0.6f * amount);
      }
      if (speed > 1.0f) {
        // The legs push the water aside as they go: a moving dip, which leaves its V of ripples behind it.
        Stamp(g_grid.height, true, p.x, p.z, 1.0f, -0.04f * speed * dt * depth * amount);
        Stamp(g_grid.churn, false, p.x, p.z, 1.2f, std::min(speed / 30.0f, 1.0f) * 2.7f * dt * amount);
        track.idle = 0.0f;
      } else {
        // Standing in water still sways: a faint ring now and then.
        const float before = track.idle;
        track.idle += dt;
        if (std::floor(before / 1.7f) != std::floor(track.idle / 1.7f))
          Stamp(g_grid.height, true, p.x, p.z, 1.0f, -0.12f * depth * amount);
      }
    }

    // ---- Floating models -------------------------------------------------------------------------------------------

    // The long waves of WaterEffect.cpp's WindSea (same constants, directions and phases): their height, world units
    // up, at world x, z. The water pass draws them on the flat quad; a floating model rides them.
    constexpr float kDirections[8][2] = {{0.802096f, 0.597195f}, {-0.083848f, 0.996479f}, {-0.331381f, 0.943497f},
                                         {0.351962f, 0.936014f}, {0.996354f, 0.085320f}, {0.811301f, -0.584629f},
                                         {0.926377f, -0.376598f}, {0.812927f, 0.582366f}};
    float SeaHeight(float x, float z, float seconds) {
      constexpr float kGravityWorld = 49.0f, kAmplitude = 5.0f, kDrag = 0.16f;
      float k = 6.2831853f / 46.0f;
      const float k0 = k;
      float weight = 0.2f * kAmplitude, height = 0.0f;
      for (int i = 0; i < 8; ++i) {
        const float* d = kDirections[i];
        const float phase = k * (d[0] * x + d[1] * z) - std::sqrt(kGravityWorld * k) * seconds + i * 2.39996f;
        const float wave = std::exp(std::sin(phase) - 1.0f), c = std::cos(phase);
        height += (wave - 0.47f) * weight;
        const float push = wave * c * weight * kDrag / (0.2f * kAmplitude * k0);
        x -= d[0] * push;
        z -= d[1] * push;
        weight *= 0.8f;
        k *= 1.18f;
      }
      return height;
    }

    // Sea plants: map models whose file names (the client's own, Korean, CP949) say coral, seaweed, water weed or
    // sea anemone. Corals are stiff; the others bend.
    struct Plant { vector3d position; float stiffness; };
    std::vector<Plant> g_plants;
    bool g_plantsRead = false;

    void ReadPlants() {
      g_plantsRead = true;
      g_plants.clear();
      CGameMode* mode = g_modeMgr.GetGameMode();
      const auto* file = mode ? reinterpret_cast<const char*>(mode->SendMsg(MM_QUERYRSWNAME, 0, 0, 0, 0)) : nullptr;
      const auto* world = file ? static_cast<C3dWorldRes*>(ResourceMgr::Instance().Load(file)) : nullptr;
      if (!world) return;
      constexpr const char* kSoft[] = {"\xC7\xD8\xC3\xCA", "\xBC\xF6\xC3\xCA", "\xC7\xD8\xC1\xB6", "\xB8\xBB\xB9\xCC\xC0\xDF"};
      constexpr const char* kCoral = "\xBB\xEA\xC8\xA3";
      for (const WorldModelRecord* record : world->models) {
        char name[sizeof(record->model) + 1] = {};
        std::memcpy(name, record->model, sizeof(record->model));
        if (std::strstr(name, kCoral)) {
          g_plants.push_back({record->position, 0.35f});
          continue;
        }
        for (const char* soft : kSoft)
          if (std::strstr(name, soft)) {
            g_plants.push_back({record->position, 1.0f});
            break;
          }
      }
      g_host->Log("%s: %u sea plants sway with the waves", kName, static_cast<unsigned>(g_plants.size()));
    }

    struct Floater {
      vector3d position;  // the model's position when judged; judged again when it moves
      bool floats;
      float stiffness;    // a sea plant (0: not one): how little it bends
      float base, tall;   // a sea plant's foot (world y) and height
      float phase;        // a sea plant's own sway, so neighbours don't move in step
      float center[2], half[2], level;
      float freedom;      // 0..1: how freely it moves, from the water under its keel (a beached boat barely rocks)
      float heave;        // last drawn rise, world units up
      unsigned tick;      // when it was last drawn; 0 before its first draw
      bool judged;
      // The motion worked out for the frame `frame` (when `moved`): a model drawn again in that frame (another pass)
      // gets the same one, without the waves sampled again.
      unsigned frame;
      bool hasFrame, moved;
      matrix motion;
    };
    // Every model drawn asks for its own: a flat table, looked up once per draw.
    PointerTable<Floater> g_floaters;

    // A model floats when its hull dips into the water, its middle doesn't reach the bed and most of it lies over
    // water (a boat, even one pulled up to the beach), unlike piers, posts and rocks, which stand on the bed, or
    // bridges and decks, which never reach the water. Each decision on a model that meets the water is logged once.
    void Judge(const C3dActor& model, const GroundGeometry& ground, Floater& out) {
      out.position = model.position;
      out.floats = false;
      out.stiffness = 0.0f;
      out.heave = 0.0f;
      if (model.minimum[0] > model.maximum[0]) return;  // no bounds yet
      if (!g_plantsRead) ReadPlants();
      for (const Plant& plant : g_plants) {
        if (std::memcmp(&plant.position, &model.position, sizeof(vector3d)) != 0) continue;
        // Only a plant whose foot is under water sways; one left on the sand stays still.
        float level, bed;
        out.center[0] = (model.minimum[0] + model.maximum[0]) * 0.5f;
        out.center[1] = (model.minimum[2] + model.maximum[2]) * 0.5f;
        out.base = model.maximum[1];
        out.tall = std::max(model.maximum[1] - model.minimum[1], 1.0f);
        if (WaterAt(ground, out.center[0], out.center[1], level, bed) && out.base > level + 0.3f) {
          out.stiffness = plant.stiffness;
          out.phase = std::fmod(std::abs(model.position.x * 0.37f + model.position.z * 0.61f), 6.2831853f);
        }
        return;
      }
      const float top = model.minimum[1], bottom = model.maximum[1];
      out.center[0] = (model.minimum[0] + model.maximum[0]) * 0.5f;
      out.center[1] = (model.minimum[2] + model.maximum[2]) * 0.5f;
      out.half[0] = (model.maximum[0] - model.minimum[0]) * 0.5f;
      out.half[1] = (model.maximum[2] - model.minimum[2]) * 0.5f;
      float level, bed;
      if (!WaterAt(ground, out.center[0], out.center[1], level, bed)) return;
      out.level = level;
      if (bottom < level + 0.5f || top > level - 1.0f) return;  // doesn't meet the water's surface
      const char* refused = nullptr;
      int wet = 0;
      for (int sample = 0; sample < 9; ++sample) {
        float sampleLevel, sampleBed;
        if (WaterAt(ground, out.center[0] + (sample % 3 - 1) * 0.8f * out.half[0],
                    out.center[1] + (sample / 3 - 1) * 0.8f * out.half[1], sampleLevel, sampleBed))
          ++wet;
      }
      if (out.half[0] > 20.0f * ground.cellSize || out.half[1] > 20.0f * ground.cellSize) refused = "too large";
      else if (bottom > bed - 0.5f) refused = "stands on the bed";
      else if (bottom - level > 0.7f * (bottom - top)) refused = "mostly under water";
      else if (wet < 6) refused = "mostly over land";
      out.freedom = std::clamp((bed - bottom) / 6.0f, 0.25f, 1.0f) * (wet / 9.0f);
      out.floats = !refused;
      g_host->Log("%s: model at %.0f,%.0f (%.0f x %.0f, keel %.1f below the water, bed %.1f below): %s", kName,
                  model.position.x, model.position.z, 2.0f * out.half[0], 2.0f * out.half[1], bottom - level,
                  bed - level, refused ? refused : "floats");
    }

    double g_secondsPerCount;
    float Seconds(LARGE_INTEGER now) { return static_cast<float>(std::fmod(now.QuadPart * g_secondsPerCount, 3600.0)); }

    // The waves' time for the frame being drawn, read once per frame (every floating model of a frame rides the same
    // waves), and the tick its bobs are timed by.
    struct FrameClock {
      unsigned frame;
      bool set;
      float seconds;
      unsigned tick;
    } g_frameClock;

    const FrameClock& ClockFor(unsigned frame) {
      if (!g_frameClock.set || g_frameClock.frame != frame) {
        LARGE_INTEGER now;
        QueryPerformanceCounter(&now);
        g_frameClock = {frame, true, Seconds(now), static_cast<unsigned>(GetTickCount64())};
      }
      return g_frameClock;
    }

    // A sea plant bends with the water moving over it: the passing waves push it to and fro along their slope, with
    // a slower sway of its own. A shear about its foot: the foot stays planted, the top moves furthest.
    void Sway(const Floater& f, float t, float strength, matrix& motion) {
      const float cx = f.center[0], cz = f.center[1];
      const float slopeX = (SeaHeight(cx + 3.0f, cz, t) - SeaHeight(cx - 3.0f, cz, t)) / 6.0f;
      const float slopeZ = (SeaHeight(cx, cz + 3.0f, t) - SeaHeight(cx, cz - 3.0f, t)) / 6.0f;
      // A gentle bend: at 100% the top moves at most half a world unit (seaweed), less for coral.
      const float reach = std::min(0.06f * f.tall, 0.5f) * strength * f.stiffness;
      const float own = 0.3f * std::sin(1.1f * t + f.phase);
      const float dx = reach * (std::clamp(slopeX * 4.0f, -1.0f, 1.0f) + own * std::cos(f.phase));
      const float dz = reach * (std::clamp(slopeZ * 4.0f, -1.0f, 1.0f) + own * std::sin(f.phase));
      // p' = p + (base - p.y) / tall * (dx, 0, dz); y grows downwards, so the top has the smaller y.
      float* m = motion.values;
      m[0] = 1.0f;          m[1] = 0.0f; m[2] = 0.0f;
      m[3] = -dx / f.tall;  m[4] = 1.0f; m[5] = -dz / f.tall;
      m[6] = 0.0f;          m[7] = 0.0f; m[8] = 1.0f;
      m[9] = f.base * dx / f.tall;  m[10] = 0.0f;  m[11] = f.base * dz / f.tall;
    }

    // The motion of a floating model or a sea plant, worked out from the frame's clock (Float caches it per frame).
    bool Motion(Floater& f, const FrameClock& clock, matrix& motion) {
      const float t = clock.seconds;
      if (f.stiffness > 0.0f) {
        if (g_swaying <= 0.0f) return false;
        Sway(f, t, g_water * g_swaying, motion);
        return true;
      }
      if (!f.floats || g_floating <= 0.0f) return false;
      // Averaged over the hull, the waves much shorter than it cancel out: a long ship barely rocks, a small boat
      // follows each swell.
      const float cx = f.center[0], cz = f.center[1], hx = f.half[0] * 0.7f, hz = f.half[1] * 0.7f;
      const float east = SeaHeight(cx + hx, cz, t), west = SeaHeight(cx - hx, cz, t);
      const float south = SeaHeight(cx, cz + hz, t), north = SeaHeight(cx, cz - hz, t);
      const float middle = SeaHeight(cx, cz, t);
      const float strength = g_water * g_floating * f.freedom;
      const float heave = (middle * 2.0f + east + west + south + north) / 6.0f * 0.7f * strength;
      const float tiltX = std::clamp(std::atan((east - west) / (2.0f * std::max(hx, 1.0f))) * strength, -0.1f, 0.1f);
      const float tiltZ = std::clamp(std::atan((south - north) / (2.0f * std::max(hz, 1.0f))) * strength, -0.1f, 0.1f);
      const unsigned tick = clock.tick;
      if (f.tick != 0 && tick != f.tick) {
        const float dt = (tick - f.tick) * 0.001f;
        if (dt < 0.5f) g_bobs.push_back({cx, cz, std::clamp(std::min(hx, hz) / kWakeCell * 0.6f, 1.0f, 4.0f), (heave - f.heave) / dt});
      }
      f.heave = heave;
      f.tick = tick ? tick : 1;
      // Rows are the images of x, y, z (p' = p R + t). Up is -y: a slope rising towards +x lifts the +x end.
      const float a = -tiltX, b = tiltZ;
      const float ca = std::cos(a), sa = std::sin(a), cb = std::cos(b), sb = std::sin(b);
      // R = Rz(a) Rx(b): about z, x' = x ca - y sa, y' = x sa + y ca; then about x, y'' = y' cb - z sb, z'' = y' sb + z cb.
      float* m = motion.values;
      m[0] = ca;  m[1] = sa * cb;  m[2] = sa * sb;
      m[3] = -sa; m[4] = ca * cb;  m[5] = ca * sb;
      m[6] = 0.0f; m[7] = -sb;    m[8] = cb;
      const float pivot[3] = {cx, f.level, cz};
      for (int column = 0; column < 3; ++column)
        m[9 + column] = pivot[column] - (pivot[0] * m[column] + pivot[1] * m[3 + column] + pivot[2] * m[6 + column]);
      m[10] -= heave;
      return true;
    }

    // The motion to add to `view` (a model's parent matrix) for a floating model or a sea plant: B such that drawing
    // with B * view rises and tilts a boat about its waterline centre, or bends a plant. False to draw it as it is.
    bool Float(const C3dActor& model, matrix& motion) {
      if ((g_floating <= 0.0f && g_swaying <= 0.0f) || g_water <= 0.0f) return false;
      const GroundGeometry* ground = Ground();
      if (!ground) return false;
      Floater& f = g_floaters[&model];
      if (!f.judged || std::memcmp(&f.position, &model.position, sizeof(vector3d)) != 0) {
        Judge(model, *ground, f);
        f.judged = true;
        f.tick = 0;
        f.hasFrame = false;
      }
      if (!f.floats && f.stiffness <= 0.0f) return false;
      const unsigned frame = g_renderer ? g_renderer->frame : 0;
      if (!f.hasFrame || f.frame != frame) {
        f.moved = Motion(f, ClockFor(frame), f.motion);
        f.frame = frame;
        f.hasFrame = true;
      }
      if (f.moved) motion = f.motion;
      return f.moved;
    }

    void (C3dActorV1::*g_drawV1)(const float*, bool);
    void (C3dActorV2::*g_drawV2)(const float*, bool);

    struct ActorV1Hook : C3dActorV1 {
      void DrawDetour(const float* view, bool clip) {
        matrix motion, moved;
        if (!Float(*this, motion)) return (this->*g_drawV1)(view, clip);
        moved.Compose(motion, *reinterpret_cast<const matrix*>(view));
        (this->*g_drawV1)(moved.values, clip);
      }
    };
    struct ActorV2Hook : C3dActorV2 {
      void DrawDetour(const float* view, bool clip) {
        matrix motion, moved;
        if (!Float(*this, motion)) return (this->*g_drawV2)(view, clip);
        moved.Compose(motion, *reinterpret_cast<const matrix*>(view));
        (this->*g_drawV2)(moved.values, clip);
      }
    };

    void Forget() {
      g_actors.clear();
      g_floaters.clear();
      g_plants.clear();
      g_plantsRead = false;
      g_bobs.clear();
      g_grid.placed = g_grid.active = false;
      g_grid.carried = 0.0;
    }
  }

  void PublishWakes(WakeImage& slot, float wakes, float floating, float swaying) {
    g_floating = floating;
    g_swaying = swaying;
    CGameMode* mode = g_modeMgr.GetGameMode();
    const GroundGeometry* ground = Ground();
    LARGE_INTEGER now;
    QueryPerformanceCounter(&now);
    const double elapsed = g_grid.last.QuadPart ? (now.QuadPart - g_grid.last.QuadPart) * g_secondsPerCount : 0.0;
    g_grid.last = now;
    if (!mode || !ground || !mode->scene->player) {
      slot.active = false;
      return;
    }
    const vector3d& centre = static_cast<CGameActor*>(mode->scene->player)->placement.position;
    Follow(centre.x, centre.z);
    // Sources act over the time since the last frame; a long gap (loading, a dragged window) restarts the water.
    const float dt = static_cast<float>(std::min(elapsed, 0.1));
    ++g_pass;
    Stir(*mode->scene->player, *ground, dt, wakes);
    for (const CGameActor* actor : mode->scene->actors) Stir(*actor, *ground, dt, wakes);
    if (g_pass % 256 == 0)
      for (auto it = g_actors.begin(); it != g_actors.end();) it = g_pass - it->second.seen > 2 ? g_actors.erase(it) : ++it;
    for (const Bob& bob : g_bobs)
      if (wakes > 0.0f && std::abs(bob.velocity) > 0.05f) Stamp(g_grid.height, true, bob.x, bob.z, bob.sigma, -0.25f * bob.velocity / kWakeCell * dt * wakes);
    g_bobs.clear();

    if (!g_grid.active) {
      slot.active = false;
      return;
    }
    g_grid.carried = std::min(g_grid.carried + elapsed, 3.0 * kStep);
    float largest = 1.0f;
    bool stepped = false;
    while (g_grid.carried >= kStep) {
      g_grid.carried -= kStep;
      largest = Advance();
      stepped = true;
    }
    if (stepped && largest < 0.002f) {
      // Still again: stop until something stirs it.
      std::fill(g_grid.height.begin(), g_grid.height.end(), 0.0f);
      std::fill(g_grid.previous.begin(), g_grid.previous.end(), 0.0f);
      std::fill(g_grid.churn.begin(), g_grid.churn.end(), 0.0f);
      g_grid.active = false;
      slot.active = false;
      return;
    }
    if (stepped) ++g_grid.revision;
    if (slot.revision == g_grid.revision && slot.active) return;
    slot.texels.resize(N * N * 4);
    unsigned char* out = slot.texels.data();
    for (int z = 0; z < N; ++z)
      for (int x = 0; x < N; ++x, out += 4) {
        const float sx = (At(g_grid.height, x + 1, z) - At(g_grid.height, x - 1, z)) * 0.5f;
        const float sz = (At(g_grid.height, x, z + 1) - At(g_grid.height, x, z - 1)) * 0.5f;
        out[0] = Byte(128.0f + 508.0f * sx);
        out[1] = Byte(128.0f + 508.0f * sz);
        out[2] = Byte(255.0f * g_grid.churn[z * N + x]);
        out[3] = 255;
      }
    slot.origin[0] = g_grid.cellX * kWakeCell;
    slot.origin[1] = g_grid.cellZ * kWakeCell;
    slot.revision = g_grid.revision;
    slot.active = true;
  }

  bool InstallWakes(const RoHostApi* host) {
    LARGE_INTEGER frequency;
    if (!QueryPerformanceFrequency(&frequency)) return false;
    g_secondsPerCount = 1.0 / frequency.QuadPart;
    return GraphicsCore_RegisterCleanup(Forget) &&
           ro::HookVirtual<&C3dActorV1::Draw>(host, &ActorV1Hook::DrawDetour, g_drawV1, kName) &&
           ro::HookVirtual<&C3dActorV2::Draw>(host, &ActorV2Hook::DrawDetour, g_drawV2, kName);
  }
}
