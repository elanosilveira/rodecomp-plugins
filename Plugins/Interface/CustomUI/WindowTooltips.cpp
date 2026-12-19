// The game's two tooltip windows, drawn in the theme where the game places them: the text tooltip (WID_TOOLTIPWND,
// UIToolTipWnd's list of lines) and the rounded box tooltip (WID_ROUNDBOXTOOLTIPWND, the item move rules shown over
// an inventory item, UIRoundBoxTooltipWnd's viewer). Their text is the game's, with its colour codes.
#include "CustomUI.h"

#include "UI/Dialogs/UIToolTipWnd.h"
#include "UI/Lists/UIListBox.h"
#include "UI/Text/UIRoundBoxTooltipWnd.h"
#include "UI/Window/UIWindowMgr.h"
#include "UI/Window/WindowId.h"

#include <string>
#include <vector>

namespace {
  // The lines of a game list box as one RML body.
  std::string Body(const UIListBox* list) {
    std::string body;
    if (!list) {
      return body;
    }
    for (const std::string& line : list->lines) {
      if (!body.empty()) {
        body += "<br/>";
      }
      body += cui::RichText(line.c_str());
    }
    return body;
  }

  class Tooltip final : public cui::Window {
  public:
    Tooltip(const char* key, int id) : m_key(key), m_id(id) {}

    const char* Key() const override { return m_key; }
    int Id() const override { return m_id; }
    bool FollowsGame() const override { return true; }

    const char* Markup() const override { return R"RML(<div class="cui-tooltip-body" data-rml="body"></div>)RML"; }

    void Bind(Rml::DataModelConstructor& c) override { c.Bind("body", &m_body); }

    void Update(Rml::DataModelHandle h) override {
      const UIListBox* list = nullptr;
      if (m_id == WID_TOOLTIPWND) {
        if (auto* window = static_cast<UIToolTipWnd*>(cui::Lookup(WID_TOOLTIPWND))) {
          list = window->m_list;
        }
      } else if (UIRoundBoxTooltipWnd* window = g_windowMgr.roundBoxTooltipWnd) {
        list = window->viewer;
      }
      cui::Set(h, "body", m_body, Body(list));
    }

  private:
    const char* m_key;
    int m_id;
    std::string m_body;
  };
}

std::unique_ptr<cui::Window> cui::MakeTooltip() {
  return std::make_unique<Tooltip>("tooltip", WID_TOOLTIPWND);
}

std::unique_ptr<cui::Window> cui::MakeRoundTooltip() {
  return std::make_unique<Tooltip>("roundtooltip", WID_ROUNDBOXTOOLTIPWND);
}
