// ResourceNameCache: ResourceMgr::Load(const char*) turns the requested name into the stored one on every call: it
// copies and lower-cases it (StringFormat, ToLower), finds the extension's type, looks up the alias table (Resolve,
// which builds a std::string when there is no alias), prepends the type's prefix (AddResourcePrefix, another
// std::string), builds a ResourceName and searches the type's map. CRenderObject::DrawShadow asks for "shadow.spr" and
// "shadow.act" for every monster, NPC and ground item drawn, every frame: with 100 monsters and their loot this is
// ~5% of the main thread (base game, kill phase of `@monster phreeoni 100`).
// - ResourceMgr::Load(const char*): on the main thread, a name that was already found returns the same CRes, with its
//   lastUse refreshed as the original does on a hit. The answer depends only on the name, the alias table and which
//   resources are loaded; failed loads are never remembered.
// - ResourceMgr::Remove, ClearUnused (both), ClearExpired, UnloadAll and LoadAliases: the only functions that delete a
//   resource or change the aliases (rodecomp: only ResourceMgr.cpp and ResourceAliases.cpp touch m_resources and
//   m_aliases); each one forgets every remembered name, inside the manager's critical section, before it runs.
// Threads: the model loader (CWorld::LoadDeferredModels) and sound also call Load, and a texture created there may
// reach TextureCache::Create -> Remove, so frees are not proven main-thread-only. The cache is only read and filled on
// the main thread, and each lookup holds m_lock, the critical section the original Load holds, so a free on another
// thread either happens before (the cache is already forgotten) or after (the original would have returned the same
// pointer). Other threads go straight to the original.
#include "RoPlugin.h"
#include "OptimizeSwitchApi.h"

#include "Resource/ResourceMgr.h"

#include <cstdint>
#include <string>
#include <unordered_map>
#include <windows.h>

namespace {
  constexpr const char* kName = "ResourceNameCache";

  using LoadFn = CRes* (ResourceMgr::*)(const char*);
  LoadFn g_load;
  void (ResourceMgr::*g_remove)(CRes*);
  void (ResourceMgr::*g_clearUnusedType)(const char*);
  void (ResourceMgr::*g_clearUnused)();
  void (ResourceMgr::*g_clearExpired)();
  void (ResourceMgr::*g_unloadAll)();
  void (ResourceMgr::*g_loadAliases)(int);

  std::uint32_t g_invalidations;  // changed and read under ResourceMgr::m_lock
  std::uint32_t g_seen;           // main thread only, like the map
  std::uint32_t g_optimizeGeneration;
  DWORD g_mainThread;
  std::unordered_map<std::string, CRes*> g_found;
  std::string g_key;

  struct Hook : ResourceMgr {
    // Recursive: the original free functions don't take m_lock themselves, but Load does, and a critical section
    // may be re-entered by its owner.
    void Forget() {
      EnterCriticalSection(&this->m_lock);
      ++g_invalidations;
      LeaveCriticalSection(&this->m_lock);
    }
    CRes* LoadDetour(const char* name) {
      if (!name || GetCurrentThreadId() != g_mainThread || !OptimizeSwitch_Enabled()) {
        return (this->*g_load)(name);
      }
      const std::uint32_t generation = OptimizeSwitch_Generation();
      g_key.assign(name);
      EnterCriticalSection(&this->m_lock);
      if (g_invalidations != g_seen || generation != g_optimizeGeneration) {
        g_found.clear();
        g_seen = g_invalidations;
        g_optimizeGeneration = generation;
      }
      const auto entry = g_found.find(g_key);
      if (entry != g_found.end()) {
        CRes* resource = entry->second;
        resource->lastUse = timeGetTime();
        LeaveCriticalSection(&this->m_lock);
        return resource;
      }
      // Held across the original (which takes it too, recursively) so nothing is freed between its answer and
      // remembering it.
      CRes* resource = (this->*g_load)(name);
      if (resource && g_invalidations == g_seen) {
        g_found.emplace(g_key, resource);
      }
      LeaveCriticalSection(&this->m_lock);
      return resource;
    }
    void RemoveDetour(CRes* resource) {
      Forget();
      (this->*g_remove)(resource);
    }
    void ClearUnusedTypeDetour(const char* extension) {
      Forget();
      (this->*g_clearUnusedType)(extension);
    }
    void ClearUnusedDetour() {
      Forget();
      (this->*g_clearUnused)();
    }
    void ClearExpiredDetour() {
      Forget();
      (this->*g_clearExpired)();
    }
    void UnloadAllDetour() {
      Forget();
      (this->*g_unloadAll)();
    }
    void LoadAliasesDetour(int option) {
      Forget();
      (this->*g_loadAliases)(option);
    }
  };
}

RO_PLUGIN_EXPORT bool RoPlugin_Init(const RoHostApi* host) {
  // RoPlugin_Init runs on the thread that later runs the game loop (before the CRT starts the exe's WinMain).
  g_mainThread = GetCurrentThreadId();
  return ro::Hook(host, static_cast<LoadFn>(&ResourceMgr::Load), &Hook::LoadDetour, g_load, kName) &&
         ro::Hook(host, &ResourceMgr::Remove, &Hook::RemoveDetour, g_remove, kName) &&
         ro::Hook(host, static_cast<void (ResourceMgr::*)(const char*)>(&ResourceMgr::ClearUnused),
                  &Hook::ClearUnusedTypeDetour, g_clearUnusedType, kName) &&
         ro::Hook(host, static_cast<void (ResourceMgr::*)()>(&ResourceMgr::ClearUnused), &Hook::ClearUnusedDetour,
                  g_clearUnused, kName) &&
         ro::Hook(host, &ResourceMgr::ClearExpired, &Hook::ClearExpiredDetour, g_clearExpired, kName) &&
         ro::Hook(host, &ResourceMgr::UnloadAll, &Hook::UnloadAllDetour, g_unloadAll, kName) &&
         ro::Hook(host, &ResourceMgr::LoadAliases, &Hook::LoadAliasesDetour, g_loadAliases, kName);
}
