#include "Precipitation.h"

#include "RainOcclusion.h"

#include "Client/Mode/CGameMode.h"
#include "Client/Mode/ModeMgr.h"
#include "Contents/Camera/Camera.h"
#include "Contents/World/World.h"
#include "Render/Primitives/RenderPrimitive.h"
#include "Render/Primitives/RenderQueues.h"
#include "Render/Projection/RenderProjection.h"
#include "Render/Renderer.h"
#include "Render/Textures/Texture.h"
#include "Render/Textures/TextureCache.h"
#include "Resource/World/TerrainResource.h"

#include <d3d9.h>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <vector>

namespace enhanced {
  namespace {
    // World units: a ground cell is 10 wide and a character about 70 tall, so 1 unit is about 2.5 cm.
    constexpr float kUnitsPerMetre = 40.0f;
    constexpr float kExposure = 1.0f / 32.0f;  // the streak is the fall during one exposure

    // The volume around the camera target: wide enough to fill the view at the farthest zoom, tall enough that drops
    // falling from its top cover the view's height above the ground.
    constexpr float kHalfWidth = 380.0f;
    constexpr float kHeight = 320.0f;

    constexpr int kRainDrops = 9000;
    constexpr int kSnowFlakes = 5000;
    constexpr int kSplashes = 1024;

    struct Drop {
      float x, y, z;     // world position; y grows downwards, as in the game
      float speed;       // fall speed, world units per second
      float size;        // streak width (rain) or flake radius (snow), world units
      float brightness;  // 0..1
      float phase;       // snow sway phase
    };

    struct Splash {
      float x, y, z;
      float age;         // seconds; negative: unused
      float size;
      bool water;        // a ripple spreading on water, instead of a short splash on a hard surface
    };

    struct State {
      std::vector<Drop> drops;
      Splash splashes[kSplashes];
      int nextSplash = 0;
      Weather weather = Weather::Off;
      vector3d origin{};       // the volume's centre on the previous frame
      bool placed = false;
      double last = 0.0;
      float wind = 0.0f;       // wind phase
      std::uint32_t random = 0x12345678u;
      // This frame's geometry, one triangle list per texture: three draws whatever the number of drops. The game
      // draws its queues before the next CView::Render, so the vertices live until then.
      std::vector<RenderVertex> streakQuads, flakeQuads, ringQuads;
      CTexture* streak = nullptr;
      CTexture* flake = nullptr;
      CTexture* ring = nullptr;
    } g_state;

    float Random() {
      // xorshift32: cheap, and the same sequence on every run.
      std::uint32_t& r = g_state.random;
      r ^= r << 13;
      r ^= r >> 17;
      r ^= r << 5;
      return static_cast<float>(r >> 8) * (1.0f / 16777216.0f);
    }

    double Now() {
      return std::chrono::duration<double>(std::chrono::steady_clock::now().time_since_epoch()).count();
    }

    // Fall speeds of real rain: 2 m/s (0.5 mm drops) to 9 m/s (4 mm), most drops small (Marshall-Palmer); a streak's
    // width and brightness grow with the drop.
    void SeedDrop(Drop& drop, bool snow, const vector3d& centre) {
      drop.x = centre.x + (Random() * 2.0f - 1.0f) * kHalfWidth;
      drop.z = centre.z + (Random() * 2.0f - 1.0f) * kHalfWidth;
      drop.y = centre.y - Random() * kHeight;
      drop.phase = Random() * 6.2831853f;
      if (snow) {
        drop.speed = (0.6f + 0.9f * Random()) * kUnitsPerMetre;
        drop.size = 1.2f + 2.2f * Random() * Random();
        drop.brightness = 0.55f + 0.45f * Random();
      } else {
        const float big = Random() * Random();  // many small drops, few large
        drop.speed = (3.5f + 5.5f * big) * kUnitsPerMetre;
        drop.size = 0.35f + 0.55f * big;
        drop.brightness = 0.35f + 0.65f * big;
      }
    }

    // The game's additive queue blends ONE + ONE and ignores alpha, so a texel's coverage is its colour as well.
    std::uint32_t Premultiplied(float coverage) {
      const auto c = static_cast<std::uint32_t>(std::clamp(coverage, 0.0f, 1.0f) * 255.0f);
      return (c << 24) | (c << 16) | (c << 8) | c;
    }

