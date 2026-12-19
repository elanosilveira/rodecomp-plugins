// World view culling without the per-frame quadtree walk: WorldViewSpatial::Collect recomputes six planes from
// the view matrix and walks WorldSpatialTree (1365 nodes, 6 plane tests per child) every frame. The planes are
// still computed by Collect (the game's, or a plugin's detour such as ThirdPerson's far plane); only the walk
// CollectNode(root, 0, false) performs is replaced. Its result depends only on the planes and the tree, so:
// - Identical planes on the same tree replay the previous inside/clipped leaf lists in their original order.
// - Otherwise a flat copy of the tree's bounds is walked with the original's classification arithmetic. A plane a
//   node clears by a margin covering float rounding is not tested again below it when every child's box lies in
//   the node's box (checked once per tree), so a moving camera tests only the planes that can still cut.
// Every function that rebuilds or frees the tree's nodes or bounds (Subdivide, RefreshBounds, CopyBounds, the
// destructor) drops the cache, and so does a change of the root's dirty flag. Inserted or removed models change
// no bounds; the leaves' object lists are read live by CView::Render. Recursive CollectNode calls and picking
// (WorldRayQuery, its own walk) run unchanged.
#include "Renderer.h"
#include "OptimizeSwitchApi.h"

#include "Contents/World/WorldModelView.h"
#include "Contents/World/WorldSpatialTree.h"

#include <cmath>
#include <cstring>
#include <vector>

namespace {
  constexpr const char* kName = "RendererCore";
  constexpr int kLeafDepth = 5;
  constexpr unsigned kAllPlanes = 0x3F;

  struct FlatNode {
    float center[3];
    float half[3];
    unsigned first;       // children at first..first+3 (not a leaf)
    unsigned leafBegin;   // leaves of this subtree in g_leaves, original traversal order
    unsigned leafEnd;
    bool contains;        // every child's box lies in this box: a plane this node clears, its children clear
  };

  WorldSpatialTree* g_root;  // tree g_nodes mirrors, nullptr when stale
  int g_rootDirty;           // g_root->dirty when mirrored
  std::vector<FlatNode> g_nodes;
  std::vector<WorldSpatialTree*> g_leaves;

  bool g_hit;  // g_inside/g_clipped hold the walk for g_planes on g_root
  float g_planes[6][4];
  std::vector<WorldSpatialTree*> g_inside;
  std::vector<WorldSpatialTree*> g_clipped;

  void Invalidate() {
    g_root = nullptr;
    g_hit = false;
  }

  bool Within(const FlatNode& inner, const FlatNode& outer) {
    for (int axis = 0; axis < 3; ++axis) {
      if (inner.center[axis] - inner.half[axis] < outer.center[axis] - outer.half[axis] ||
          inner.center[axis] + inner.half[axis] > outer.center[axis] + outer.half[axis]) {
        return false;
      }
    }
    return true;
  }

  void Fill(unsigned index, const WorldSpatialTree* tree, int depth) {
    FlatNode& node = g_nodes[index];
    std::memcpy(node.center, tree->center, sizeof(node.center));
    std::memcpy(node.half, tree->halfSize, sizeof(node.half));
    node.leafBegin = static_cast<unsigned>(g_leaves.size());
    node.first = 0;
    node.contains = false;
    if (depth == kLeafDepth) {
      g_leaves.push_back(const_cast<WorldSpatialTree*>(tree));
      node.leafEnd = node.leafBegin + 1;
      return;
    }
    const unsigned first = static_cast<unsigned>(g_nodes.size());
    g_nodes.resize(first + 4);
    g_nodes[index].first = first;
    bool contains = true;
    for (unsigned child = 0; child < 4; ++child) {
      Fill(first + child, tree->children[child], depth + 1);
      contains = contains && Within(g_nodes[first + child], g_nodes[index]);
    }
    g_nodes[index].contains = contains;
    g_nodes[index].leafEnd = static_cast<unsigned>(g_leaves.size());
  }

  void Build(WorldSpatialTree* root) {
    constexpr unsigned kCount = 1 + 4 + 16 + 64 + 256 + 1024;
    g_nodes.clear();
    g_nodes.reserve(kCount);
    g_leaves.clear();
    g_leaves.reserve(1024);
    g_nodes.resize(1);
    Fill(0, root, 0);
    g_root = root;
    g_rootDirty = root->dirty;
  }

