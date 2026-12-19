// Items as the game's item windows show and handle them, shared by the inventory and equipment windows: icon, name,
// description (with the game's ^RRGGBB colour codes), and the actions of UIItemWnd (double click, right click, drag).
#include "CustomUI.h"

#include "Client/Mode/CGameMode.h"
#include "Client/Mode/ModeDragState.h"
#include "Client/Mode/ModeMessage.h"
#include "Client/Mode/ModeMgr.h"
#include "Client/Session/Session.h"
#include "Contents/Items/ItemId.h"
#include "Contents/Items/ItemInfo.h"
#include "Contents/Items/ItemType.h"
#include "Contents/Tables/MessageTable.h"
#include "Resource/MSGSTRINGID.h"
#include "UI/Items/UIItemWnd.h"
#include "UI/Buttons/UITextButton.h"
#include "UI/Navigation/NavigationLink.h"
#include "UI/Text/CreateLineInfo.h"
#include "UI/Window/UIEnums.h"
#include "UI/Window/UIWindow.h"
#include "UI/Window/UIWindowMgr.h"
#include "UI/Window/WindowId.h"
#include "Utility/Text/FormatString.h"

#include <windows.h>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string_view>
#include <string>

namespace {
  bool IsHex(char c) {
    return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F');
  }

  void Escape(std::string& out, std::string_view utf8) {
    for (const char c : utf8) {
      switch (c) {
      case '&': out += "&amp;"; break;
      case '<': out += "&lt;"; break;
      case '>': out += "&gt;"; break;
      case '"': out += "&quot;"; break;
      // RmlUi looks for {{ data bindings before decoding entities: a player typing "{{" would drop the line.
      case '{': out += "&#123;"; break;
      default: out += c; break;
      }
    }
  }
}

// Move the colour toward white or black just far enough for 4.5:1 contrast on this theme's panel.
std::string cui::TextColour(unsigned red, unsigned green, unsigned blue) {
  const auto luminance = [](unsigned r, unsigned g, unsigned b) {
    const auto linear = [](double c) { return c <= 10 ? c / 3294.6 : std::pow((c / 255 + .055) / 1.055, 2.4); };
    return .2126 * linear(r) + .7152 * linear(g) + .0722 * linear(b);
  };
  const bool dark = g_settings.theme == "Dark";
  const double panel = dark ? luminance(22, 27, 34) : g_settings.theme == "Light" ? luminance(244, 246, 249) : luminance(232, 238, 246);
  const auto blend = [dark](unsigned c, unsigned amount) { return (c * (256 - amount) + (dark ? 255 * amount : 0)) / 256; };
  unsigned lo = 0, hi = 256;
  while (lo < hi) {
    const auto mid = (lo + hi) / 2;
    const double value = luminance(blend(red, mid), blend(green, mid), blend(blue, mid));
    if (dark ? value + .05 >= 4.5 * (panel + .05) : panel + .05 >= 4.5 * (value + .05)) hi = mid;
    else lo = mid + 1;
  }
  char colour[8];
  std::snprintf(colour, sizeof(colour), "#%02x%02x%02x", blend(red, lo), blend(green, lo), blend(blue, lo));
  return colour;
}

namespace {
  bool WebLink(const std::string& value) {
    return (_strnicmp(value.c_str(), "https://", 8) == 0 || _strnicmp(value.c_str(), "http://", 7) == 0) &&
           value.find_first_of("\r\n\t") == std::string::npos;
  }