    // A soft vertical streak: bright core, faded ends (the streak is a moving drop seen over the exposure).
    CTexture* MakeStreak() {
      constexpr int w = 8, h = 64;
      std::uint32_t pixels[w * h];
      for (int y = 0; y < h; ++y) {
        const float v = (y + 0.5f) / h;
        const float along = std::sin(3.14159265f * v) * (0.55f + 0.45f * v);  // the drop's front is brighter
        for (int x = 0; x < w; ++x) {
          const float u = (x + 0.5f) / w * 2.0f - 1.0f;
          const float a = along * std::max(0.0f, 1.0f - u * u);
          pixels[y * w + x] = Premultiplied(a);
        }
      }
      return g_texMgr.Upload(w, h, pixels, A8R8G8B8, 0, true, false, false);
    }

    CTexture* MakeDisc(bool ring) {
      constexpr int n = 32;
      std::uint32_t pixels[n * n];
      for (int y = 0; y < n; ++y) {
        for (int x = 0; x < n; ++x) {
          const float dx = (x + 0.5f) / n * 2.0f - 1.0f, dy = (y + 0.5f) / n * 2.0f - 1.0f;
          const float r = std::sqrt(dx * dx + dy * dy);
          const float a = ring ? std::max(0.0f, 1.0f - std::fabs(r - 0.8f) * 7.0f) : std::max(0.0f, 1.0f - r * r);
          pixels[y * n + x] = Premultiplied(std::min(a, 1.0f));
        }
      }
      return g_texMgr.Upload(n, n, pixels, A8R8G8B8, 0, true, false, false);
    }

    bool Project(const float* view, float x, float y, float z, RenderVertex& out) {
      const float point[3] = {x, y, z};
      g_renderer->Project(point, view, out);
      return out.rhw > 0.0f && out.rhw < 1.0f;
    }

    // Appends one camera-facing quad from a to b (screen space), `width` pixels wide, as two triangles.
    void AppendQuad(std::vector<RenderVertex>& out, const RenderVertex& a, const RenderVertex& b, float width, std::uint32_t colorA,
                    std::uint32_t colorB) {
      float dx = b.x - a.x, dy = b.y - a.y;
      const float length = std::sqrt(dx * dx + dy * dy);
      if (length < 0.01f) {
        dx = 0.0f;
        dy = 1.0f;
      } else {
        dx /= length;
        dy /= length;
      }
      const float nx = -dy * width * 0.5f, ny = dx * width * 0.5f;
      RenderVertex corner[4];
      for (int i = 0; i < 4; ++i) {
        const RenderVertex& end = (i >> 1) ? b : a;
        const float side = (i & 1) ? 1.0f : -1.0f;
        corner[i] = end;
        corner[i].x = end.x + nx * side;
        corner[i].y = end.y + ny * side;
        corner[i].diffuse = (i >> 1) ? colorB : colorA;
        corner[i].specular = 0xFF000000u;
        corner[i].u = (i & 1) ? 1.0f : 0.0f;
        corner[i].v = (i >> 1) ? 1.0f : 0.0f;
      }
      static constexpr int order[6] = {0, 1, 2, 2, 1, 3};
      for (int index : order) out.push_back(corner[index]);
    }

    void SubmitBatch(std::vector<RenderVertex>& quads, CTexture* texture) {
      if (quads.empty()) return;
      RenderCommand* command = g_renderer->AcquireCommand();
      command->vertices = quads.data();
      command->vertexCount = static_cast<std::int32_t>(quads.size());
      command->texture = texture;
      command->indices = nullptr;
      command->indexCount = 0;
      command->primitiveType = D3DPT_TRIANGLELIST;
      command->textureMode = TEXTURE_MODE_MODULATE_COLOR_AND_ALPHA;
      command->depthTest = 0;
      command->commandMode = 0;
      g_renderer->Submit(command, RSF_ALPHA | RSF_ADDITIVE);  // depth-tested, no depth write, light added to the scene
    }

    // Light a drop adds, 0..1 (the queue adds colour; alpha only has to pass the alpha test).
    std::uint32_t Light(float amount) {
      // Water shows the overcast sky: a cool grey, not white.
      const float level = std::clamp(amount, 0.0f, 1.0f) * 255.0f;
      const auto r = static_cast<std::uint32_t>(level * 0.80f), g = static_cast<std::uint32_t>(level * 0.88f), b = static_cast<std::uint32_t>(level);
      return 0xFF000000u | (r << 16) | (g << 8) | b;
    }

    // Drops between the eye and the scene would be huge on screen: they fade out as they approach the eye.
    float NearFade(float rhw) {
      const float depth = g_projectionDepthNumerator / rhw;
      return std::clamp((depth - 90.0f) / 110.0f, 0.0f, 1.0f);
    }

