// Antialiasing for the 3D world: smooths the stair-stepped edges of every 3D model (map models, terrain, trees,
// grass, boats), on renderers that support graphics effects (DirectX 9 and 12, through RenderLayer).
// - A late callback of RenderLayer's alpha stage (RenderLayer_AddLateStageCallback): most map models (houses, roofs,
//   trees) have colour-keyed textures, which the game draws in its alpha queues after the opaque world
//   (C3dNode rendering submits A4R4G4B4 textures as alpha), so only that stage sees every model. It runs after every
//   other pass of the stage, whatever the load order, and before additive effects and the interface, which keep their
//   own pixels. Sprites and water are drawn by then too and get the same light filtering.
// - The pass copies the picture and redraws it with FXAA 3.11 Quality (Lottes 2011): luma edge detection over the whole
//   picture with FXAA3_11.h's default settings (edge threshold 0.166, minimum 0.0833, sub-pixel blend 0.75): a search
//   along the edge for its ends, a blend across it by how far the pixel lies from them, and the sub-pixel blend that
//   softens thin details such as grass blades, ropes and spars. Stronger settings also soften texture detail (grass
//   loses its fine pattern). Depth alone would miss edges inside one model and on alpha-tested cards (leaves, grass),
//   which have no depth jump at the visible outline.
// Setting: Antialiasing (0 off).
#include "RoPlugin.h"

#include "RenderLayerApi.h"
#include "../../System/GameControl/GameControlApi.h"

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>
#include <windows.h>

namespace {
  using namespace reshade::api;
  constexpr const char* kName = "Antialiasing";
  const RoHostApi* g_host;
  int g_percent, g_saved;  // the panel's amount and the last saved one, 0..100

