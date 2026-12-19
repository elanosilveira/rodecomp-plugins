// The grass passes. A pixel shows a blade when a pixel below it on the screen is a blade's root that reaches up to it:
// a root on green ground (a copy of the picture so far), at a spot of the world that has a blade (a hash of its place
// on the ground, so the blades stay put as the camera moves), the nearest root in front. Four passes:
//   1. Mask: each pixel once, 1 where a root can stand (green, not under the water, a blade at that spot, green
//      around it, on the map's own ground).
//   2. Tiles: 8 x 8 tiles of the picture, 1 where any pixel is a marked root.
//   3. Near: under the mask's rows, 1 for each tile whose pixels can reach a marked tile (below within the longest
//      blade, aside within the widest sway).
//   4. Grass: per pixel of a tile that can reach a root, the roots below it from the farthest a blade reaches; the
//      first that reaches it gives its colour (the root's ground colour, darker at the foot, lighter at the tip; a
//      flower's head). The blades sway in the wind and lean away from and are trodden down by the
//      steps of the last moments.
// Texture reads go through Fetch (point sampling at a texel centre from a size passed in): Direct3D 9's shaders have
// no integer loads, and their sampler sizes would be the FX file's, not the textures'. Integer operators the
// Direct3D 9 shaders lack (&, >>) are written as floor and division of non-negative values.
#include "Grass.h"

#include "RoPlugin.h"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <string>

namespace grass {
  namespace {
    using namespace reshade::api;

