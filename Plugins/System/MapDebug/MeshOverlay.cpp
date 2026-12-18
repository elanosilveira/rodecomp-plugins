#include "MeshOverlay.h"

#include "Client/Mode/CGameMode.h"
#include "Contents/Camera/Camera.h"
#include "Contents/Models/ModelActor.h"
#include "Render/Renderer.h"
#include "Resource/Models/ModelMesh.h"

#include <algorithm>
#include <vector>

namespace modeldebug {
namespace {
struct Point {
  float x, y;
  bool visible;
};

// Keep scratch capacity between frames, but never retain a model or mesh pointer.
std::vector<Point> g_points;
std::vector<std::uint32_t> g_edges;

void DrawEdges(const ModelMesh& mesh, const Point* points, MeshLine line) {
  // An edge shared by two triangles must have the same opacity as a boundary edge.
  g_edges.clear();
  g_edges.reserve(static_cast<std::size_t>(mesh.faceCount) * 3);
  for (int i = 0; i < mesh.faceCount; ++i) {
    const auto& v = mesh.faces[i].vertices;
    if (v[0] >= mesh.vertexCount || v[1] >= mesh.vertexCount || v[2] >= mesh.vertexCount) continue;
    for (int j = 0; j < 3; ++j) {
      const auto a = v[j], b = v[(j + 1) % 3];
      if (a == b || !points[a].visible || !points[b].visible) continue;
      g_edges.push_back((std::uint32_t(std::min(a, b)) << 16) | std::max(a, b));
    }
  }
  std::sort(g_edges.begin(), g_edges.end());
  const auto end = std::unique(g_edges.begin(), g_edges.end());
  for (auto it = g_edges.begin(); it != end; ++it) {
    const auto& a = points[*it >> 16];
    const auto& b = points[*it & 0xFFFF];
    line(a.x, a.y, b.x, b.y, 1.25f, 0xD040E8FFu);
  }
}

void DrawNode(const C3dNode& node, const matrix& parentView, bool vertices, bool faces, MeshLine line) {
  // Match C3dNodeV1/V2::Draw: the animated transform is relative to the parent, not the actor.
  matrix view;
  view.Compose(node.transform, parentView);
  const auto* mesh = node.mesh;
  if (mesh && mesh->vertexCount > 0 && (vertices || mesh->faceCount > 0)) {
    const auto first = g_points.size();
    for (int i = 0; i < mesh->vertexCount; ++i) {
      RenderVertex p;
      g_renderer->Project(mesh->vertices[i].data(), view.values, p);
      g_points.push_back({p.x, p.y, p.rhw > 0 && p.z > 0 && p.z < 1});
    }
    if (faces && mesh->faceCount > 0) DrawEdges(*mesh, g_points.data() + first, line);
    if (!vertices) g_points.clear();
  }
  for (const auto* child : node.children) if (child) DrawNode(*child, view, vertices, faces, line);
}
}  // namespace

void DrawMeshOverlay(CGameMode& game, C3dActor& actor, bool vertices, bool faces, MeshLine line, MeshRect rect) {
  if (!vertices && !faces) return;
  if (actor.dirty == 1) actor.UpdateMatrix();
  matrix view;
  view.Compose(actor.transform, game.camera->frame.view);
  g_points.clear();
  if (const auto* v2 = dynamic_cast<const C3dActorV2*>(&actor)) {
    for (const auto* root : v2->roots) if (root) DrawNode(*root, view, vertices, faces, line);
  } else if (const auto* v1 = dynamic_cast<const C3dActorV1*>(&actor); v1 && v1->root) {
    DrawNode(*v1->root, view, vertices, faces, line);
  }

  // Mark every vertex, including unreferenced ones, above the edges of all nodes.
  if (vertices) {
    for (const auto& p : g_points) {
      if (p.visible) rect(p.x - 2, p.y - 2, 4, 4, 0xFFFFE34Du);
    }
  }
}
}  // namespace modeldebug