  const char kSource[] = R"(
uniform float4 Px;  // 1 / width, 1 / height, strength, unused

texture SourceTexture;
sampler Source { Texture = SourceTexture; MinFilter = LINEAR; MagFilter = LINEAR; MipFilter = POINT; };

struct VSOut { float4 position : SV_Position; float2 uv : TEXCOORD0; };
VSOut VSMain(float2 clip : TEXCOORD0) {
  VSOut o;
  o.position = float4(clip, 0.0, 1.0);
  o.uv = clip * float2(0.5, -0.5) + 0.5;
  return o;
}

float3 Colour(float2 uv) { return tex2Dlod(Source, float4(uv, 0.0, 0.0)).rgb; }
float Luma(float2 uv) { return dot(Colour(uv), float3(0.299, 0.587, 0.114)); }

float4 PSAntialias(VSOut i) : SV_Target {
  float2 uv = i.uv, px = Px.xy;
  float3 centre = Colour(uv);
  float lM = dot(centre, float3(0.299, 0.587, 0.114));
  float lN = Luma(uv + float2(0.0, -px.y)), lS = Luma(uv + float2(0.0, px.y));
  float lW = Luma(uv + float2(-px.x, 0.0)), lE = Luma(uv + float2(px.x, 0.0));
  float lMax = max(lM, max(max(lN, lS), max(lW, lE))), lMin = min(lM, min(min(lN, lS), min(lW, lE)));
  float range = lMax - lMin;
  // Too little contrast to see a step (flat colour, soft texture detail): leave it.
  if (range < max(0.0833, lMax * 0.166)) return float4(centre, 1.0);

  float lNW = Luma(uv - px), lSE = Luma(uv + px);
  float lNE = Luma(uv + float2(px.x, -px.y)), lSW = Luma(uv + float2(-px.x, px.y));
  float lNS = lN + lS, lWE = lW + lE;
  float lNWSW = lNW + lSW, lNESE = lNE + lSE, lNWNE = lNW + lNE, lSWSE = lSW + lSE;
  // Which way the edge runs: compare the second derivatives across rows and columns.
  float edgeH = abs(lNWSW - 2.0 * lW) + 2.0 * abs(lNS - 2.0 * lM) + abs(lNESE - 2.0 * lE);
  float edgeV = abs(lNWNE - 2.0 * lN) + 2.0 * abs(lWE - 2.0 * lM) + abs(lSWSE - 2.0 * lS);
  bool horizontal = edgeH >= edgeV;
  float step = horizontal ? px.y : px.x;
  float l1 = horizontal ? lN : lW, l2 = horizontal ? lS : lE;
  float g1 = l1 - lM, g2 = l2 - lM;
  bool steeper1 = abs(g1) >= abs(g2);
  float scaled = 0.25 * max(abs(g1), abs(g2));
  float local = 0.5 * ((steeper1 ? l1 : l2) + lM);
  if (steeper1) step = -step;

  // Walk along the edge, half a pixel over onto it, both ways until the luma leaves it.
  float2 along = horizontal ? float2(px.x, 0.0) : float2(0.0, px.y);
  float2 start = uv + (horizontal ? float2(0.0, step * 0.5) : float2(step * 0.5, 0.0));
  float2 p1 = start - along, p2 = start + along;
  float e1 = Luma(p1) - local, e2 = Luma(p2) - local;
  bool done1 = abs(e1) >= scaled, done2 = abs(e2) >= scaled;
  // FXAA 3.11 Quality preset 29's strides: long, shallow edges (roof lines, the ground's cell borders) are found whole.
  static const float Stride[11] = {1.0, 1.0, 1.0, 1.0, 1.5, 2.0, 2.0, 2.0, 2.0, 4.0, 8.0};
  [unroll] for (int k = 0; k < 11; ++k) {
    if (!done1) { p1 -= along * Stride[k]; e1 = Luma(p1) - local; done1 = abs(e1) >= scaled; }
    if (!done2) { p2 += along * Stride[k]; e2 = Luma(p2) - local; done2 = abs(e2) >= scaled; }
  }
  float dist1 = horizontal ? uv.x - p1.x : uv.y - p1.y;
  float dist2 = horizontal ? p2.x - uv.x : p2.y - uv.y;
  bool nearer1 = dist1 < dist2;
  float offset = 0.5 - min(dist1, dist2) / (dist1 + dist2);
  // Only blend towards the side the edge's end says is the other surface.
  if (((nearer1 ? e1 : e2) < 0.0) == (lM < local)) offset = 0.0;
  // Sub-pixel detail (a thin spar or rope): blend by how far this pixel stands out from its neighbourhood.
  float average = (2.0 * (lNS + lWE) + lNWSW + lNESE) / 12.0;
  float sub = saturate(abs(average - lM) / range);
  sub = (-2.0 * sub + 3.0) * sub * sub;
  offset = max(offset, sub * sub * 0.75);
  float2 blended = uv + (horizontal ? float2(0.0, offset * step) : float2(offset * step, 0.0));
  return float4(lerp(centre, Colour(blended), Px.z), 1.0);
}

technique Antialias { pass { VertexShader = VSMain; PixelShader = PSAntialias; } }
)";

  struct Vertex { float x, y; };
  constexpr Vertex kTriangle[3] = {{-1.0f, 1.0f}, {3.0f, 1.0f}, {-1.0f, -3.0f}};
  const input_element kInputs[] = {{0, "TEXCOORD", 0, format::r32g32_float, 0, 0}};

  // What the drawing thread reads, handed over by the publish callback (two slots, by index parity).
  struct Published {
    float strength;
  } g_published[2];

  struct State {
    device* owner = nullptr;
    bool failed = false;
    RenderLayerProgram* program = nullptr;
    int px = -1, source = -1;
    std::vector<unsigned char> uniforms;
    resource copy = {};
    resource_view copyView = {};
    unsigned width = 0, height = 0;
    format copyFormat = format::unknown;
  } g_state;

  void ReleaseCopy() {
    if (g_state.copyView != 0) g_state.owner->destroy_resource_view(g_state.copyView);
    if (g_state.copy != 0) g_state.owner->destroy_resource(g_state.copy);
    g_state.copy = {};
    g_state.copyView = {};
    g_state.width = g_state.height = 0;
  }

  void Release(device* d, void*) {
    if (!d || d != g_state.owner) return;
    ReleaseCopy();
    RenderLayer_DestroyProgram(g_state.program);
    g_state = {};
  }

  bool Fail(device* d, const char* why) {
    g_host->Log("%s: unavailable (%s)", kName, why);
    Release(g_state.owner, nullptr);
    g_state.owner = d;
    g_state.failed = true;
    return false;
  }

  bool Prepare(const RenderLayerFrame& frame) {
    if (g_state.owner != frame.device) {
      Release(g_state.owner, nullptr);
      g_state.owner = frame.device;
    }
    if (g_state.failed) return false;
    if (!g_state.program) {
      std::string errors;
      g_state.program = RenderLayer_CreateProgram(frame.device, frame.format, kSource, kInputs, 1, errors);
      if (!g_state.program) {
        g_host->Log("%s: shader: %s", kName, errors.c_str());
        return Fail(frame.device, "its shader could not be built");
      }
      g_state.px = RenderLayer_Uniform(g_state.program, "Px");
      g_state.source = RenderLayer_Texture(g_state.program, "SourceTexture");
      if (g_state.px < 0 || g_state.source < 0)
        return Fail(frame.device, "missing shader inputs");
      g_state.uniforms.assign(RenderLayer_UniformSize(g_state.program), 0);
      g_host->Log("%s: ready", kName);
    }
    if (g_state.width != frame.width || g_state.height != frame.height || g_state.copyFormat != frame.format) {
      ReleaseCopy();
      const resource_desc desc(frame.width, frame.height, 1, 1, frame.format, 1, memory_heap::default_,
                               resource_usage::copy_dest | resource_usage::shader_resource);
      if (!frame.device->create_resource(desc, nullptr, resource_usage::shader_resource, &g_state.copy) ||
          !frame.device->create_resource_view(g_state.copy, resource_usage::shader_resource,
                                              resource_view_desc(format_to_default_typed(frame.format)), &g_state.copyView))
        return Fail(frame.device, "the picture could not be copied");
      g_state.width = frame.width;
      g_state.height = frame.height;
      g_state.copyFormat = frame.format;
    }
    return true;
  }

  void Publish(void*) {
    Published& out = g_published[RenderLayer_PublishIndex() & 1];
    static gamecontrol::Eased eased;
    out.strength = eased.Step(g_percent / 100.0f, GetTickCount64(), 0.18f);
  }

  bool Wanted(unsigned published, unsigned stage) {
    return stage == RenderLayerStage_Alpha && g_published[published & 1].strength > 0.0f;
  }

  void Stage(const RenderLayerFrame& frame, RenderLayerStage stage, void*) {
    const Published& in = g_published[frame.publishedIndex & 1];
    if (stage != RenderLayerStage_Alpha || in.strength <= 0.0f || !Prepare(frame)) return;
    RenderLayer_MarkGpu(frame, "before antialiasing");
    if (!RenderLayer_CopyTarget(frame, g_state.copy)) return;
    const float px[4] = {1.0f / frame.width, 1.0f / frame.height, in.strength, 0.0f};
    std::memcpy(g_state.uniforms.data() + g_state.px, px, sizeof(px));
    resource_view views[1] = {};
    views[g_state.source] = g_state.copyView;
    RenderLayer_BindPass(g_state.program, frame, 0, g_state.uniforms.data(), views);
    RenderLayer_Draw(frame, kTriangle, 3, sizeof(Vertex));
    RenderLayer_MarkGpu(frame, "antialiasing");
  }

  void Reset(CGameMode&, int) { g_percent = g_saved; }
  const gamecontrol::PanelControl kControls[] = {
    {L"Antialiasing (%)", gamecontrol::ControlKind::Range, nullptr, 0, 100,
     [](CGameMode&) { return g_percent; }, [](CGameMode&, int value) { g_percent = value; }},
    {L"Restore saved antialiasing", gamecontrol::ControlKind::Action, nullptr, 0, 0, nullptr, Reset},
  };
  const gamecontrol::ExtensionPanel kPanel = {
    L"Antialiasing", L"Smooths the edges of every 3D model, houses and grass included. Changes fade in; Save keeps them.", kControls,
    static_cast<unsigned>(std::size(kControls)), [](CGameMode&, wchar_t* text, unsigned size) {
      swprintf_s(text, size, L"%s   |   DX9 / DX12", g_state.failed ? L"Unavailable on this device" : g_percent ? L"On" : L"Off");
    }};
}

RO_PLUGIN_EXPORT const gamecontrol::ExtensionPanel* GameControl_GetPanelV1() { return &kPanel; }

RO_PLUGIN_EXPORT const char* GameControl_PanelSettingsV1(bool written) {
  static char text[48];
  if (written) {
    g_saved = g_percent;
    return text;
  }
  std::snprintf(text, sizeof(text), "{\"Antialiasing\":%d}", g_percent);
  return text;
}

RO_PLUGIN_EXPORT bool RoPlugin_Init(const RoHostApi* host) {
  g_host = host;
  g_saved = g_percent = static_cast<int>(std::clamp(host->SettingInt(kName, "Antialiasing"), 0ll, 100ll));
  RenderLayer_PrepareProgram(kSource);
  RenderLayer_SetStageDemand(&Stage, &Wanted);
  if (!RenderLayer_AddPublishCallback(&Publish, nullptr) || !RenderLayer_AddLateStageCallback(&Stage, nullptr) ||
      !RenderLayer_AddReleaseCallback(&Release, nullptr))
    return false;
  host->Log(g_percent ? "%s: smoothing 3D edges at %d%%" : "%s: off, nothing to do", kName, g_percent);
  return true;
}