    const char kSource[] = R"(
uniform float4 Rx;      // view -> world: the view's x axis in the world (r0..r2)
uniform float4 Ry;      // its y axis (r3..r5)
uniform float4 Rz;      // its z axis (r6..r8)
uniform float4 Rt;      // the camera in the world (r9..r11)
uniform float4 Proj;    // f0, f1, cx, cy: view x, y per z -> game pixels; the screen's centre
uniform float4 Decode;  // depth d -> view z = x / (1 - d / y); scale (target pixels per game pixel); unused
uniform float4 Pix;     // width, height, rows (2: roots on every second row), the water's top
uniform float4 Blade;   // longest blade (pixels), share of spots with a blade, share of flowers, unused
uniform float4 Misc;    // time, steps (1: the grid holds some), flowers' palette, mask rows
uniform float4 Wind;    // the wind's way times its strength (x, z)
uniform float4 Steps;   // the steps' grid: its corner (x, z), one over a texel's side, texels a side
uniform float4 Cells;   // the ground cells: their corner (x, z), one over a cell's side, cells across + 1024 * down
uniform float4 Reach;   // tiles: to the left, to the right, below; the mask's rows
uniform float4 Inv;     // 1 / width, 1 / height of the picture; 1 / width, 1 / height of the mask
uniform float4 Inv2;    // 1 / width, 1 / height of the tiles; 1 / side of the cells' texture; 1 / side of the steps' grid

texture ColorTexture { Format = RGBA8; };
texture DepthTexture { Format = R32F; };
texture MaskTexture { Format = RGBA8; };
texture StepsTexture { Format = RGBA8; };
texture CellsTexture { Format = RG32F; };
sampler SceneColor { Texture = ColorTexture; AddressU = CLAMP; AddressV = CLAMP; MinFilter = POINT; MagFilter = POINT; MipFilter = POINT; };
sampler SceneDepth { Texture = DepthTexture; AddressU = CLAMP; AddressV = CLAMP; MinFilter = POINT; MagFilter = POINT; MipFilter = POINT; };
sampler Mask { Texture = MaskTexture; AddressU = CLAMP; AddressV = CLAMP; MinFilter = POINT; MagFilter = POINT; MipFilter = POINT; };
sampler StepsGrid { Texture = StepsTexture; AddressU = CLAMP; AddressV = CLAMP; MinFilter = POINT; MagFilter = POINT; MipFilter = POINT; };
sampler CellSpans { Texture = CellsTexture; AddressU = CLAMP; AddressV = CLAMP; MinFilter = POINT; MagFilter = POINT; MipFilter = POINT; };

float4 Fetch(sampler s, float2 p, float2 inv) { return tex2Dlod(s, float4((p + 0.5) * inv, 0.0, 0.0)); }
float3 Color(int2 p) { return Fetch(SceneColor, float2(p), Inv.xy).rgb; }
float Depth(int2 p) { return Fetch(SceneDepth, float2(p), Inv.xy).r; }
float MaskAt(int2 p) { return Fetch(Mask, float2(p), Inv.zw).r; }
// Down by a power of two (1 or 2, 8) for non-negative values.
int Down(int v, int by) { return int(floor(float(v) / float(by) + 0.0001)); }
bool Odd(int v) { return frac(float(v) * 0.5) > 0.25; }

float viewDepth(float d) { return Decode.x / max(1.0 - d / Decode.y, 0.000001); }

float3 viewFrom(int2 wp, float raw) {
  float z = viewDepth(raw);
  float2 g = float2(wp) / Decode.z;
  return float3((g.x - Proj.z) * z / Proj.x, (g.y - Proj.w) * z / Proj.y, z);
}

float hash12(float2 p) {
  float3 q = frac(float3(p.xyx) * 0.1031);
  q += dot(q, q.yzx + 33.33);
  return frac((q.x + q.y) * q.z);
}

float valueNoise(float2 p) {
  float2 i = floor(p);
  float2 f = frac(p);
  float2 u = f * f * (3.0 - 2.0 * f);
  float bottom = lerp(hash12(i), hash12(i + float2(1, 0)), u.x);
  float top = lerp(hash12(i + float2(0, 1)), hash12(i + float2(1, 1)), u.x);
  return lerp(bottom, top, u.y);
}

// The steps' grid between its four texel centres around xz; past its edge the edge's.
float4 trampleAt(float2 xz) {
  float2 g = (xz - Steps.xy) * Steps.z - 0.5;
  float last = Steps.w - 1.0;
  float2 i = floor(g);
  float2 f = g - i;
  float2 a = clamp(i, 0.0, last), b = clamp(i + 1.0, 0.0, last);
  float4 t00 = Fetch(StepsGrid, float2(a.x, a.y), Inv2.ww), t10 = Fetch(StepsGrid, float2(b.x, a.y), Inv2.ww);
  float4 t01 = Fetch(StepsGrid, float2(a.x, b.y), Inv2.ww), t11 = Fetch(StepsGrid, float2(b.x, b.y), Inv2.ww);
  // bytes 128 + v (v -127..127) back to -1..1
  return (lerp(lerp(t00, t10, f.x), lerp(t01, t11, f.x), f.y) * 255.0 - 128.0) / 127.0;
}

float3 flowerColour(float pick, int palette) {
  float3 a = float3(0.98, 0.86, 0.25), b = float3(0.97, 0.96, 0.92), c = float3(0.72, 0.58, 0.92);  // a meadow
  if (palette == 1) { a = float3(0.92, 0.28, 0.18); b = float3(0.98, 0.62, 0.20); c = float3(0.98, 0.88, 0.40); }
  else if (palette == 2) { a = float3(0.98, 0.72, 0.82); b = float3(0.99, 0.93, 0.95); c = float3(0.90, 0.50, 0.70); }
  else if (palette == 3) { a = float3(0.95, 0.25, 0.55); b = float3(0.99, 0.60, 0.15); c = float3(0.98, 0.92, 0.30); }
  return pick < 0.4 ? a : pick < 0.75 ? b : c;
}

bool greenGround(int2 p, int2 last) {
  float3 c = Color(clamp(p, int2(0, 0), last));
  return c.g >= c.r * 1.04 && c.g >= c.b * 1.15 && c.g >= 0.12 && c.g - min(c.r, c.b) >= 0.2 * c.g;  // coloured, not grey
}

struct GrassRoot {
  float3 v;
  float3 rc;
  float2 id;
  float near;
  float height;
  bool flower;
};

float3 grassWorld(float3 v) { return v.x * Rx.xyz + v.y * Ry.xyz + v.z * Rz.xyz + Rt.xyz; }
float grassNear(float2 cell, float2 id) {
  float2 at = frac(cell) - (0.3 + 0.4 * float2(hash12(id + 11.3), hash12(id + 5.7)));
  return dot(at, at);
}
bool grassFlower(float2 id, float3 w) {
  bool flower = false;
  if (hash12(id + 31.7) < Blade.z) flower = valueNoise(w.xz * 0.07 + 3.3) > 0.72;
  return flower;
}
float grassHeight(float2 id, bool flower) { return (0.45 + 0.55 * hash12(id + 2.1)) * (flower ? 1.15 : 1.0); }

bool grassRoot(int2 root, int2 last) {
  float rd = Depth(root);
  if (rd >= 0.99999) return false;
  float3 rc = Color(root);
  if (rc.g < rc.r * 1.04 || rc.g < rc.b * 1.15 || rc.g < 0.12 || rc.g - min(rc.r, rc.b) < 0.2 * rc.g) return false;  // not green ground (or grey)
  float3 v = viewFrom(root, rd);
  float3 w = grassWorld(v);
  if (w.y > Pix.w) return false;  // under the water (up is -y)
  float2 cell = w.xz * 2.0;  // a blade or none every half unit
  float2 id = floor(cell);
  if (hash12(id) > Blade.y) return false;  // no blade here
  float near = grassNear(cell, id);
  if (near > 0.2) return false;
  // thinned out, then none, as the camera goes far back: a blade's disc under a pixel would blink
  float disc = 0.11 * Proj.x * Decode.z / max(v.z, 1.0);
  if (hash12(id + 7.7) > smoothstep(0.8, 1.6, disc)) return false;
  bool flower = grassFlower(id, w);
  if (!flower && near > 0.05) return false;
  // on a green patch, not a speck: green three of the game's pixels round it, each way
  int reach = max(int(3.0 * Decode.z + 0.5), 3);
  if (!greenGround(root + int2(reach, 0), last) || !greenGround(root - int2(reach, 0), last) ||
      !greenGround(root + int2(0, reach), last) || !greenGround(root - int2(0, reach), last))
    return false;
  // on the map's own ground only: each cell's lowest and highest y
  if (Cells.z > 0.0) {
    int cellsDown = int(Cells.w / 1024.0), cellsAcross = int(Cells.w - 1024.0 * float(cellsDown) + 0.5);
    float2 at = floor((w.xz - Cells.xy) * Cells.z);
    if (at.x >= 0.0 && at.y >= 0.0 && at.x < float(cellsAcross) && at.y < float(cellsDown)) {
      float2 span = Fetch(CellSpans, at, Inv2.zz).rg;
      if (span.x > span.y || w.y < span.x - 0.75 || w.y > span.y + 0.75) return false;
    }
  }
  return true;
}

GrassRoot grassRootAt(int2 root) {
  GrassRoot g;
  g.rc = Color(root);
  g.v = viewFrom(root, Depth(root));
  float3 w = grassWorld(g.v);
  float2 cell = w.xz * 2.0;
  g.id = floor(cell);
  g.near = grassNear(cell, g.id);
  g.flower = grassFlower(g.id, w);
  g.height = grassHeight(g.id, g.flower);
  return g;
}

struct ScreenOut { float4 position : SV_Position; };
ScreenOut VSScreen(float2 position : TEXCOORD0) {
  ScreenOut o;
  o.position = float4(position, 0.0, 1.0);
  return o;
}

int2 PixelOf(float4 pos) { return int2(floor(pos.xy + RENDERLAYER_PIXEL_OFFSET)); }

float4 PSMask(float4 pos : SV_Position) : SV_Target {
  int every = Pix.z > 1.5 ? 2 : 1;
  int2 p = PixelOf(pos);
  return grassRoot(int2(p.x, p.y * every), int2(Pix.xy) - 1) ? 1.0 : 0.0;
}

float4 PSTiles(float4 pos : SV_Position) : SV_Target {
  int every = Pix.z > 1.5 ? 2 : 1;
  int2 tile = PixelOf(pos);
  int rows = 8 / every, top = tile.y * rows, maskRows = int(Reach.w), width = int(Pix.x);
  [loop] for (int y = top; y < top + rows && y < maskRows; ++y)
    [loop] for (int x = tile.x * 8; x < tile.x * 8 + 8 && x < width; ++x)
      if (MaskAt(int2(x, y)) > 0.5) return 1.0;
  return 0.0;
}

float4 PSNear(float4 pos : SV_Position) : SV_Target {
  int maskRows = int(Reach.w);
  int2 p = PixelOf(pos);
  int2 tile = int2(p.x, p.y - maskRows);
  int2 tiles = int2(Down(int(Pix.x) + 7, 8), Down(int(Pix.y) + 7, 8));
  int x0 = max(tile.x - int(Reach.x), 0), x1 = min(tile.x + int(Reach.y), tiles.x - 1);
  int y1 = min(tile.y + int(Reach.z), tiles.y - 1);
  [loop] for (int y = tile.y; y <= y1; ++y)
    [loop] for (int x = x0; x <= x1; ++x)
      if (Fetch(Mask, float2(x, y), Inv2.xy).r > 0.5) return 1.0;
  return 0.0;
}

float4 PSGrass(float4 pos : SV_Position) : SV_Target {
  int2 wp = PixelOf(pos);
  int2 last = int2(Pix.xy) - 1;
  int every = Pix.z > 1.5 ? 2 : 1;
  int maskRows = int(Misc.w);
  if (MaskAt(int2(Down(wp.x, 8), maskRows + Down(wp.y, 8))) < 0.5) discard;
  float here = Depth(wp);
  float hereZ = here >= 0.99999 ? 1e6 : viewDepth(here);
  int longest = int(Blade.x);
  float t = Misc.x;
  float lean = 0.0, swayPhase = 0.0, trod = 1.0;
  float windStrength = length(Wind.xy);
  float2 windWay = windStrength > 1e-4 ? Wind.xy / windStrength : float2(0.943, 0.33);
  // the blades lean the wind's way on the screen (the view's x axis in the world)
  float windLean = windStrength * dot(float3(windWay.x, 0.0, windWay.y), Rx.xyz) * 0.35;
  if (here < 0.99999) {
    float3 hw = grassWorld(viewFrom(wp, here));
    swayPhase = hw.x * 0.35 + hw.z * 0.22;
    if (Misc.y > 0.5) {
      float4 hold = trampleAt(hw.xz);
      lean = clamp(dot(float3(hold.x, 0.0, hold.y) * 2.0, Rx.xyz), -1.0, 1.0);
      trod = hold.z;
    }
  }
  int first = longest - (every == 2 ? (Odd(wp.y + longest) ? 1 : 0) : 0);
  float swayAll = (sin(t * 1.7 + swayPhase) * 0.25 + lean * 0.5 + windLean) * Blade.x;
  [loop] for (int k = first; k >= 1; k -= every) {
    float up = float(k) / Blade.x;
    float sway = swayAll * up * up;
    int2 root = clamp(wp + int2(int(round(-sway)), k), int2(0, 0), last);
    if ((every == 2 && Odd(root.y)) || MaskAt(int2(root.x, Down(root.y, every))) < 0.5) continue;
    GrassRoot g = grassRootAt(root);
    if (hereZ < g.v.z - 1.0) continue;  // something in front of the blade
    bool head = g.flower && up > g.height * 0.78;
    if (g.near > (head ? 0.2 : 0.05)) continue;
    float height = g.height * trod;  // trodden down
    if (up > height) continue;
    float3 colour = g.rc * lerp(0.65, 1.25, up / max(height, 1e-3));
    if (head) colour = flowerColour(hash12(g.id + 17.9), int(Misc.z + 0.5)) * (0.75 + 0.4 * g.rc.g);
    return float4(colour, 1.0);
  }
  if (longest >= 0) discard;  // no blade reaches this pixel
  return float4(0.0, 0.0, 0.0, 0.0);
}

technique Grass {
  pass { VertexShader = VSScreen; PixelShader = PSMask; PrimitiveTopology = TRIANGLESTRIP; }
  pass { VertexShader = VSScreen; PixelShader = PSTiles; PrimitiveTopology = TRIANGLESTRIP; }
  pass { VertexShader = VSScreen; PixelShader = PSNear; PrimitiveTopology = TRIANGLESTRIP; }
  pass { VertexShader = VSScreen; PixelShader = PSGrass; PrimitiveTopology = TRIANGLESTRIP; }
}
)";