  // Game bytes are converted before parsing so DBCS trail bytes are never read as style controls.
  void Format(std::string& out, std::string_view text, bool links) {
    bool colour = false;
    for (size_t i = 0; i < text.size();) {
      if (text[i] == '^' && text.size() - i >= 7 && std::all_of(text.begin() + i + 1, text.begin() + i + 7, IsHex)) {
        if (colour) out += "</span>";
        const auto rgb = std::strtoul(std::string(text.substr(i + 1, 6)).c_str(), nullptr, 16);
        colour = rgb != 0;
        if (colour) out += "<span style=\"color: " + cui::TextColour(rgb >> 16, (rgb >> 8) & 255, rgb & 255) + ";\">";
        i += 7;
        continue;
      }
      if (text[i] == '<') {
        const auto end = text.find('>', i);
        if (end != text.npos) {
          auto tag = text.substr(i + 1, end - i - 1);
          const bool closing = !tag.empty() && tag.front() == '/';
          if (closing) tag.remove_prefix(1);
          const bool link = tag == "URL" || tag == "NAVI" || tag == "ITEM" || tag == "TIPBOX" || tag == "QUEST";
          if (link || tag == "INFO" || tag == "MSG" || tag == "NAVIL" || tag == "ITEML" || tag == "B" || tag == "I" ||
              tag == "FONT" || tag.substr(0, 5) == "FONT ") {
            i = end + 1;
            if (closing) continue;
            if (tag.substr(0, 5) == "FONT ") tag = "FONT";
            const std::string finish = "</" + std::string(tag) + ">";
            const auto stop = text.find(finish, i);
            if (stop == text.npos) {
              if (tag == "INFO") break;
              continue;
            }
            const auto inner = text.substr(i, stop - i);
            i = stop + finish.size();
            if (tag == "INFO") continue;
            const auto info = inner.find("<INFO>");
            const auto infoEnd = inner.find("</INFO>");
            std::string payload;
            if (info != text.npos && infoEnd != text.npos && infoEnd > info + 6) payload = inner.substr(info + 6, infoEnd - info - 6);
            std::string label(inner.substr(0, info));
            if (tag == "MSG" && g_navigationLinkParser) {
              label = cui::ToUtf8(g_navigationLinkParser->ExpandMessages("<MSG>" + cui::FromUtf8(label) + "</MSG>").c_str());
            } else if (tag == "NAVIL" && inner.size() > 4 && g_navigationLinkParser) {
              std::string map;
              int x = 0, y = 0;
              if (!g_navigationLinkParser->ParseNavigationLink("<NAVIL>" + cui::FromUtf8(label) + "</NAVIL>", map, x, y)) continue;
              tag = "NAVI";
              label = cui::ToUtf8(map.c_str()) + "," + std::to_string(x) + "," + std::to_string(y);
              payload = label;
            } else if (tag == "ITEML") {
              if (info == text.npos) continue;
              tag = "ITEM";
            }
            const bool actionable = links && !payload.empty() && (link || tag == "NAVI" || tag == "ITEM") &&
                                    (tag != "URL" || WebLink(payload));
            if (actionable) {
              out += "<span class=\"cui-link\" data-event-click=\"richLink\" kind=\"" + std::string(tag) + "\" target=\"";
              Escape(out, payload);
              out += "\">";
            } else if (tag == "B" || tag == "I") {
              out += tag == "B" ? "<span style=\"font-weight: bold;\">" : "<span style=\"font-style: italic;\">";
            }
            if (links) Format(out, label, false);
            else Escape(out, label);
            if (actionable || tag == "B" || tag == "I") out += "</span>";
            continue;
          }
        }
      }
      if (text[i] == '\n') out += "<br/>";
      else if (text[i] != '\r') {
        const auto next = text.find_first_of("^<\r\n", i + 1);
        Escape(out, text.substr(i, next - i));
        if (next == text.npos) break;
        i = next;
        continue;
      }
      ++i;
    }
    if (colour) out += "</span>";
  }
}

std::string cui::RichText(const char* text) {
  std::string result;
  Format(result, ToUtf8(text), true);
  return result;
}

void cui::BindLinks(Rml::DataModelConstructor& model) {
  model.BindEventCallback("richLink", [](Rml::DataModelHandle, Rml::Event& event, const Rml::VariantList&) {
    event.StopPropagation();
    auto* element = event.GetCurrentElement();
    auto kind = element->GetAttribute<Rml::String>("kind", "");
    auto target = FromUtf8(element->GetAttribute<Rml::String>("target", ""));
    if (target.empty()) return;
    Defer([kind = std::move(kind), target = std::move(target)] {
      UITextButton button;
      if (kind == "URL") {
        if (!WebLink(target)) return;
        button.AddLine(target);
        OpenTextButtonLink(&button);
        return;
      }
      button.m_lines = CCreateLineInfo::SplitString(target, ",");
      if (kind == "NAVI" && button.m_lines.size() >= 3) OpenTextButtonNavigation(&button);
      else if (kind == "ITEM") ShowTextButtonItem(&button);
      else if (kind == "TIPBOX") ShowTextButtonTip(&button);
      else if (kind == "QUEST" && g_modeMgr.GetGameMode()) RequestTextButtonService(&button);
    });
  });
}

std::string cui::ItemIcon(const ITEM_INFO& item) {
  char path[80];
  g_session.ItemBitmapPath(item.ResourcePath(), path);
  return ResourceSource(path);
}

std::string cui::ItemTitle(const ITEM_INFO& item) {
  std::string title = ToUtf8(item.DisplayName(1).c_str());
  if (item.quantity > 1) {
    title += " x" + std::to_string(item.quantity);
  }
  return title;
}

