// Scene Inspector (GameControl > MapDebug): a dark, Unity-style window listing every 3D model of the
// map (Hierarchy) and everything known about the selected one (Inspector: transform, bounds, map placement, renderer
// state, node tree with mesh sizes and textures). Over the world, the selected model gets an orange bounding box,
// its axes (X red, Y green, Z blue) and a label; the Boxes mode adds the other models' boxes in blue. Alt+click in
// the game selects the model under the cursor (the smallest box on screen that contains it).
//
// Everything runs on the game thread: Frame is called from MapDebug's CMode::DrawFadeIn detour after the world is
// queued, and the window belongs to the game thread, so its messages are dispatched by the game's own loop. The
// window paints a snapshot built in Frame, never the game's objects, so a map change between frames can't be read
// half-way. Selection is a model pointer, checked against CWorld::models every frame.
#include "ModelDebug.h"
#include "MeshOverlay.h"

#include "RoPlugin.h"
#include "Client/Application/ApplicationWindow.h"
#include "Client/Mode/CGameMode.h"
#include "Client/Mode/ModeMessage.h"
#include "Contents/Camera/Camera.h"
#include "Contents/Models/ModelActor.h"
#include "Contents/World/World.h"
#include "Render/Primitives/RenderQueues.h"
#include "Render/Renderer.h"
#include "Render/Textures/Texture.h"
#include "Render/Textures/TextureCache.h"
#include "Resource/Models/ModelMesh.h"
#include "Resource/ResourceMgr.h"
#include "Resource/World/TerrainResource.h"
#include "Resource/World/WorldResource.h"
#include "TexturePreview.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <map>
#include <set>
#include <stdexcept>
#include <string>
#include <tuple>
#include <vector>