    const input_element kInputs[] = {{0, "TEXCOORD", 0, format::r32g32_float, 0, 0}};

    enum Row { kRx, kRy, kRz, kRt, kProj, kDecode, kPix, kBlade, kMisc, kWind, kSteps, kCells, kReach, kInv, kInv2, kRows };
    const char* const kRowNames[kRows] = {"Rx", "Ry", "Rz", "Rt", "Proj", "Decode", "Pix", "Blade",
                                          "Misc", "Wind", "Steps", "Cells", "Reach", "Inv", "Inv2"};
    enum Tex { kColor, kDepth, kMask, kStepsTex, kCellsTex, kTextures };
    const char* const kTextureNames[kTextures] = {"ColorTexture", "DepthTexture", "MaskTexture", "StepsTexture", "CellsTexture"};
    enum Pass { kPassMask, kPassTiles, kPassNear, kPassGrass };
    constexpr unsigned kCellsSide = 256;

    struct Texture {
      resource res = {};
      resource_view view = {};
    };

    struct State {
      device* owner = nullptr;
      bool failed = false, logged = false;
      RenderLayerProgram* program = nullptr;
      int rows[kRows] = {};
      int textures[kTextures] = {};
      std::vector<unsigned char> uniforms;
      Texture color, steps, cells;
      unsigned stepsRevision = 0;  // the steps' grid in `steps` (0: none uploaded)
      format colorFormat = format::unknown;
      unsigned width = 0, height = 0, maskHeight = 0;
      RenderLayerTarget* mask = nullptr;   // width x (mask rows + tiles high)
      RenderLayerTarget* tiles = nullptr;  // tiles wide x tiles high
      const CellGrid* uploadedCells = nullptr;
      unsigned uploadedRevision = 0;
      std::vector<float> cellBytes;
    } g_state;