    void Rebuild(Weather weather, const vector3d& centre) {
      const bool snow = weather == Weather::Snow;
      g_state.drops.assign(snow ? kSnowFlakes : kRainDrops, Drop{});
      for (Drop& drop : g_state.drops) SeedDrop(drop, snow, centre);
      for (Splash& splash : g_state.splashes) splash.age = -1.0f;
      g_state.weather = weather;
      g_state.origin = centre;
      g_state.placed = true;
    }

    // Wrap a coordinate into [centre - half, centre + half): the drop re-enters on the other side of the volume.
    // Nearly every drop is already inside, and fmod is slow here (about 140 ns in the 32-bit runtime, against 3 for
    // the comparison): it is only for the drop that left.
    float Wrap(float value, float centre, float half) {
      const float low = centre - half, span = half * 2.0f;
      float offset = value - low;
      if (offset >= 0.0f && offset < span) return low + offset;
      offset = std::fmod(offset, span);
      if (offset < 0.0f) offset += span;
      return low + offset;
    }

    void AddSplash(float x, float y, float z, float size, bool water) {
      Splash& splash = g_state.splashes[g_state.nextSplash];
      g_state.nextSplash = (g_state.nextSplash + 1) % kSplashes;
      splash = {x, y, z, 0.0f, size, water};
    }

    void DrawSplashes(const float* view, float dt, float strength) {
      for (Splash& splash : g_state.splashes) {
        if (splash.age < 0.0f) continue;
        // A drop on water leaves a ring that spreads for most of a second; on a hard surface, a brief small crown.
        const float life = splash.water ? 0.75f : 0.35f;
        splash.age += dt;
        if (splash.age > life) {
          splash.age = -1.0f;
          continue;
        }
        const float t = splash.age / life;
        const float radius = splash.water ? splash.size * (0.4f + 2.6f * t) : splash.size * (0.25f + 0.75f * t);
        // A flat ring on the ground; seen at RO's pitch it is an ellipse about half as tall as wide.
        RenderVertex centre, edge;
        if (!Project(view, splash.x, splash.y, splash.z, centre) || !Project(view, splash.x + radius, splash.y, splash.z, edge)) continue;
        const float px = std::clamp(std::fabs(edge.x - centre.x), 1.5f, splash.water ? 16.0f : 8.0f);
        RenderVertex top = centre, bottom = centre;
        top.y -= px * 0.5f;
        bottom.y += px * 0.5f;
        const std::uint32_t color = Light((1.0f - t) * (splash.water ? 0.36f : 0.30f) * strength * NearFade(centre.rhw));
        AppendQuad(g_state.ringQuads, top, bottom, px * 2.0f, color, color);
      }
    }
  }

  void ForgetPrecipitation() {
    ForgetRainOcclusion();
    // Upload creates unnamed textures outside the game's texture cache.
    delete g_state.streak;
    delete g_state.flake;
    delete g_state.ring;
    g_state.streak = g_state.flake = g_state.ring = nullptr;
    g_state.placed = false;  // Rebuild drops and splashes even when the new map has the same camera target.
  }