std::string cui::ItemDescription(const ITEM_INFO& item) {
  std::string body;
  for (const char* line : item.Description()) {
    if (!body.empty()) {
      body += "<br/>";
    }
    body += RichText(line);
  }
  return body;
}

// UIItemWnd::OnLBtnDblClk, without its window's own parts (the title bar, Shift).
void cui::ActivateItem(const ITEM_INFO& item) {
  CGameMode* mode = g_modeMgr.GetGameMode();
  if (!mode || item.itemIndex == 0) {
    return;
  }
  const bool swap = (GetAsyncKeyState(VK_CONTROL) & 0x8000) && g_session.m_swapEquipmentMode;
  switch (item.itemType) {
  case TYPE_HEAL:
  case TYPE_SCHANGE:
  case TYPE_SPECIAL:
    if (item.GetItemId() == ITEMID_TIME_GUARDIAN_BOX &&
        g_windowMgr.Confirm(LookupMessage(MSI_CONFIRM_TO_OPEN_EVENT_ITEM), 2, false, false, 0, "메시지", 280, 120, 0) == ID_NO) {
      break;
    }
    mode->SendMsg(MM_USEITEM, static_cast<int>(item.itemIndex), 0, 0, 0);
    break;
  case TYPE_CASH_POINT_ITEM:
    if (g_session.m_manner >= 0 &&
        g_windowMgr.Confirm(FormatOwnedString(LookupMessage(MSI_CONFIRM_TO_OPEN_CASH_ITEM), item.DisplayName(0).c_str()).c_str(), 2, false, false, 0,
                            "메시지", 280, 120, 0) == ID_YES) {
      mode->SendMsg(MM_USEITEM, static_cast<int>(item.itemIndex), 0, 0, 0);
    }
    break;
  case TYPE_ARMOR:
  case TYPE_WEAPON:
  case TYPE_BOW:
  case TYPE_BOTHHAND:
  case TYPE_ARMORTM:
  case TYPE_ARMORTB:
  case TYPE_ARMORMB:
  case TYPE_ARMORTMB:
  case TYPE_GUN:
    if (!item.identified) {
      break;
    }
    if ((item.location == 0 || item.wearLocation != 0) && !g_session.IsPetAccessory(item.GetItemId())) {
      break;
    }
    if (swap) {
      mode->SendMsg(MM_WEAR_SWAP_EQUIP, static_cast<int>(item.itemIndex), static_cast<int>(item.location), 0, 0);
    } else if (UIWindow* refining = cui::Lookup(WID_REFININGWND)) {
      refining->SendMsg(g_windowMgr.itemWnd, UM_REFRESHITEM, item.itemIndex, 0, 0, 0);
    } else if (UIWindow* enchant = cui::Lookup(WID_GRADEENCHANTWND)) {
      enchant->SendMsg(g_windowMgr.itemWnd, UM_REFRESHITEM, item.itemIndex, 0, 0, 0);
    } else {
      mode->SendMsg(MM_WEAR_EQUIP, static_cast<int>(item.itemIndex), static_cast<int>(item.location), 0, 0);
    }
    break;
  case TYPE_ARROW:
  case TYPE_AMMO:
  case TYPE_THROWWEAPON:
  case TYPE_CANNONBALL:
    if (item.wearLocation != 0) {
      break;
    }
    mode->SendMsg(swap ? MM_WEAR_SWAP_EQUIP : MM_WEAR_EQUIP_ARROW, static_cast<int>(item.itemIndex), static_cast<int>(item.location), 0, 0);
    break;
  case TYPE_CARD:
    mode->SendMsg(MM_REQ_ITEMCOMPOSITION_LIST, static_cast<int>(item.itemIndex), 0, 0, 0);
    break;
  }
}

// UIItemWnd::OnRBtnDown: the item description window (it toggles off for the item it already shows).
void cui::DescribeItem(const ITEM_INFO& item) {
  ITEM_INFO copy = item;
  if (UIWindow* window = g_windowMgr.EnsureWindow(WID_ITEMCOLLECTIONWND)) {
    window->SendMsg(nullptr, UM_ITEMEXPLANATION, reinterpret_cast<std::intptr_t>(&copy), 0, 0, 0);
  }
}

void cui::DragItem(int source, const ITEM_INFO& item, int slot) {
  if (CGameMode* mode = g_modeMgr.GetGameMode(); mode && item.itemIndex > 0 && item.flagged == 0) {
    mode->BeginDragItem(source, item, item.quantity, slot);
  }
}
