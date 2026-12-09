// The body and the head of a character are drawn in the order its .imf file gives per action and frame
// (GetSpriteLayerOrder -> CImfRes::GetLayer: for the four directions facing the screen, the layer with priority 1 is
// drawn first, behind the layer with priority 0). data\imf\마법사_남.imf (male mage, also used by its baby and high
// classes) gives the head priority 1 for frames 0-4 of the second attack animation (actions 80, 81, 86 and 87: down,
// down-left, right and down-right) and 0 for frames 5-8, so the head is behind the body for the first half of the
// swing. The female mage's file, and the wizard's and sage's of both sexes, give the head priority 0 for all nine
// frames there.
// CImfRes::Load (hooked) reads the file; for that one file the detour then gives those four actions the female mage's
// order: wherever the head is behind the body, the two priorities are swapped. A file that already has the head in
// front (a corrected data folder) is left as it is.
#include "RoPlugin.h"

#include "Resource/Sprites/ImfResource.h"

#include <cstddef>
#include <cstring>
#include <vector>

namespace {
  constexpr const char* kName = "FixMageHead";
  constexpr const char* kFile = "마법사_남.imf";
  constexpr std::size_t kBody = 0;
  constexpr std::size_t kHead = 1;
  constexpr int kActions[] = {80, 81, 86, 87};

  bool (CImfRes::*g_load)(const char*);

  bool IsMaleMageFile(const char* name) {
    const char* file = name;
    for (const char* at = name; *at != '\0'; ++at) {
      if (*at == '\\' || *at == '/') {
        file = at + 1;
      }
    }
    return _stricmp(file, kFile) == 0;
  }

  struct ImfHook : CImfRes {
    bool LoadDetour(const char* name) {
      const bool loaded = (this->*g_load)(name);
      if (!loaded || name == nullptr || !IsMaleMageFile(name) || this->m_imfData.size() <= kHead) {
        return loaded;
      }
      for (const int action : kActions) {
        if (static_cast<std::size_t>(action) >= this->m_imfData[kBody].size() || static_cast<std::size_t>(action) >= this->m_imfData[kHead].size()) {
          continue;
        }
        std::vector<int>& body = this->m_imfData[kBody][action].priority;
        std::vector<int>& head = this->m_imfData[kHead][action].priority;
        for (std::size_t motion = 0; motion < body.size() && motion < head.size(); ++motion) {
          if (head[motion] == 1 && body[motion] == 0) {
            head[motion] = 0;
            body[motion] = 1;
          }
        }
      }
      return loaded;
    }
  };
}

RO_PLUGIN_EXPORT bool RoPlugin_Init(const RoHostApi* host) {
  return ro::HookVirtual<&CImfRes::Load>(host, &ImfHook::LoadDetour, g_load, kName);
}