  void DrawPrecipitation(const CView& view) {
    // Rain and snow share one particle pool. Fade the old population out before reseeding it.
    static Weather visible=g_weather;
    static float density=g_weatherStrength;
    const auto tick=GetTickCount64();
    static auto lastTick=tick;
    const float step=float(tick-lastTick)/325.f;
    lastTick=tick;
    if(visible!=Weather::Rain && visible!=Weather::Snow) density=0;
    if(visible!=g_weather) {
      density=std::max(0.f,density-step);
      if(!density) visible=g_weather;
    } else density+=std::clamp(g_weatherStrength-density,-step,step);
    const bool rain = visible == Weather::Rain, snow = visible == Weather::Snow;
    if (!(rain || snow) || density <= 0.0f || !view.scene || !view.scene->terrain || !g_renderer) return;

    if (rain) {
      if (!g_state.streak) g_state.streak = MakeStreak();
      if (!g_state.ring) g_state.ring = MakeDisc(true);
      if (!g_state.streak || !g_state.ring) return;
    } else if (!g_state.flake) {
      g_state.flake = MakeDisc(false);
      if (!g_state.flake) return;
    }

    g_state.streakQuads.clear();
    g_state.flakeQuads.clear();
    g_state.ringQuads.clear();
    const double now = Now();
    const float dt = g_state.placed ? static_cast<float>(std::clamp(now - g_state.last, 0.0, 0.1)) : 0.0f;
    g_state.last = now;

    const vector3d centre = view.camera.target;
    const float* matrix = view.frame.view.values;
    PrepareRainOcclusion(*view.scene);
    const RainCeilings& ceilings = RainCeilingMap();
    if (!g_state.placed || g_state.weather != visible) Rebuild(visible, centre);
    // A teleport or map change: the old drops are somewhere else; spread the population around the new place.
    const float jumpX = centre.x - g_state.origin.x, jumpZ = centre.z - g_state.origin.z;
    if (jumpX * jumpX + jumpZ * jumpZ > kHalfWidth * kHalfWidth) Rebuild(visible, centre);
    g_state.origin = centre;

    // Gusting wind: a slow sum of sines, so the slant drifts rather than flickers.
    g_state.wind += dt;
    const float w = g_state.wind;
    const float windX = (0.9f + 0.6f * std::sin(w * 0.23f) + 0.3f * std::sin(w * 0.71f + 1.3f)) * kUnitsPerMetre;
    const float windZ = (0.4f * std::sin(w * 0.17f + 2.1f)) * kUnitsPerMetre;
    const int active = static_cast<int>(g_state.drops.size() * density);

    for (int i = 0; i < active; ++i) {
      Drop& d = g_state.drops[i];
      const float sway = snow ? std::sin(w * 1.3f + d.phase) * 0.6f * kUnitsPerMetre : 0.0f;
      const float vx = (snow ? 0.35f : 1.0f) * windX + sway, vz = (snow ? 0.35f : 1.0f) * windZ, vy = d.speed;
      d.x += vx * dt;
      d.z += vz * dt;
      d.y += vy * dt;  // falling: y grows downwards

      d.x = Wrap(d.x, centre.x, kHalfWidth);
      d.z = Wrap(d.z, centre.z, kHalfWidth);
      // The drop ends on the first surface under it: a roof or a tree, the water, or the ground. Most drops are still
      // above every surface of their block, which one read tells (RainCeilings) instead of the lookup.
      if (d.y >= ceilings.At(d.x, d.z)) {
        const RainHit hit = RainSurface(d.x, d.z);
        const float ground = hit.height;
        if (d.y >= ground) {
          const bool water = hit.surface == Surface::Water;
          // Only a drop that fell onto the surface splashes; one blown under a roof just ends.
          if (rain && d.y - vy * dt < ground && Random() < (water ? 0.30f : 0.12f)) {
            AddSplash(d.x, ground - 0.5f, d.z, 1.5f + 3.0f * d.size, water);
          }
          d.y = std::min(ground, centre.y) - kHeight * (0.85f + 0.15f * Random());
        }
      }

      // Rain is seen up to ~20 m from the eye; farther it is the fog's veil. Fade by distance to the camera target,
      // which is what fills the view.
      const float fx = d.x - centre.x, fz = d.z - centre.z;
      const float fade = 1.0f - std::clamp((std::sqrt(fx * fx + fz * fz) - kHalfWidth * 0.55f) / (kHalfWidth * 0.45f), 0.0f, 1.0f);
      if (fade <= 0.0f) continue;

      RenderVertex head;
      if (!Project(matrix, d.x, d.y, d.z, head)) continue;
      if (head.x < -50.0f || head.y < -50.0f || head.x > g_renderer->viewport.width + 50.0f || head.y > g_renderer->viewport.height + 50.0f) continue;

      const float visible = fade * NearFade(head.rhw);
      if (visible <= 0.0f) continue;
      const float pixelsPerUnit = g_renderer->viewport.scaleX * head.rhw;
      if (rain) {
        // The streak spans where the drop was one exposure ago. A drop is millimetres wide: about a pixel.
        RenderVertex tail;
        if (!Project(matrix, d.x - vx * kExposure, d.y - vy * kExposure, d.z - vz * kExposure, tail)) continue;
        const float width = std::clamp(d.size * pixelsPerUnit * 0.75f, 1.0f, 1.8f);
        const float light = (0.20f + 0.28f * d.brightness) * visible;
        AppendQuad(g_state.streakQuads, tail, head, width, Light(light * 0.45f), Light(light));
      } else {
        const float r = std::clamp(d.size * pixelsPerUnit * 0.5f, 0.8f, 2.5f);
        RenderVertex top = head, bottom = head;
        top.y -= r;
        bottom.y += r;
        const std::uint32_t color = Light(0.75f * d.brightness * visible);
        AppendQuad(g_state.flakeQuads, top, bottom, r * 2.0f, color, color);
      }
    }
    if (rain) DrawSplashes(matrix, dt, density);
    SubmitBatch(g_state.streakQuads, g_state.streak);
    SubmitBatch(g_state.flakeQuads, g_state.flake);
    SubmitBatch(g_state.ringQuads, g_state.ring);
  }
}