  // ClassifyAxisAligned over the planes in `test` (the rest are cleared by an ancestor), same arithmetic and
  // order per plane. `cleared` receives the tested planes this node clears with margin to spare.
  int Classify(const FlatNode& node, const ModelViewPlanes& view, unsigned test, unsigned& cleared) {
    bool clipped = false;
    cleared = 0;
    for (int plane = 0; plane < 6; ++plane) {
      if (!(test & (1u << plane))) continue;
      const PlaneNormal& n = view.normals[plane];
      const float radius = (std::fabs(n.x * node.half[0]) + std::fabs(n.y * node.half[1])) + std::fabs(n.z * node.half[2]);
      const float distance = ((n.x * node.center[0] + n.y * node.center[1]) + n.z * node.center[2]) + view.planes[plane][3];
      if (!(distance > radius)) {
        if (!(distance > -radius)) return MODEL_VIEW_OUTSIDE;
        clipped = true;
      } else {
        const float scale = std::fabs(n.x * node.center[0]) + std::fabs(n.y * node.center[1]) +
                            std::fabs(n.z * node.center[2]) + std::fabs(view.planes[plane][3]) + radius;
        if (distance - radius > scale * 1e-4f) cleared |= 1u << plane;
      }
    }
    return clipped ? MODEL_VIEW_CLIPPED : MODEL_VIEW_INSIDE;
  }

  void AppendLeaves(const FlatNode& node) {
    g_inside.insert(g_inside.end(), g_leaves.begin() + node.leafBegin, g_leaves.begin() + node.leafEnd);
  }

  // CollectNode(node, depth, false): classify the children of a node not fully inside.
  void Walk(unsigned index, int depth, const ModelViewPlanes& view, unsigned test) {
    const FlatNode& node = g_nodes[index];
    if (depth == kLeafDepth) {
      g_clipped.push_back(g_leaves[node.leafBegin]);
      return;
    }
    for (unsigned child = 0; child < 4; ++child) {
      const unsigned at = node.first + child;
      unsigned cleared;
      const int visibility = Classify(g_nodes[at], view, test, cleared);
      if (visibility == MODEL_VIEW_CLIPPED) {
        Walk(at, depth + 1, view, g_nodes[at].contains ? test & ~cleared : kAllPlanes);
      } else if (visibility == MODEL_VIEW_INSIDE) {
        AppendLeaves(g_nodes[at]);
      }
    }
  }

  void Replay(WorldViewSpatial& view) {
    for (WorldSpatialTree* node : g_inside) view.inside.push_back(node);
    for (WorldSpatialTree* node : g_clipped) view.clipped.push_back(node);
  }

  void (WorldViewSpatial::*g_collectNode)(WorldSpatialTree*, int, bool);
  void (WorldSpatialTree::*g_destroy)();
  void (WorldSpatialTree::*g_subdivide)(int);
  void (WorldSpatialTree::*g_refreshBounds)(int);
  void (WorldSpatialTree::*g_copyBounds)(int, const WorldSpatialTree&);

  struct SpatialHook : WorldViewSpatial {
    void CollectNodeDetour(WorldSpatialTree* node, int depth, bool fullyInside) {
      if (depth != 0 || fullyInside || !OptimizeSwitch_Enabled()) {
        (this->*g_collectNode)(node, depth, fullyInside);
        return;
      }
      if (g_root != node || g_rootDirty != node->dirty) {
        Build(node);
        g_hit = false;
      }
      if (!g_hit || std::memcmp(g_planes, this->planes.planes, sizeof(g_planes)) != 0) {
        g_inside.clear();
        g_clipped.clear();
        Walk(0, 0, this->planes, kAllPlanes);
        std::memcpy(g_planes, this->planes.planes, sizeof(g_planes));
        g_hit = true;
      }
      Replay(*this);
    }
  };

  // Node lifetime and bounds: map load (Subdivide, RefreshBounds/CopyBounds), map exit and world teardown (the
  // destructor, through CWorld::ClearChildren or ~CWorld).
  struct TreeHook : WorldSpatialTree {
    void DestroyDetour() {
      Invalidate();
      (this->*g_destroy)();
    }
    void SubdivideDetour(int depth) {
      Invalidate();
      (this->*g_subdivide)(depth);
    }
    void RefreshBoundsDetour(int depth) {
      (this->*g_refreshBounds)(depth);
      Invalidate();
    }
    void CopyBoundsDetour(int depth, const WorldSpatialTree& source) {
      (this->*g_copyBounds)(depth, source);
      Invalidate();
    }
  };
}

bool InstallSpatialCache(const RoHostApi* host) {
  return ro::Hook(host, &WorldViewSpatial::CollectNode, &SpatialHook::CollectNodeDetour, g_collectNode, kName) &&
         ro::HookNamed(host, "??1WorldSpatialTree@@QAE@XZ", &TreeHook::DestroyDetour, g_destroy, kName) &&
         ro::Hook(host, &WorldSpatialTree::Subdivide, &TreeHook::SubdivideDetour, g_subdivide, kName) &&
         ro::Hook(host, &WorldSpatialTree::RefreshBounds, &TreeHook::RefreshBoundsDetour, g_refreshBounds, kName) &&
         ro::Hook(host, &WorldSpatialTree::CopyBounds, &TreeHook::CopyBoundsDetour, g_copyBounds, kName);
}