    void Destroy(Texture& t) {
      if (t.view != 0) g_state.owner->destroy_resource_view(t.view);
      if (t.res != 0) g_state.owner->destroy_resource(t.res);
      t = {};
    }

    bool Create(device* device, unsigned width, unsigned height, format f, Texture& out) {
      const resource_desc desc(width, height, 1, 1, f, 1, memory_heap::default_, resource_usage::copy_dest | resource_usage::shader_resource);
      return device->create_resource(desc, nullptr, resource_usage::shader_resource, &out.res) &&
             device->create_resource_view(out.res, resource_usage::shader_resource, resource_view_desc(format_to_default_typed(f)), &out.view);
    }

    void ReleaseSized() {
      if (!g_state.owner) return;
      Destroy(g_state.color);
      RenderLayer_DestroyTarget(g_state.owner, g_state.mask);
      RenderLayer_DestroyTarget(g_state.owner, g_state.tiles);
      g_state.mask = g_state.tiles = nullptr;
      g_state.width = g_state.height = g_state.maskHeight = 0;
    }

    void Fail(device* device, const char* why) {
      g_host->Log("%s: grass unavailable on this device (%s)", kName, why);
      ReleaseGrassEffect(g_state.owner);
      g_state.owner = device;
      g_state.failed = true;
    }

