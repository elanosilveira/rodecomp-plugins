// Small bug fixes (NEMO FixItemDescBug, FixTetraVortex, FixActDelay). NEMO AddChecksToZcUseSkill and
// FixAchievementCounters need nothing here: this client's CGameMode::ReceiveSkillUse checks every actor pointer it
// uses, and UIAchWnd draws each category name next to its own gauge (gauges[1..6] in category order).
// - ItemDescBrackets: WrapRichText (item descriptions, tooltips, balloons with colour codes) keeps a "[...]" run on
//   one line: at a '[' it measures to the next ']' and, when that run passes the line end, moves the line end back
//   by the run's length. A '[' without a closing ']' measures against _mbsstr's null result and wraps the line at a
//   nonsense position. The function is hooked with a copy without that loop that never calls the original (NEMO's jnz -> jmp), so brackets wrap
//   like any other text.
// - TetraVortexBlack: CRagEffect::TetraVortexPillar (kind 4) gives its frame-fade primitive the eight
//   effect\tv-1..8.bmp textures; NEMO empties those names, which leaves the effect without them, as the black
//   screen comes from those images. After the original, the primitive's texture count is set to 0.
// - ActDelay: a .act's frame delay comes from CActRes as a float per action; NEMO FixActDelay drops one skipped
//   comparison in old clients' CRenderObject::UpdateMotion. In this client the comparison is gone (the pattern is
//   not found), so nothing is needed.
#include "RoPlugin.h"

#include "Client/Input/InputCharset.h"
#include "Client/Input/Language.h"
#include "Contents/Effects/Core/RagEffect.h"
#include "Contents/Effects/Primitives/EffectPrim.h"
#include "Contents/Items/ItemInfo.h"
#include "Render/Text/TextContext.h"
#include "UI/Text/TextWrapping.h"
#include "Utility/Text/TextTokens.h"

#include <cstdint>
#include <cstring>
#include <string>
#include <vector>

namespace {
  constexpr const char* kName = "ClientFixes";

  void AppendRange(std::vector<std::string>& lines, const char* first, const char* last) {
    lines.push_back(std::string(first, last));
  }

  bool HexColorToken(const char* text, const char* end) {
    if (*text != '^' || end - text <= 6) {
      return false;
    }
    for (int index = 1; index <= 6; ++index) {
      if (g_colorHexDigit[static_cast<signed char>(text[index])] == 0) {
        return false;
      }
    }
    return true;
  }

  // WrapRichText without the "[...]" keep-together loop.
  void WrapRichTextDetour(const char* text, std::vector<std::string>& lines, int width, bool carriageReturns) {
    const char* begin = text;
    const char* current = text;
    const char* end = text + std::strlen(text);
    const char* limit = text + width;
    const char* breakAt = text;
    const char* marker = text + TextContext::Marker(text, static_cast<unsigned>(end - text));

    while (current < end) {
      if (carriageReturns && *current == '\r') {
        AppendRange(lines, begin, current++);
        while (current < end && *current == '\n') {
          ++current;
        }
        begin = current;
        limit = current + width;
        continue;
      }

      int length;
      int id;
      if (HexColorToken(current, end)) {
        current += 7;
        limit += 7;
        breakAt = current;
      } else if (ParseItemIdTag(current, end, length, id)) {
        AppendRange(lines, begin, current);
        current += length;
        limit += length;
        begin = current;
        if (id != 0) {
          ITEM_INFO item;
          item.SetItemId(id);
          char name[260];
          int capacity = sizeof(name);
          item.GetIdDisplayName(name, capacity, 0);
          lines.push_back(std::string(name));
        }
      } else {
        current = g_serverLanguage->NextChar(current, static_cast<int>(end - current));
      }

      while (*current == ' ') {
        ++current;
        breakAt = current;
      }
      while (*current == ']') {
        ++current;
        breakAt = current;
      }

      if (current >= limit || *current == '\n') {
        const bool newline = *current == '\n';
        const char* split = newline ? ++current : breakAt;
        breakAt = split;
        if (split > begin) {
          AppendRange(lines, begin, split);
          begin = split;
        } else {
          AppendRange(lines, begin, current);
          begin = current;
        }
        limit = begin + width;
      }
    }

    if (begin < current) {
      AppendRange(lines, begin, current);
    }

    if (g_inlineCharset && marker && *marker != '\0' && marker < end) {
      for (std::size_t index = 1; index < lines.size(); ++index) {
        const int skip = HexColorToken(lines[index].data(), lines[index].data() + lines[index].size()) ? 7 : 0;
        const char* where = lines[index].data() + skip;
        lines[index].insert(where - lines[index].data(), marker, 3);
      }
    }
  }

  decltype(&WrapRichText) g_wrapRichText;  // never called: the copy replaces the original
  void (CRagEffect::*g_tetraVortexPillar)(char);

  struct RagEffectHook : CRagEffect {
    void TetraVortexPillarDetour(char kind) {
      (this->*g_tetraVortexPillar)(kind);
      if (kind == 4 && this->scene.lastPrim != nullptr && this->scene.lastPrim->state.totalTexture == 8) {
        this->scene.lastPrim->state.totalTexture = 0;
      }
    }
  };
}

RO_PLUGIN_EXPORT bool RoPlugin_Init(const RoHostApi* host) {
  if (host->version < 6) {
    host->Log("%s: needs RoPluginHost API 6 for settings, found %u", kName, host->version);
    return false;
  }
  const bool brackets = host->SettingBool(kName, "ItemDescBrackets");
  const bool tetra = host->SettingBool(kName, "TetraVortexBlack");
  if (!brackets && !tetra) {
    host->Log("%s: every fix is off, nothing to do", kName);
    return true;
  }
  return (!brackets || ro::Hook(host, &WrapRichText, &WrapRichTextDetour, g_wrapRichText, kName)) &&
         (!tetra || ro::Hook(host, &CRagEffect::TetraVortexPillar, &RagEffectHook::TetraVortexPillarDetour, g_tetraVortexPillar, kName));
}