namespace modeldebug {
const wchar_t* const kBoxNames[4] = {L"Off", L"Selected", L"Nearby", L"All"};

namespace {
using J = jsoncons::ojson;
constexpr auto obj = jsoncons::json_object_arg;
constexpr char kName[] = "MapDebug";
constexpr float kNearby = 150.0f;  // world units (30 walk cells) around the player

const RoHostApi* g_host;
bool g_shown;
int g_boxes = 1;
constexpr std::string_view boxIds[] = {"off", "selected", "nearby", "all"};
bool g_labels = true;
bool g_showVertices, g_showFaces;
C3dActor* g_selected;
C3dActor* g_hovered;
std::string g_map;
bool g_altWasDown;

// ---------------------------------------------------------------------------------------------------------------
// What the inspector shows, built from the game's objects in Frame.
enum class Kind { Text, Vec, Header };
struct Field {
  Kind kind;
  std::wstring label;
  std::wstring text;
  float v[3];
  int depth;  // node tree indentation
  int textureIndex = -1;
};
struct Section {
  std::wstring title;
  std::vector<Field> fields;
};
struct Row {
  C3dActor* actor;
  int index;
  std::wstring name;
  std::wstring file;
};
struct Snapshot {
  std::wstring map;
  std::vector<Row> rows;
  int v1 = 0, v2 = 0;
  int selectedRow = -1;
  std::wstring title;   // selected model's name
  std::wstring subtitle;
  std::vector<Section> sections;
  std::vector<const CTexture*> textures;  // identities only outside Frame and Query
} g_snap;

std::wstring Wide(const char* text, size_t size, UINT codePage = 949) {
  size = strnlen(text, size);
  if (!size) return {};
  const int n = MultiByteToWideChar(codePage, 0, text, int(size), nullptr, 0);
  std::wstring result(n, L'\0');
  MultiByteToWideChar(codePage, 0, text, int(size), result.data(), n);
  return result;
}
std::wstring Wide(const std::string& text) { return Wide(text.data(), text.size()); }
std::string Utf8(const std::wstring& text) {
  if (text.empty()) return {};
  const int n = WideCharToMultiByte(CP_UTF8, 0, text.data(), int(text.size()), nullptr, 0, nullptr, nullptr);
  std::string result(n, '\0');
  WideCharToMultiByte(CP_UTF8, 0, text.data(), int(text.size()), result.data(), n, nullptr, nullptr);
  return result;
}
std::wstring Format(const wchar_t* format, ...) {
  wchar_t buffer[512];
  va_list args;
  va_start(args, format);
  _vsnwprintf_s(buffer, _TRUNCATE, format, args);
  va_end(args);
  return buffer;
}
std::wstring BaseName(const std::wstring& path) {
  const auto slash = path.find_last_of(L"\\/");
  return slash == path.npos ? path : path.substr(slash + 1);
}

// Model -> its RSW placement. CreateWorldModel copies the placement's position into the model, so the position's bits
// identify it (the RSW index, C3dActor::color, is -1 before RSW 2.7).
std::map<std::tuple<float, float, float>, const WorldModelRecord*> g_records;
const WorldModelRecord* Record(const C3dActor& actor) {
  const auto found = g_records.find({actor.position.x, actor.position.y, actor.position.z});
  return found == g_records.end() ? nullptr : found->second;
}
void LoadRecords(CGameMode& game) {
  g_records.clear();
  const auto* file = reinterpret_cast<const char*>(game.SendMsg(MM_QUERYRSWNAME, 0, 0, 0, 0));
  auto* res = file ? static_cast<C3dWorldRes*>(ResourceMgr::Instance().Load(file)) : nullptr;
  if (!res) return;
  for (const auto* record : res->models) g_records.emplace(std::make_tuple(record->position.x, record->position.y, record->position.z), record);
}

bool IsV2(const C3dActor& actor) { return dynamic_cast<const C3dActorV2*>(&actor) != nullptr; }

struct MeshSummary {
  int vertices = 0, faces = 0;
  std::map<const CTexture*, int> indices;
};
void AddNode(Section& section, const C3dNode& node, int depth, MeshSummary& meshInfo, Snapshot& s) {
  const auto* mesh = node.mesh;
  int twoSided = 0;
  if (mesh) for (int i = 0; i < mesh->faceCount; ++i) twoSided += mesh->faces[i].twoSided != 0;
  std::wstring text = mesh ? Format(L"%d verts  ·  %d faces%s", mesh->vertexCount, mesh->faceCount,
                                    twoSided ? Format(L"  ·  %d two-sided", twoSided).c_str() : L"")
                           : L"no mesh";
  if (node.alpha < 1.0f) text += Format(L"  ·  alpha %.2f", node.alpha);
  section.fields.push_back({Kind::Text, Wide(node.name), text, {}, depth});
  if (mesh) {
    meshInfo.vertices += mesh->vertexCount;
    meshInfo.faces += mesh->faceCount;
  }
  for (const auto* texture : node.textures) {
    if (!texture) continue;
    const auto [it, added] = meshInfo.indices.try_emplace(texture, int(s.textures.size()));
    if (added) s.textures.push_back(texture);
    section.fields.push_back({Kind::Text, L"textures", BaseName(Wide(texture->m_name, sizeof(texture->m_name))),
                              {}, depth + 1, it->second});
  }
  for (const auto* child : node.children) if (child) AddNode(section, *child, depth + 1, meshInfo, s);
}

void Inspect(CGameMode& game, const C3dActor& actor, int index, Snapshot& s) {
  s.sections.clear();
  s.textures.clear();
  const auto* record = Record(actor);
  s.title = record ? Wide(record->name, sizeof(record->name)) : L"";
  if (s.title.empty()) s.title = Format(L"Model %d", index);
  s.subtitle = Format(L"#%d  ·  %s  ·  %s", index, IsV2(actor) ? L"RSM2 (C3dActorV2)" : L"RSM1 (C3dActorV1)",
                      record ? Wide(record->model, sizeof(record->model)).c_str() : L"no RSW record");

  Section transform{L"Transform"};
  transform.fields.push_back({Kind::Vec, L"Position", {}, {actor.position.x, actor.position.y, actor.position.z}});
  transform.fields.push_back({Kind::Vec, L"Rotation", {}, {actor.rotation.x, actor.rotation.y, actor.rotation.z}});
  transform.fields.push_back({Kind::Vec, L"Scale", {}, {actor.scale.x, actor.scale.y, actor.scale.z}});
  transform.fields.push_back({Kind::Vec, L"Offset", {}, {actor.offset.x, actor.offset.y, actor.offset.z}});
  const auto& terrain = *game.scene->terrain;
  const int column = int(actor.position.x) / terrain.cellSize + terrain.width / 2;
  const int row = int(actor.position.z) / terrain.cellSize + terrain.height / 2;
  transform.fields.push_back({Kind::Text, L"Walk cell", Format(L"%d, %d", column, row)});
  if (game.camera) {
    const auto& eye = game.camera->frame.eye;
    const float dx = actor.position.x - eye.x, dy = actor.position.y - eye.y, dz = actor.position.z - eye.z;
    transform.fields.push_back({Kind::Text, L"Camera distance", Format(L"%.1f", std::sqrt(dx * dx + dy * dy + dz * dz))});
  }
  s.sections.push_back(std::move(transform));

  Section bounds{L"Bounds (world)"};
  const float* lo = actor.minimum;
  const float* hi = actor.maximum;
  bounds.fields.push_back({Kind::Vec, L"Center", {}, {(lo[0] + hi[0]) / 2, (lo[1] + hi[1]) / 2, (lo[2] + hi[2]) / 2}});
  bounds.fields.push_back({Kind::Vec, L"Size", {}, {hi[0] - lo[0], hi[1] - lo[1], hi[2] - lo[2]}});
  bounds.fields.push_back({Kind::Vec, L"Min", {}, {lo[0], lo[1], lo[2]}});
  bounds.fields.push_back({Kind::Vec, L"Max", {}, {hi[0], hi[1], hi[2]}});
  const auto& o = actor.oriented;
  bounds.fields.push_back({Kind::Vec, L"Model size", {}, {o.halfSize[0] * 2, o.halfSize[1] * 2, o.halfSize[2] * 2}});
  s.sections.push_back(std::move(bounds));

  Section placement{L"Map placement (RSW)"};
  if (record) {
    placement.fields.push_back({Kind::Text, L"Name", Wide(record->name, sizeof(record->name))});
    placement.fields.push_back({Kind::Text, L"Model file", Wide(record->model, sizeof(record->model))});
    placement.fields.push_back({Kind::Text, L"Root node", Wide(record->node, sizeof(record->node))});
    placement.fields.push_back({Kind::Text, L"Animation", Format(L"type %d  ·  playback %d  ·  speed %.2f", record->animationType, record->animation, record->animationSpeed)});
    placement.fields.push_back({Kind::Text, L"Flag", Format(L"%u", record->flag)});
  } else {
    placement.fields.push_back({Kind::Text, L"Record", L"none (not loaded from the map file)"});
  }
  placement.fields.push_back({Kind::Text, L"RSW index", actor.color == 0xFFFFFFFFu ? L"-1 (RSW before 2.7)" : Format(L"%u", actor.color)});
  s.sections.push_back(std::move(placement));

  Section renderer{L"Renderer"};
  renderer.fields.push_back({Kind::Text, L"Enabled", actor.enabled ? L"yes" : L"no"});
  renderer.fields.push_back({Kind::Text, L"Occlusion", Format(L"%s%s", actor.occlusionEnabled ? L"fades when in front of the player" : L"off",
                                                                actor.occluded ? L"  ·  occluding now" : L"")});
  renderer.fields.push_back({Kind::Text, L"Alpha", Format(L"%u", actor.alpha)});
  constexpr const wchar_t* shades[] = {L"unlit", L"flat", L"smooth"};
  renderer.fields.push_back({Kind::Text, L"Shading", actor.shade >= 0 && actor.shade < 3 ? shades[actor.shade] : Format(L"%d", actor.shade)});
  renderer.fields.push_back({Kind::Text, L"Command mode", Format(L"%u", actor.commandMode)});
  renderer.fields.push_back({Kind::Text, L"Playback", Format(L"%d  ·  speed %.2f", actor.playback, actor.speed)});
  renderer.fields.push_back({Kind::Text, L"Collision volumes", Format(L"%u", unsigned(actor.volumes.size()))});
  renderer.fields.push_back({Kind::Text, L"Address", Format(L"%p", static_cast<const void*>(&actor))});
  s.sections.push_back(std::move(renderer));

  Section nodes{L"Nodes"};
  MeshSummary summary;
  if (const auto* v2 = dynamic_cast<const C3dActorV2*>(&actor)) {
    for (const auto* root : v2->roots) if (root) AddNode(nodes, *root, 0, summary, s);
  } else if (const auto* v1 = dynamic_cast<const C3dActorV1*>(&actor); v1 && v1->root) {
    AddNode(nodes, *v1->root, 0, summary, s);
  }
  nodes.fields.insert(nodes.fields.begin(), {Kind::Header, L"Total", Format(L"%d verts  ·  %d faces", summary.vertices, summary.faces)});
  s.sections.push_back(std::move(nodes));

  Section texturesSection{Format(L"Textures (%u)", unsigned(s.textures.size()))};
  for (int i = 0; i < int(s.textures.size()); ++i) {
    const auto* texture = s.textures[i];
    texturesSection.fields.push_back({Kind::Text, BaseName(Wide(texture->m_name, sizeof(texture->m_name))),
                                      Format(L"%u×%u  (stored %u×%u)", texture->m_width, texture->m_height,
                                             texture->m_textureWidth, texture->m_textureHeight), {}, 0, i});
  }
  s.sections.push_back(std::move(texturesSection));
}

// ---------------------------------------------------------------------------------------------------------------
// World gizmos: screen-space quads in the no-depth queue, like the terrain overlay.
constexpr int kChunk = 8192;
std::vector<RenderVertex> g_vertices;
std::uint16_t g_indices[kChunk * 6];

bool Project(CGameMode& game, const float* p, float& x, float& y) {
  RenderVertex v;
  g_renderer->Project(p, game.camera->frame.view.values, v);
  if (!(v.rhw > 0 && v.z > 0 && v.z < 1)) return false;
  x = v.x;
  y = v.y;
  return true;
}
void Quad(float x0, float y0, float x1, float y1, float x2, float y2, float x3, float y3, std::uint32_t color) {
  if (std::max({x0, x1, x2, x3}) < 0 || std::min({x0, x1, x2, x3}) >= g_renderer->viewport.width ||
      std::max({y0, y1, y2, y3}) < 0 || std::min({y0, y1, y2, y3}) >= g_renderer->viewport.height) return;
  const float xs[] = {x0, x1, x2, x3}, ys[] = {y0, y1, y2, y3};
  for (int k = 0; k < 4; ++k) g_vertices.push_back({xs[k], ys[k], 0.000001f, 0.999999f, {color}, 0xFF000000u, 0, 0});
}
void Line(float ax, float ay, float bx, float by, float width, std::uint32_t color) {
  float dx = bx - ax, dy = by - ay;
  const float length = std::sqrt(dx * dx + dy * dy);
  if (length < 0.5f) return;
  dx *= width * 0.5f / length;
  dy *= width * 0.5f / length;
  Quad(ax - dy, ay + dx, bx - dy, by + dx, ax + dy, ay - dx, bx + dy, by - dx, color);
}
void Rect(float x, float y, float w, float h, std::uint32_t color) { Quad(x, y, x + w, y, x, y + h, x + w, y + h, color); }
void Line3(CGameMode& game, const float* a, const float* b, float width, std::uint32_t color) {
  float ax, ay, bx, by;
  if (Project(game, a, ax, ay) && Project(game, b, bx, by)) Line(ax, ay, bx, by, width, color);
}
void Box(CGameMode& game, const C3dActor& actor, float width, std::uint32_t color) {
  // corners[] follows FinishBounds: bit 0 = x max, bit 1 = y max, bit 2 = z max.
  constexpr int edges[12][2] = {{0, 1}, {2, 3}, {4, 5}, {6, 7}, {0, 2}, {1, 3}, {4, 6}, {5, 7}, {0, 4}, {1, 5}, {2, 6}, {3, 7}};
  for (const auto& e : edges) Line3(game, actor.corners[e[0]].values, actor.corners[e[1]].values, width, color);
}

// 5x7 bitmap glyphs (DebugTools' style) for labels: digits, '#' and a few letters.
const unsigned char* Glyph(char c) {
  static constexpr unsigned char digits[10][7] = {
    {14, 17, 19, 21, 25, 17, 14}, {4, 12, 4, 4, 4, 4, 14}, {14, 17, 1, 2, 4, 8, 31}, {30, 1, 1, 14, 1, 1, 30},
    {2, 6, 10, 18, 31, 2, 2},     {31, 16, 16, 30, 1, 1, 30}, {14, 16, 16, 30, 17, 17, 14}, {31, 1, 2, 4, 8, 8, 8},
    {14, 17, 17, 14, 17, 17, 14}, {14, 17, 17, 15, 1, 1, 14}};
  static constexpr unsigned char hash[7] = {10, 10, 31, 10, 31, 10, 10};
  static constexpr unsigned char dash[7] = {0, 0, 0, 31, 0, 0, 0};
  static constexpr unsigned char space[7] = {};
  if (c >= '0' && c <= '9') return digits[c - '0'];
  if (c == '#') return hash;
  if (c == '-') return dash;
  return space;
}
void Label(float x, float y, const char* text, std::uint32_t background) {
  const int n = int(std::strlen(text));
  const float scale = 2, advance = 6 * scale;
  Rect(x - 4, y - 4, n * advance + 6, 7 * scale + 8, background);
  for (int i = 0; i < n; ++i) {
    const auto* g = Glyph(text[i]);
    for (int r = 0; r < 7; ++r)
      for (int c = 0; c < 5;) {
        if (!(g[r] & (16 >> c))) { ++c; continue; }
        const int start = c++;
        while (c < 5 && (g[r] & (16 >> c))) ++c;
        Rect(x + i * advance + start * scale, y + r * scale, (c - start) * scale, scale, 0xFFFFFFFFu);
      }
  }
}
void LabelAbove(CGameMode& game, const C3dActor& actor, int index, std::uint32_t background) {
  // Above the box: world Y increases downwards, so minimum[1] is the top.
  const float top[3] = {(actor.minimum[0] + actor.maximum[0]) / 2, actor.minimum[1], (actor.minimum[2] + actor.maximum[2]) / 2};
  float x, y;
  if (!Project(game, top, x, y)) return;
  char text[16];
  std::snprintf(text, sizeof(text), "#%d", index);
  Label(x - std::strlen(text) * 6, y - 26, text, background);
}
void Axes(CGameMode& game, const C3dActor& actor) {
  const float* c = actor.oriented.center;
  const float length = std::max({actor.oriented.halfSize[0], actor.oriented.halfSize[1], actor.oriented.halfSize[2], 5.0f}) * 1.25f;
  const vector3d* axes[] = {&actor.oriented.u, &actor.oriented.v, &actor.oriented.w};
  constexpr std::uint32_t colors[] = {0xFFE8403Au, 0xFF8BD93Au, 0xFF3A8FE8u};  // Unity's X red, Y green, Z blue
  for (int i = 0; i < 3; ++i) {
    // World Y points down; draw the green axis upwards on screen like an editor.
    const float sign = i == 1 ? -1.0f : 1.0f;
    const float end[3] = {c[0] + axes[i]->x * length * sign, c[1] + axes[i]->y * length * sign, c[2] + axes[i]->z * length * sign};
    Line3(game, c, end, 3, colors[i]);
    float x, y;
    if (Project(game, end, x, y)) Rect(x - 4, y - 4, 8, 8, colors[i]);
  }
}
void Submit() {
  const int quads = int(g_vertices.size() / 4);
  for (int first = 0; first < quads; first += kChunk) {
    const int count = std::min(kChunk, quads - first);
    auto* cmd = g_renderer->AcquireCommand();
    cmd->vertices = g_vertices.data() + first * 4;
    cmd->indices = g_indices;
    cmd->vertexCount = count * 4;
    cmd->indexCount = count * 6;
    cmd->texture = g_texMgr.Default();
    g_renderer->noDepthCustomBlendQueue.push_back({1.f, cmd});
  }
}

// The model under screen point (x, y): the smallest projected box containing it.
C3dActor* Pick(CGameMode& game, float x, float y) {
  C3dActor* best = nullptr;
  float bestArea = 0;
  for (auto* model : game.scene->models) {
    if (!model) continue;
    float minX = 1e9f, minY = 1e9f, maxX = -1e9f, maxY = -1e9f;
    int seen = 0;
    for (const auto& corner : model->corners) {
      float px, py;
      if (!Project(game, corner.values, px, py)) continue;
      ++seen;
      minX = std::min(minX, px), maxX = std::max(maxX, px), minY = std::min(minY, py), maxY = std::max(maxY, py);
    }
    if (seen < 8 || x < minX || x > maxX || y < minY || y > maxY) continue;
    const float area = (maxX - minX) * (maxY - minY);
    if (!best || area < bestArea) best = model, bestArea = area;
  }
  return best;
}
bool CursorInViewport(float& x, float& y) {
  POINT p;
  RECT client;
  if (!GetCursorPos(&p) || !ScreenToClient(hWnd, &p) || !GetClientRect(hWnd, &client) || client.right <= 0 || client.bottom <= 0) return false;
  if (p.x < 0 || p.y < 0 || p.x >= client.right || p.y >= client.bottom) return false;
  x = float(p.x) * g_renderer->viewport.width / client.right;
  y = float(p.y) * g_renderer->viewport.height / client.bottom;
  return true;
}
bool GameFocused() {
  DWORD pid = 0;
  GetWindowThreadProcessId(GetForegroundWindow(), &pid);
  return pid == GetCurrentProcessId();
}

// ---------------------------------------------------------------------------------------------------------------
// The window: dark theme like GameControl's panel, 96-DPI logical units.
HWND g_window;
constexpr int W = 980, H = 640, kTitle = 38, kSplit = 330, kRow = 22, kListTop = kTitle + 34;
constexpr COLORREF chrome = RGB(24, 24, 24), editor = RGB(31, 31, 31), line = RGB(48, 48, 48), field = RGB(42, 42, 42),
                   ink = RGB(214, 214, 214), dim = RGB(140, 140, 140), white = RGB(255, 255, 255), accent = RGB(44, 93, 135),
                   accentLine = RGB(0, 120, 212), orange = RGB(255, 152, 0), sectionBg = RGB(37, 37, 38),
                   xTag = RGB(176, 60, 52), yTag = RGB(104, 160, 52), zTag = RGB(52, 108, 176), hoverBg = RGB(45, 46, 48);
HFONT g_font, g_bold, g_mono, g_title, g_small;
int g_listScroll, g_inspectorScroll, g_dpi = 96;
constexpr int kVisibleRows = (H - kListTop) / kRow, kTrackHeight = H - kListTop, kTrackLeft = kSplit - 15;
int g_dragOffset = -1;
int MaxScroll() { return std::max(0, int(g_snap.rows.size()) - kVisibleRows); }
int ThumbHeight() {
  return std::max(24, MulDiv(kTrackHeight, kVisibleRows, MaxScroll() + kVisibleRows));
}
void DragThumb(int y) {
  const int travel = kTrackHeight - ThumbHeight();
  if (travel > 0) g_listScroll = MulDiv(std::clamp(y - kListTop - g_dragOffset, 0, travel), MaxScroll(), travel);
}
struct Preview {
  int index = -1;
  const CTexture* source = nullptr;
  std::wstring title;
  TexturePreview image;
  bool loaded = false;
} g_preview;
int g_previewRequest = -1;
void ClearPreview() {
  g_previewRequest = -1;
  g_preview = {};
}
void OpenPreview(int index) {
  ClearPreview();
  const auto* texture = g_snap.textures[index];
  g_preview.index = index;
  g_preview.source = texture;
  g_preview.title = Wide(texture->m_name, sizeof(texture->m_name)) + Format(L"  ·  %u×%u", texture->m_width, texture->m_height);
  g_preview.loaded = LoadTexturePreview(*texture, g_preview.image);
}
int Px(int n) { return MulDiv(n, g_dpi, 96); }
int Logical(int n) { return MulDiv(n, 96, g_dpi); }
enum class Hit { None, Close, Boxes, Labels, Vertices, Faces, Copy, Row, Track, Thumb, Texture, Back };
struct Button { RECT box; Hit hit; int value; };
std::vector<Button> g_buttons;
Button g_hover{};

void Fill(HDC dc, RECT r, COLORREF c) {
  SetDCBrushColor(dc, c);
  FillRect(dc, &r, static_cast<HBRUSH>(GetStockObject(DC_BRUSH)));
}
void Text(HDC dc, HFONT font, COLORREF color, RECT r, const std::wstring& text, UINT align = DT_LEFT) {
  SelectObject(dc, font);
  SetTextColor(dc, color);
  DrawTextW(dc, text.c_str(), int(text.size()), &r, DT_NOPREFIX | DT_SINGLELINE | DT_VCENTER | DT_END_ELLIPSIS | align);
}
int Hovered(Hit hit, int value) {
  return g_hover.hit == hit && g_hover.value == value;
}
void Pill(HDC dc, RECT r, const std::wstring& text, bool on, Hit hit, int value) {
  Fill(dc, r, on ? accent : Hovered(hit, value) ? hoverBg : field);
  Text(dc, g_font, on ? white : ink, r, text, DT_CENTER);
  g_buttons.push_back({r, hit, value});
}

std::wstring InspectorText() {
  std::wstring out = g_snap.title + L"\r\n" + g_snap.subtitle + L"\r\n";
  for (const auto& s : g_snap.sections) {
    out += L"\r\n[" + s.title + L"]\r\n";
    for (const auto& f : s.fields) {
      out += std::wstring(f.depth * 2, L' ') + f.label + L": ";
      out += f.kind == Kind::Vec ? Format(L"%.3f, %.3f, %.3f", f.v[0], f.v[1], f.v[2]) : f.text;
      out += L"\r\n";
    }
  }
  return out;
}
void CopyInspector() {
  const auto text = InspectorText();
  if (!OpenClipboard(g_window)) return;
  EmptyClipboard();
  if (HGLOBAL memory = GlobalAlloc(GMEM_MOVEABLE, (text.size() + 1) * sizeof(wchar_t))) {
    std::memcpy(GlobalLock(memory), text.c_str(), (text.size() + 1) * sizeof(wchar_t));
    GlobalUnlock(memory);
    if (!SetClipboardData(CF_UNICODETEXT, memory)) GlobalFree(memory);
  }
  CloseClipboard();
}

void Paint(HDC dc) {
  g_buttons.clear();
  SetBkMode(dc, TRANSPARENT);
  Fill(dc, {0, 0, W, H}, editor);

  // Title bar: name, gizmos, copy, close.
  Fill(dc, {0, 0, W, kTitle}, chrome);
  Fill(dc, {0, kTitle - 1, W, kTitle}, line);
  Text(dc, g_bold, white, {14, 0, 200, kTitle}, L"Scene Inspector");
  Text(dc, g_small, dim, {136, 0, 230, kTitle}, g_snap.map);
  Text(dc, g_small, dim, {238, 0, 274, kTitle}, L"Boxes");
  for (int i = 0; i < 4; ++i) Pill(dc, {274 + i * 66, 8, 336 + i * 66, kTitle - 8}, kBoxNames[i], g_boxes == i, Hit::Boxes, i);
  Pill(dc, {546, 8, 604, kTitle - 8}, L"Labels", g_labels, Hit::Labels, 0);
  Pill(dc, {608, 8, 676, kTitle - 8}, L"Vertices", g_showVertices, Hit::Vertices, 0);
  Pill(dc, {680, 8, 738, kTitle - 8}, L"Faces", g_showFaces, Hit::Faces, 0);
  Pill(dc, {748, 8, 840, kTitle - 8}, L"Copy details", false, Hit::Copy, 0);
  Text(dc, g_small, dim, {844, 0, W - 44, kTitle}, L"Alt+click: pick", DT_RIGHT);
  const RECT close = {W - 38, 0, W, kTitle};
  Fill(dc, close, Hovered(Hit::Close, 0) ? RGB(232, 17, 35) : chrome);
  Text(dc, g_font, white, close, L"✕", DT_CENTER);
  g_buttons.push_back({close, Hit::Close, 0});

  // Hierarchy.
  Fill(dc, {0, kTitle, kSplit, H}, sectionBg);
  Fill(dc, {kSplit, kTitle, kSplit + 1, H}, line);
  Text(dc, g_bold, ink, {12, kTitle, kSplit, kListTop - 4}, L"Hierarchy");
  Text(dc, g_small, dim, {90, kTitle, kSplit - 12, kListTop - 4},
       Format(L"%u models  ·  %d RSM1  ·  %d RSM2", unsigned(g_snap.rows.size()), g_snap.v1, g_snap.v2), DT_RIGHT);
  g_listScroll = std::clamp(g_listScroll, 0, MaxScroll());
  const int rowRight = MaxScroll() ? kTrackLeft : kSplit;
  if (MaxScroll()) {
    const RECT track{kTrackLeft, kListTop, kSplit, H};
    const int height = ThumbHeight();
    const int top = kListTop + MulDiv(g_listScroll, kTrackHeight - height, MaxScroll());
    Fill(dc, track, chrome);
    Fill(dc, {kTrackLeft + 2, top, kSplit - 2, top + height},
         g_dragOffset >= 0 ? accentLine : Hovered(Hit::Thumb, 0) ? ink : dim);
    g_buttons.push_back({track, Hit::Track, 0});
    g_buttons.push_back({{kTrackLeft, top, kSplit, top + height}, Hit::Thumb, 0});
  }
  for (int i = 0; i < kVisibleRows && g_listScroll + i < int(g_snap.rows.size()); ++i) {
    const int index = g_listScroll + i;
    const auto& row = g_snap.rows[index];
    const RECT r = {0, kListTop + i * kRow, rowRight, kListTop + (i + 1) * kRow};
    const bool selected = index == g_snap.selectedRow;
    if (selected) Fill(dc, r, accent);
    else if (Hovered(Hit::Row, index)) Fill(dc, r, hoverBg);
    if (row.actor == g_hovered) Fill(dc, {0, r.top, 3, r.bottom}, orange);
    Text(dc, g_mono, selected ? white : dim, {10, r.top, 58, r.bottom}, Format(L"%d", row.index), DT_RIGHT);
    Text(dc, g_font, selected ? white : ink, {66, r.top, 200, r.bottom}, row.name);
    Text(dc, g_small, selected ? white : dim, {204, r.top, rowRight - 10, r.bottom}, row.file, DT_RIGHT);
    g_buttons.push_back({r, Hit::Row, index});
  }

  // Inspector.
  const int left = kSplit + 18, right = W - 18;
  if (g_snap.selectedRow < 0) {
    Text(dc, g_font, dim, {left, kTitle, right, H}, L"Select a model in the hierarchy, or Alt+click it in the game.", DT_CENTER);
    return;
  }
  if (g_preview.index >= 0) {
    Pill(dc, {left, kTitle + 12, left + 82, kTitle + 36}, L"‹  Back", false, Hit::Back, 0);
    Text(dc, g_bold, ink, {left + 94, kTitle + 12, right, kTitle + 36}, g_preview.title);
    DrawTexturePreview(dc, {left, kTitle + 48, right, H - 18}, g_preview.image);
    return;
  }
  HRGN clip = CreateRectRgn(Px(kSplit + 1), Px(kTitle), Px(W), Px(H));
  SelectClipRgn(dc, clip);
  int y = kTitle + 12 - g_inspectorScroll;
  Fill(dc, {left, y + 4, left + 12, y + 16}, orange);
  Text(dc, g_title, white, {left + 20, y, right, y + 24}, g_snap.title);
  y += 26;
  Text(dc, g_small, dim, {left, y, right, y + 18}, g_snap.subtitle);
  y += 26;
  const int labelW = 150, valueX = left + labelW;
  for (const auto& s : g_snap.sections) {
    Fill(dc, {left - 8, y, right + 8, y + 24}, sectionBg);
    Fill(dc, {left - 8, y + 23, right + 8, y + 24}, line);
    Text(dc, g_bold, ink, {left, y, right, y + 24}, L"▾  " + s.title);
    y += 30;
    for (const auto& f : s.fields) {
      if (y + 20 <= kTitle || y >= H) { y += kRow; continue; }
      if (f.textureIndex >= 0) {
        const RECT r{left, std::max(kTitle, y), right, std::min(H, y + 20)};
        if (Hovered(Hit::Texture, f.textureIndex)) Fill(dc, r, hoverBg);
        const int x = f.depth ? valueX : left;
        if (f.depth) Text(dc, g_small, dim, {left + std::min(f.depth * 16, 80), y, x, y + 20}, L"Texture");
        Text(dc, g_font, RGB(110, 190, 255), {x, y, f.depth ? right - 70 : left + 284, y + 20}, f.depth ? f.text : f.label);
        if (!f.depth) Text(dc, g_mono, ink, {left + 290, y, right - 70, y + 20}, f.text);
        Text(dc, g_small, dim, {right - 68, y, right, y + 20}, L"Preview  ›", DT_RIGHT);
        g_buttons.push_back({r, Hit::Texture, f.textureIndex});
        y += kRow;
        continue;
      }
      const int indent = f.depth * 16;
      Text(dc, f.kind == Kind::Header ? g_bold : g_font, ink, {left + indent, y, valueX - 6, y + 20}, f.label);
      if (f.kind == Kind::Vec) {
        const int cell = (right - valueX) / 3;
        constexpr COLORREF tags[] = {xTag, yTag, zTag};
        constexpr const wchar_t* names[] = {L"X", L"Y", L"Z"};
        for (int k = 0; k < 3; ++k) {
          const int x = valueX + k * cell;
          Fill(dc, {x, y + 1, x + 16, y + 19}, tags[k]);
          Text(dc, g_small, white, {x, y + 1, x + 16, y + 19}, names[k], DT_CENTER);
          Fill(dc, {x + 16, y + 1, x + cell - 6, y + 19}, field);
          Text(dc, g_mono, white, {x + 22, y + 1, x + cell - 10, y + 19}, Format(L"%.3f", f.v[k]));
        }
      } else {
        Text(dc, g_mono, white,
             {std::max(valueX, left + indent + 120), y, right, y + 20}, f.text);
      }
      y += 22;
    }
    y += 8;
  }
  const int content = y + g_inspectorScroll - kTitle;
  const int maxScroll = std::max(0, content - (H - kTitle));
  if (g_inspectorScroll > maxScroll) {
    g_inspectorScroll = maxScroll;
    InvalidateRect(g_window, nullptr, FALSE);
  }
  SelectClipRgn(dc, nullptr);
  DeleteObject(clip);
}

void Select(C3dActor* actor);

LRESULT CALLBACK Proc(HWND window, UINT msg, WPARAM wp, LPARAM lp) {
  const auto point = [&](LPARAM p) { return POINT{Logical(short(LOWORD(p))), Logical(short(HIWORD(p)))}; };
  const auto hit = [&](POINT p) {
    for (int i = int(g_buttons.size()) - 1; i >= 0; --i) if (PtInRect(&g_buttons[i].box, p)) return i;
    return -1;
  };
  switch (msg) {
  case WM_MOUSEACTIVATE: return MA_NOACTIVATE;
  case WM_NCHITTEST: {
    POINT p = {short(LOWORD(lp)), short(HIWORD(lp))};
    ScreenToClient(window, &p);
    const POINT q = {Logical(p.x), Logical(p.y)};
    return q.y < kTitle && hit(q) < 0 ? HTCAPTION : HTCLIENT;
  }
  case WM_MOUSEMOVE: {
    if (g_dragOffset >= 0) {
      DragThumb(point(lp).y);
      InvalidateRect(window, nullptr, FALSE);
      return 0;
    }
    const int h = hit(point(lp));
    const Button next = h >= 0 ? g_buttons[h] : Button{};
    if (!Hovered(next.hit, next.value)) {
      g_hover = next;
      InvalidateRect(window, nullptr, FALSE);
      TRACKMOUSEEVENT track = {sizeof(track), TME_LEAVE, window, 0};
      TrackMouseEvent(&track);
    }
    return 0;
  }
  case WM_SETCURSOR:
    if (LOWORD(lp) == HTCLIENT) {
      POINT p;
      GetCursorPos(&p);
      ScreenToClient(window, &p);
      const int h = hit({Logical(p.x), Logical(p.y)});
      SetCursor(LoadCursorW(nullptr, MAKEINTRESOURCEW(h >= 0 || g_dragOffset >= 0 ? 32649 : 32512)));
      return TRUE;
    }
    break;
  case WM_LBUTTONUP:
  case WM_CANCELMODE:
  case WM_CAPTURECHANGED:
    if (g_dragOffset >= 0) {
      g_dragOffset = -1;
      if (GetCapture() == window) ReleaseCapture();
      InvalidateRect(window, nullptr, FALSE);
    }
    return 0;
  case WM_MOUSELEAVE: g_hover = {}; InvalidateRect(window, nullptr, FALSE); return 0;
  case WM_LBUTTONDOWN: {
    const int h = hit(point(lp));
    if (h < 0) return 0;
    const auto b = g_buttons[h];
    switch (b.hit) {
    case Hit::Close: Show(false); break;
    case Hit::Boxes: g_boxes = b.value; break;
    case Hit::Labels: g_labels = !g_labels; break;
    case Hit::Vertices: g_showVertices = !g_showVertices; break;
    case Hit::Faces: g_showFaces = !g_showFaces; break;
    case Hit::Track:
    case Hit::Thumb:
      g_dragOffset = b.hit == Hit::Thumb ? point(lp).y - b.box.top : ThumbHeight() / 2;
      SetCapture(window);
      if (b.hit == Hit::Track) DragThumb(point(lp).y);
      break;
    case Hit::Texture: g_previewRequest = b.value; break;
    case Hit::Back: ClearPreview(); break;
    case Hit::Copy: CopyInspector(); break;
    case Hit::Row: Select(g_snap.rows[b.value].actor); break;
    default: break;
    }
    InvalidateRect(window, nullptr, FALSE);
    return 0;
  }
  case WM_MOUSEWHEEL: {
    POINT p = {short(LOWORD(lp)), short(HIWORD(lp))};
    ScreenToClient(window, &p);
    const int notches = GET_WHEEL_DELTA_WPARAM(wp) / WHEEL_DELTA;
    if (Logical(p.x) < kSplit) g_listScroll = std::clamp(g_listScroll - notches * 3, 0, MaxScroll());
    else if (g_preview.index < 0) g_inspectorScroll = std::max(0, g_inspectorScroll - notches * 66);
    InvalidateRect(window, nullptr, FALSE);
    return 0;
  }
  case WM_ERASEBKGND: return 1;
  case WM_PAINT: {
    PAINTSTRUCT ps;
    HDC target = BeginPaint(window, &ps), dc = CreateCompatibleDC(target);
    HBITMAP image = CreateCompatibleBitmap(target, Px(W), Px(H));
    auto old = SelectObject(dc, image);
    SetMapMode(dc, MM_ANISOTROPIC);
    SetWindowExtEx(dc, W, H, nullptr);
    SetViewportExtEx(dc, Px(W), Px(H), nullptr);
    Paint(dc);
    SetMapMode(dc, MM_TEXT);
    BitBlt(target, 0, 0, Px(W), Px(H), dc, 0, 0, SRCCOPY);
    SelectObject(dc, old);
    DeleteObject(image);
    DeleteDC(dc);
    EndPaint(window, &ps);
    return 0;
  }
  case WM_CLOSE: Show(false); return 0;
  }
  return DefWindowProcW(window, msg, wp, lp);
}

bool CreateInspector() {
  if (g_window) return true;
  WNDCLASSW cls = {};
  cls.lpfnWndProc = Proc;
  cls.lpszClassName = L"RoMapDebugInspector";
  cls.hInstance = GetModuleHandleW(L"MapDebug.dll");
  cls.hCursor = LoadCursorW(nullptr, MAKEINTRESOURCEW(32512));
  if (!RegisterClassW(&cls) && GetLastError() != ERROR_CLASS_ALREADY_EXISTS) {
    g_host->Log("%s: inspector window class unavailable", kName);
    return false;
  }
  RECT r;
  GetWindowRect(hWnd, &r);
  MONITORINFO info = {sizeof(info)};
  GetMonitorInfoW(MonitorFromWindow(hWnd, MONITOR_DEFAULTTONEAREST), &info);
  HDC dc = GetDC(hWnd);
  g_dpi = GetDeviceCaps(dc, LOGPIXELSY);
  ReleaseDC(hWnd, dc);
  const RECT& work = info.rcWork;
  g_dpi = std::min({g_dpi, int(96 * (work.right - work.left) / W), int(96 * (work.bottom - work.top) / H)});
  const int x = std::clamp<int>(r.left + Px(24), work.left, work.right - Px(W));
  const int y = std::clamp<int>(r.top + Px(60), work.top, work.bottom - Px(H));
  g_window = CreateWindowExW(WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE, cls.lpszClassName, L"Scene Inspector", WS_POPUP | WS_BORDER,
                             x, y, Px(W), Px(H), hWnd, nullptr, cls.hInstance, nullptr);
  if (!g_window) {
    g_host->Log("%s: inspector window creation failed (%lu)", kName, GetLastError());
    return false;
  }
  const auto font = [](int weight, const wchar_t* family, int size) {
    return CreateFontW(-size, 0, 0, 0, weight, FALSE, FALSE, FALSE, DEFAULT_CHARSET, 0, 0, CLEARTYPE_QUALITY, 0, family);
  };
  g_font = font(FW_NORMAL, L"Segoe UI", 13);
  g_bold = font(FW_SEMIBOLD, L"Segoe UI", 13);
  g_mono = font(FW_NORMAL, L"Consolas", 13);
  g_title = font(FW_SEMIBOLD, L"Segoe UI", 19);
  g_small = font(FW_NORMAL, L"Segoe UI", 11);
  return true;
}

void Select(C3dActor* actor) {
  ClearPreview();
  g_selected = actor;
  g_inspectorScroll = 0;
}

void Rebuild(CGameMode& game) {
  auto& s = g_snap;
  const auto& models = game.scene->models;
  // Model slots can be empty during deferred loading; only live slots have hierarchy rows.
  size_t matched = 0;
  for (int i = 0; i < int(models.size()); ++i) {
    if (!models[i]) continue;
    if (matched == s.rows.size() || s.rows[matched].index != i || s.rows[matched].actor != models[i]) {
      matched = s.rows.size() + 1;
      break;
    }
    ++matched;
  }
  if (matched != s.rows.size()) {
    g_buttons.clear();
    s.rows.clear();
    s.v1 = s.v2 = 0;
    for (int i = 0; i < int(models.size()); ++i) {
      auto* m = models[i];
      if (!m) continue;
      const auto* record = Record(*m);
      std::wstring name = record ? Wide(record->name, sizeof(record->name)) : L"";
      std::wstring file = record ? BaseName(Wide(record->model, sizeof(record->model))) : L"";
      if (name.empty()) name = file.empty() ? L"(unnamed)" : file;
      (IsV2(*m) ? s.v2 : s.v1)++;
      s.rows.push_back({m, i, std::move(name), std::move(file)});
    }
  }
  s.map = Wide(game.MapName());
  s.selectedRow = -1;
  for (int i = 0; i < int(s.rows.size()); ++i) if (s.rows[i].actor == g_selected) s.selectedRow = i;
  if (s.selectedRow >= 0) {
    Inspect(game, *g_selected, s.rows[s.selectedRow].index, s);
    if (g_preview.index >= 0 && (g_preview.index >= int(s.textures.size()) || s.textures[g_preview.index] != g_preview.source))
      ClearPreview();
    if (g_previewRequest >= 0 && g_previewRequest < int(s.textures.size())) OpenPreview(g_previewRequest);
  } else {
    s.sections.clear();
    s.textures.clear();
    s.title.clear();
    s.subtitle.clear();
  }
  g_previewRequest = -1;
  g_listScroll = std::min(g_listScroll, MaxScroll());
}
}  // namespace

bool Install(const RoHostApi* host) {
  g_host = host;
  for (int q = 0; q < kChunk; ++q) {
    constexpr int order[] = {0, 1, 2, 2, 1, 3};
    for (int k = 0; k < 6; ++k) g_indices[q * 6 + k] = static_cast<std::uint16_t>(q * 4 + order[k]);
  }
  return true;
}
bool Shown() { return g_shown; }
void Show(bool shown) {
  g_shown = shown && CreateInspector();
  if (!g_shown) {
    ClearPreview();
    if (g_dragOffset >= 0 && GetCapture() == g_window) ReleaseCapture();
    g_dragOffset = -1;
  }
  if (g_window) ShowWindow(g_window, g_shown ? SW_SHOWNOACTIVATE : SW_HIDE);
}
int Boxes() { return g_boxes; }
void SetBoxes(int boxes) { g_boxes = std::clamp(boxes, 0, 3); }

bool Labels() { return g_labels; }
void SetLabels(bool labels) { g_labels = labels; }

bool Vertices() { return g_showVertices; }
void SetVertices(bool vertices) { g_showVertices = vertices; }
bool Faces() { return g_showFaces; }
void SetFaces(bool faces) { g_showFaces = faces; }

static void SyncScene(CGameMode& game) {
  if (g_map != game.mapName) {
    g_map = game.mapName;
    Select(nullptr);
    g_hovered = nullptr;
    g_snap = {};
    g_listScroll = 0;
    g_buttons.clear();
    LoadRecords(game);
  }
  const auto& models = game.scene->models;
  if (g_hovered && std::find(models.begin(), models.end(), g_hovered) == models.end()) g_hovered = nullptr;
  if (g_selected && std::find(models.begin(), models.end(), g_selected) == models.end()) Select(nullptr);
}

void Frame(CGameMode& game) {
  SyncScene(game);
  const auto& models = game.scene->models;
  g_hovered = nullptr;
  if (!g_shown && !g_selected && g_boxes < 2) return;

  // Alt: hover highlight; Alt+click: select.
  const bool alt = (GetAsyncKeyState(VK_MENU) & 0x8000) != 0;
  float cx, cy;
  if (g_shown && alt && GameFocused() && CursorInViewport(cx, cy)) {
    g_hovered = Pick(game, cx, cy);
    const bool click = (GetAsyncKeyState(VK_LBUTTON) & 0x8000) != 0;
    if (click && !g_altWasDown && g_hovered) {
      Select(g_hovered);
    }
    g_altWasDown = click;
  } else {
    g_altWasDown = false;
  }

  // Gizmos.
  g_vertices.clear();
  if (g_selected && (g_showVertices || g_showFaces))
    DrawMeshOverlay(game, *g_selected, g_showVertices, g_showFaces, Line, Rect);
  if (g_boxes >= 2) {
    float px = 0, pz = 0;
    int column, row;
    game.PlayerCell(&column, &row);
    game.CellCenter(column, row, px, pz);
    for (int i = 0; i < int(models.size()); ++i) {
      const auto* m = models[i];
      if (!m || m == g_selected || m == g_hovered) continue;
      const float dx = m->position.x - px, dz = m->position.z - pz;
      if (g_boxes == 2 && dx * dx + dz * dz > kNearby * kNearby) continue;
      Box(game, *m, 1.5f, 0x9050A8FFu);
      if (g_labels && g_boxes == 2) LabelAbove(game, *m, i, 0xA0203040u);
    }
  }
  const auto indexOf = [&](const C3dActor* m) { return int(std::find(models.begin(), models.end(), m) - models.begin()); };
  if (g_hovered && g_hovered != g_selected) {
    Box(game, *g_hovered, 2.0f, 0xFFFFFFFFu);
    if (g_labels) LabelAbove(game, *g_hovered, indexOf(g_hovered), 0xE0505050u);
  }
  if (g_selected && g_boxes >= 1) {
    Box(game, *g_selected, 2.5f, 0xFFFF9800u);
    Axes(game, *g_selected);
    if (g_labels) LabelAbove(game, *g_selected, indexOf(g_selected), 0xF0C06000u);
  }
  Submit();

  // The window's snapshot, four times a second (and at once after a pick or a selection change).
  static ULONGLONG next;
  static const C3dActor* shownSelection;
  const ULONGLONG now = GetTickCount64();
  if (g_shown && (now >= next || shownSelection != g_selected || g_hovered || g_previewRequest >= 0)) {
    next = now + 250;
    shownSelection = g_selected;
    Rebuild(game);
    // Bring a model picked in the game into view in the hierarchy.
    if (g_snap.selectedRow >= 0 && (g_snap.selectedRow < g_listScroll || g_snap.selectedRow >= g_listScroll + kVisibleRows) && g_altWasDown)
      g_listScroll = std::clamp(g_snap.selectedRow - kVisibleRows / 2, 0, MaxScroll());
    InvalidateRect(g_window, nullptr, FALSE);
  }
}

static void NodeTextures(const C3dNode& node, std::set<const CTexture*>& textures) {
  for (const auto* texture : node.textures) if (texture) textures.insert(texture);
  for (const auto* child : node.children) if (child) NodeTextures(*child, textures);
}

void CollectTextures(CGameMode& game, std::set<const CTexture*>& textures) {
  for (const auto* actor : game.scene->models) {
    if (const auto* v2 = dynamic_cast<const C3dActorV2*>(actor)) {
      for (const auto* root : v2->roots) if (root) NodeTextures(*root, textures);
    } else if (const auto* v1 = dynamic_cast<const C3dActorV1*>(actor); v1 && v1->root) {
      NodeTextures(*v1->root, textures);
    }
  }
}

static J Model(CGameMode& game, int index, bool detail) {
  const auto* actor = game.scene->models[index];
  const auto* record = Record(*actor);
  const auto& p = actor->position;
  std::wstring name = record ? Wide(record->name, sizeof(record->name)) : L"";
  const auto file = record ? Wide(record->model, sizeof(record->model)) : L"";
  if (name.empty()) name = file.empty() ? L"(unnamed)" : BaseName(file);
  J result(obj, {{"index", index}, {"name", Utf8(name)}, {"file", Utf8(file)},
                 {"position", J(jsoncons::json_array_arg, {p.x, p.y, p.z})}, {"x", p.x}, {"y", p.y}, {"z", p.z},
                 {"version", IsV2(*actor) ? 2 : 1}, {"selected", actor == g_selected}, {"hovered", actor == g_hovered}});
  if (!detail) return result;
  Snapshot snapshot{};
  Inspect(game, *actor, index, snapshot);
  J sections(obj);
  for (const auto& s : snapshot.sections) {
    J fields(jsoncons::json_array_arg);
    for (const auto& f : s.fields) {
      J item(obj, {{"label", Utf8(f.label)}});
      if (f.kind == Kind::Vec) item.insert_or_assign("xyz", J(jsoncons::json_array_arg, {f.v[0], f.v[1], f.v[2]}));
      else item.insert_or_assign("value", Utf8(f.text));
      if (f.depth) item.insert_or_assign("depth", f.depth);
      if (f.textureIndex >= 0) item.insert_or_assign("texture_index", f.textureIndex);
      fields.push_back(std::move(item));
    }
    sections.insert_or_assign(Utf8(s.title), std::move(fields));
  }
  result.insert_or_assign("title", Utf8(snapshot.title));
  result.insert_or_assign("subtitle", Utf8(snapshot.subtitle));
  result.insert_or_assign("sections", std::move(sections));
  return result;
}

J Query(CGameMode& game, std::string_view id, const J& args) {
  SyncScene(game);
  const auto& models = game.scene->models;
  const auto checked = [&](uint64_t index) {
    if (index >= models.size() || !models[size_t(index)]) throw std::invalid_argument("index is outside the scene's models.");
    return int(index);
  };
  if (id == "models") {
    if (args.contains("index")) return Model(game, checked(args.at("index").as<uint64_t>()), true);
    J rows(jsoncons::json_array_arg);
    rows.reserve(models.size());
    for (int i = 0; i < int(models.size()); ++i) if (models[i]) rows.push_back(Model(game, i, false));
    return rows;
  }
  if (id == "select_model") {
    const auto index = args.at("index").as<int64_t>();
    Select(index == -1 ? nullptr : models[checked(index)]);
  } else if (id == "pick_model") {
    if (!game.camera || !g_renderer) throw std::runtime_error("Viewport unavailable.");
    const float x = args.at("x").as<float>(), y = args.at("y").as<float>();
    if (x >= g_renderer->viewport.width || y >= g_renderer->viewport.height) throw std::invalid_argument("Outside viewport.");
    auto* picked = Pick(game, x, y);
    if (!picked) throw std::invalid_argument("No model under that screen point.");
    Select(picked);
  } else if (id == "preview_texture") {
    const auto index = args.at("index").as<int64_t>();
    if (index == -1) ClearPreview();
    else {
      if (!g_selected) throw std::invalid_argument("Select a model first.");
      Rebuild(game);
      if (index < 0 || index >= int64_t(g_snap.textures.size())) throw std::invalid_argument("Invalid model texture index.");
      Show(true);
      if (!Shown()) throw std::runtime_error("Cannot open Scene Inspector.");
      OpenPreview(int(index));
    }
  } else if (id == "gizmos") {
    int boxes = g_boxes;
    if (args.contains("boxes")) {
      const auto value = args.at("boxes").as<std::string>();
      const auto it = std::find(std::begin(boxIds), std::end(boxIds), value);
      if (it == std::end(boxIds)) throw std::invalid_argument("boxes must be off, selected, nearby or all.");
      boxes = int(it - boxIds);
    }
    if (args.contains("show")) {
      const bool show = args.at("show").as<bool>();
      Show(show);
      if (show && !Shown()) throw std::runtime_error("Cannot open Scene Inspector.");
    }
    SetBoxes(boxes);
    SetLabels(args.get_value_or<bool>("labels", g_labels));
    SetVertices(args.get_value_or<bool>("vertices", g_showVertices));
    SetFaces(args.get_value_or<bool>("faces", g_showFaces));
    if (args.contains("hierarchy_scroll")) {
      Rebuild(game);
      g_listScroll = int(std::min<uint64_t>(args.at("hierarchy_scroll").as<uint64_t>(), MaxScroll()));
    }
  }
  if (g_shown && (id == "gizmos" || id == "preview_texture")) InvalidateRect(g_window, nullptr, FALSE);
  J result(obj, {{"shown", g_shown}, {"boxes", boxIds[g_boxes].data()}, {"labels", g_labels}, {"models", models.size()},
                 {"vertices", g_showVertices}, {"faces", g_showFaces}, {"hierarchy_scroll", g_listScroll},
                 {"hierarchy_visible_rows", kVisibleRows}, {"preview_texture", g_preview.index}, {"preview_loaded", g_preview.loaded}});
  if (g_preview.index >= 0) result.insert_or_assign("preview_title", Utf8(g_preview.title));
  if (g_selected) {
    const int index = int(std::find(models.begin(), models.end(), g_selected) - models.begin());
    result.insert_or_assign("selected", Model(game, index, id != "status"));
  } else result.insert_or_assign("selected", J::null());
  if (id == "status") {
    int v1 = 0, v2 = 0;
    for (const auto* actor : models) if (actor) ++(IsV2(*actor) ? v2 : v1);
    result.insert_or_assign("rsm1", v1);
    result.insert_or_assign("rsm2", v2);
  }
  return result;
}
}  // namespace modeldebug