    bool Prepare(const RenderLayerFrame& frame, unsigned maskHeight) {
      if (g_state.owner != frame.device) {
        ReleaseGrassEffect(g_state.owner);
        g_state.owner = frame.device;
      }
      if (g_state.failed) return false;
      if (!g_state.program) {
        std::string errors;
        g_state.program = RenderLayer_CreateProgram(frame.device, frame.format, kSource, kInputs, 1, errors);
        if (!g_state.program) {
          g_host->Log("%s: grass shader: %s", kName, errors.c_str());
          Fail(frame.device, "its shader could not be built");
          return false;
        }
        for (int i = 0; i < kRows; ++i) g_state.rows[i] = RenderLayer_Uniform(g_state.program, kRowNames[i]);
        for (int i = 0; i < kTextures; ++i) g_state.textures[i] = RenderLayer_Texture(g_state.program, kTextureNames[i]);
        g_state.uniforms.assign(RenderLayer_UniformSize(g_state.program), 0);
        if (!Create(frame.device, TrampleGrid::kSide, TrampleGrid::kSide, format::r8g8b8a8_unorm, g_state.steps) ||
            !Create(frame.device, kCellsSide, kCellsSide, format::r32g32_float, g_state.cells)) {
          Fail(frame.device, "its textures could not be created");
          return false;
        }
      }
      if (g_state.width != frame.width || g_state.height != frame.height || g_state.colorFormat != frame.format ||
          g_state.maskHeight != maskHeight) {
        ReleaseSized();
        const unsigned tilesWide = (frame.width + 7) / 8, tilesHigh = (frame.height + 7) / 8;
        g_state.mask = RenderLayer_CreateTarget(frame.device, frame.width, maskHeight + tilesHigh, format::r8g8b8a8_unorm, false);
        g_state.tiles = RenderLayer_CreateTarget(frame.device, tilesWide, tilesHigh, format::r8g8b8a8_unorm, false);
        if (!g_state.mask || !g_state.tiles || !Create(frame.device, frame.width, frame.height, frame.format, g_state.color)) {
          Fail(frame.device, "its targets could not be created");
          return false;
        }
        g_state.width = frame.width;
        g_state.height = frame.height;
        g_state.maskHeight = maskHeight;
        g_state.colorFormat = frame.format;
      }
      return true;
    }

    void Set(Row row, float x, float y, float z, float w) {
      if (g_state.rows[row] < 0) return;
      const float values[4] = {x, y, z, w};
      std::memcpy(g_state.uniforms.data() + g_state.rows[row], values, sizeof(values));
    }

    // A quad over the rows [top, bottom) of a target `height` rows tall, in clip space.
    void DrawRows(const RenderLayerFrame& frame, unsigned top, unsigned bottom, unsigned height) {
      const float y0 = 1.0f - 2.0f * static_cast<float>(top) / height, y1 = 1.0f - 2.0f * static_cast<float>(bottom) / height;
      const float quad[8] = {-1, y0, 1, y0, -1, y1, 1, y1};
      RenderLayer_Draw(frame, quad, 4, 2 * sizeof(float));
    }
  }

  void DrawGrass(const RenderLayerFrame& frame, const GrassFrame& in) {
    const int w = static_cast<int>(frame.width), h = static_cast<int>(frame.height);
    if (w <= 0 || h <= 0 || in.gameWidth <= 0) return;
    // Target pixels per game pixel (no upscaling here, no jitter).
    const float k = static_cast<float>(w) / static_cast<float>(in.gameWidth);
    // The roots on every second row at twice the game's size and more, or when thinned.
    const float rows = in.thin ? 2.0f : (k >= 1.5f ? 2.0f : 1.0f);
    const unsigned maskHeight = rows > 1.5f ? (h + 1) / 2 : h;
    if (!Prepare(frame, maskHeight)) return;
    const resource_view depth = RenderLayer_ReadDepth(frame);
    if (depth == 0) {
      Fail(frame.device, "the world's depth cannot be read");
      return;
    }
    if (!RenderLayer_CopyTarget(frame, g_state.color.res)) {
      Fail(frame.device, "the picture could not be copied");
      return;
    }
    const bool held = in.trample.texels != nullptr;
    if (held && in.trample.revision != g_state.stepsRevision) {
      RenderLayer_UpdateTexture(frame, g_state.steps.res, in.trample.texels->data(), TrampleGrid::kSide * 4, TrampleGrid::kSide * TrampleGrid::kSide * 4);
      g_state.stepsRevision = in.trample.revision;
    }
    const CellGrid* cells = in.cells.get();
    const bool haveCells = cells && cells->side > 0.0f && cells->width > 0;
    if (haveCells && (cells != g_state.uploadedCells || cells->revision != g_state.uploadedRevision)) {
      g_state.cellBytes.assign(static_cast<size_t>(kCellsSide) * kCellsSide * 2, 0.0f);
      for (int z = 0; z < cells->height; ++z)
        std::memcpy(&g_state.cellBytes[static_cast<size_t>(z) * kCellsSide * 2], &cells->span[static_cast<size_t>(z) * cells->width * 2],
                    static_cast<size_t>(cells->width) * 2 * sizeof(float));
      RenderLayer_UpdateTexture(frame, g_state.cells.res, g_state.cellBytes.data(), kCellsSide * 8, kCellsSide * kCellsSide * 8);
      g_state.uploadedCells = cells;
      g_state.uploadedRevision = cells->revision;
    }

    // The longest blade: about 1.6 units at the camera's usual distance (350), 4 to 28 pixels.
    const float longest = std::clamp(std::round(1.6f * in.f0 * k / 350.0f), 4.0f, 28.0f);
    const int tilesWide = (w + 7) / 8, tilesHigh = (h + 7) / 8;
    const float* m = in.toWorld;
    Set(kRx, m[0], m[1], m[2], 0.0f);
    Set(kRy, m[3], m[4], m[5], 0.0f);
    Set(kRz, m[6], m[7], m[8], 0.0f);
    Set(kRt, m[9], m[10], m[11], 0.0f);
    Set(kProj, in.f0, in.f1, in.cx, in.cy);
    Set(kDecode, in.nearZ, in.farScale, k, 0.0f);
    Set(kPix, static_cast<float>(w), static_cast<float>(h), rows, in.waterTop + 0.05f);
    Set(kBlade, longest, 0.65f * static_cast<float>(std::clamp(g_settings.amount, 0, 100)) / 100.0f, in.flowers, 0.0f);
    Set(kMisc, in.time, held ? 1.0f : 0.0f, static_cast<float>(in.palette), static_cast<float>(maskHeight));
    Set(kWind, in.wind[0], in.wind[1], 0.0f, 0.0f);
    Set(kSteps, in.trample.originX, in.trample.originZ, 1.0f / in.trample.cell, static_cast<float>(TrampleGrid::kSide));
    if (haveCells) {
      Set(kCells, cells->originX, cells->originZ, 1.0f / cells->side, static_cast<float>(cells->width) + 1024.0f * cells->height);
    } else {
      Set(kCells, 0.0f, 0.0f, 0.0f, 0.0f);
    }
    // The tiles' reach: aside within the sway at its most, below within the longest blade.
    const float wind = std::hypot(in.wind[0], in.wind[1]);
    const float sway = std::ceil((0.75f + 0.35f * wind) * longest) + 1.0f;
    Set(kReach, std::ceil(sway / 8.0f), std::floor((7.0f + sway) / 8.0f), std::floor((7.0f + longest) / 8.0f), static_cast<float>(maskHeight));
    const unsigned maskTotal = maskHeight + tilesHigh;
    Set(kInv, 1.0f / w, 1.0f / h, 1.0f / w, 1.0f / maskTotal);
    Set(kInv2, 1.0f / tilesWide, 1.0f / tilesHigh, 1.0f / kCellsSide, 1.0f / TrampleGrid::kSide);

    resource_view textures[kTextures] = {};
    const auto bind = [&](Tex t, resource_view v) {
      if (g_state.textures[t] >= 0) textures[g_state.textures[t]] = v;
    };
    bind(kColor, g_state.color.view);
    bind(kDepth, depth);
    bind(kStepsTex, g_state.steps.view);
    bind(kCellsTex, g_state.cells.view);
    // 1. Where a root can stand, each pixel once.
    bind(kMask, g_state.steps.view);  // not read by this pass; the mask is its target
    RenderLayer_BindPassTo(g_state.program, frame, kPassMask, g_state.mask, g_state.uniforms.data(), textures);
    DrawRows(frame, 0, maskHeight, maskTotal);
    // 2. The tiles with a marked root.
    bind(kMask, RenderLayer_TargetTexture(frame, g_state.mask));
    RenderLayer_BindPassTo(g_state.program, frame, kPassTiles, g_state.tiles, g_state.uniforms.data(), textures);
    DrawRows(frame, 0, tilesHigh, tilesHigh);
    // 3. Each tile's reach, under the mask's rows. The tiles are read through the mask's sampler.
    bind(kMask, RenderLayer_TargetTexture(frame, g_state.tiles));
    RenderLayer_BindPassTo(g_state.program, frame, kPassNear, g_state.mask, g_state.uniforms.data(), textures);
    DrawRows(frame, maskHeight, maskTotal, maskTotal);
    // 4. The blades.
    bind(kMask, RenderLayer_TargetTexture(frame, g_state.mask));
    RenderLayer_BindPass(g_state.program, frame, kPassGrass, g_state.uniforms.data(), textures);
    DrawRows(frame, 0, h, h);
    RenderLayer_MarkGpu(frame, "grass");
    if (!g_state.logged) {
      g_state.logged = true;
      g_host->Log("%s: drawing, blades up to %.0f pixels%s%s", kName, longest, haveCells ? ", on the map's ground only" : "",
                  rows > 1.5f ? ", their roots on every second row" : "");
    }
  }

  void PrepareGrassEffect() {
    RenderLayer_PrepareProgram(kSource);
  }

  void ReleaseGrassEffect(device* device) {
    if (!device || device != g_state.owner) return;
    ReleaseSized();
    Destroy(g_state.steps);
    Destroy(g_state.cells);
    RenderLayer_DestroyProgram(g_state.program);
    g_state = {};
  }
}
