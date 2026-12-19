#include "Controls.h"
#include "Client/Mode/CLoginMode.h"
#include "Client/Mode/ModeMessage.h"
#include "Client/Mode/ModeMgr.h"
#include "Client/Session/Session.h"
#include "Render/DeviceContext/DeviceContext.h"
#include "Render/Primitives/RenderPrimitive.h"
#include "Render/Primitives/RenderQueues.h"
#include "Render/Renderer.h"
#include "Render/Textures/Texture.h"
#include "UI/Buttons/UICheckBox.h"
#include "UI/Items/UISecondCostumeWnd.h"
#include "UI/Lists/UIComboBoxDefWnd.h"
#include "UI/Lists/UIListBox.h"
#include "UI/Lists/UIScrollBar.h"
#include "Contents/Jobs/JobId.h"
#include "UI/Login/FuncDrawWNDChar.h"
#include "UI/Login/UIMakeCharWnd.h"
#include "UI/Login/UINewMakeCharWnd.h"
#include "UI/Login/UISelCharForUServerWnd.h"
#include "UI/Window/UIEnums.h"
#include "UI/Window/WindowId.h"
#include <algorithm>
#include <cstring>
#include <vector>

namespace cui {
  // Shared with WindowStyling.cpp (and the equipment window): a crop of a replaced window's painted surface, in that
  // window's own pixel coordinates. RegisterCharacterPortrait must run before the markup using it is parsed.
  void RegisterCharacterPortrait();
  std::string CharacterPortrait(int id, int left, int top, int width, int height);
  std::string CharacterPortrait(int id, int left, int top, int width, int height, int shownWidth, int shownHeight);
  // Once per frame, before the documents render: repaint the window so this frame's sprite overlays exist.
  void PaintPortraitWindow(UIWindow* window);
}

namespace {
  using namespace cui;

  // Crop the game's painted avatar, including equipment, palettes, animation and facing. As for the map,
  // FitMapLayer clips the submitted quads to the element and to any scrollable ancestors.
  //
  // Character select, the equipment preview and the transfer screen draw their characters with
  // FuncDrawWNDChar::Draw(true): DrawLayerOverlay -> UIWindow::AddSpriteCellOverlay queues frame-pool quads in
  // m_overlayPrimitives, in screen coordinates; only UIWindowMgr::DrawWindows submits them (FlushPrimitives), right
  // after the window's surface. The surface itself holds only the background. Draw both, in DrawWindows' order and
  // coordinates, and copy the overlays: several portraits may crop the same window, and FitMapLayer rewrites the
  // vertices it keeps.
  class Portrait final : public Rml::Element {
  public:
    using Element::Element;
    void OnRender() override {
      auto* w = Lookup(GetAttribute<int>("window", 0));
      if (!w || !w->geometry.surface) return;
      const auto& g = w->geometry;
      const auto first = g_renderer->noDepthAlphaQueue.size();
      // Draw(true) characters live only in the overlay quads; the surface then holds nothing but the magenta key
      // fill, which shows as a white box. Windows that bake the character into the surface have no overlays.
      if (w->m_overlayPrimitives.empty()) {
        if (w->m_cached == 1) {
          if (w->m_texture) w->m_texture->Draw(g.x, g.y, g.width, g.height, w->Color());
        } else {
          g.surface->Draw(g.x, g.y, g.width, g.height, w->Color());
        }
      }
      for (RenderPrimitive* overlay : w->m_overlayPrimitives) {
        RenderPrimitive* copy = g_renderer->AcquirePrimitive();
        *copy = *overlay;
        copy->texture = overlay->texture;
        g_renderer->Submit(copy, RSF_ALPHA | RSF_NO_DEPTH);
      }
      FitMapLayer(*this, first, g.x + GetAttribute<float>("left", 0), g.y + GetAttribute<float>("top", 0),
                  GetAttribute<float>("width", 0), GetAttribute<float>("height", 0));
    }
  };

  // A character standing at (x, y) of the replaced window: its feet near the bottom of the crop.
  std::string Avatar(int id, int x, int y, int width, int height) {
    return CharacterPortrait(id, x - width / 2, y + 16 - height, width, height);
  }

  class Studio : public ControlsWindow {
  public:
    using ControlsWindow::ControlsWindow;
    void Bind(Rml::DataModelConstructor& model) override {
      RegisterCharacterPortrait();
      ControlsWindow::Bind(model);
    }
    void Update(Rml::DataModelHandle h) override {
      // Paint also refreshes slot availability and the timed deletion button.
      if (auto* w = Lookup(Id())) PaintPortraitWindow(w);
      ControlsWindow::Update(h);
    }
  };

  const CharacterInfo* Character(int slot) {
    return reinterpret_cast<const CharacterInfo*>(g_modeMgr.currentMode->SendMsg(MM_QUERYCHARICTORINFO, slot, 0, 0, 0));
  }

  std::string Name(const CharacterInfo& info) {
    char text[sizeof(info.name) + 1] = {};
    std::memcpy(text, info.name, sizeof(info.name));
    return ToUtf8(text);
  }

  std::string Details(const CharacterInfo& info) {
    std::string label = "Lv. " + std::to_string(info.level) + "  " + ToUtf8(g_session.GetJobName(info.job, info.sex)) +
      "  \xC2\xB7""  EXP " + std::to_string(info.exp) + "  \xC2\xB7""  HP " + std::to_string(info.hp) + "  SP " + std::to_string(info.sp);
    constexpr const char* names[] = {"STR", "AGI", "VIT", "INT", "DEX", "LUK"};
    for (int i = 0; i < 6; ++i) label += std::string(i ? "   " : "\n") + names[i] + " " + std::to_string(info.stats[i]);
    return label;
  }

  void AddCharacter(Hash& h, const CharacterInfo* info) {
    h.Add(info ? info->gid : 0);
    if (!info) return;
    for (char ch : info->name) h.Add(static_cast<unsigned char>(ch));
    h.Add(info->deleteDate);
    h.Add(info->slotChangeCount);
    h.Add(info->nameChangeCount);
    h.Add(info->level);
  }

  bool Available(UIButton* button) { return button->geometry.visible && !button->Disabled(); }

  // The game's slot button for an absolute slot of the current page, when the window takes input and it is enabled.
  UIButton* Slot(UINewSelectCharWnd& w, int slot) {
    if (w.m_gameStartPending || w.m_navigationBlocked) return nullptr;
    const int index = slot - w.m_page * w.m_slotsPerPage;
    if (index < 0 || index >= w.m_slotsPerPage || slot >= w.m_totalSlots) return nullptr;
    auto* source = static_cast<UIButton*>(w.m_slotButtons2[index]);
    return Available(source) ? source : nullptr;
  }
  // As a click on the slot: the game selects it (an empty one opens the creator).
  void Select(UINewSelectCharWnd& w, int slot) {
    if (auto* source = Slot(w, slot)) {
      w.SendMsg(source, UM_SETSTATE, 0, 0, 0, 0);
      w.SendMsg(source, UM_COMMAND, ID_SLOT, 0, 0, 0);
    }
  }
  void Enter(UINewSelectCharWnd& w) {
    if (auto* source = Slot(w, w.m_page * w.m_slotsPerPage + w.m_pageSlot)) w.SendMsg(source, UM_COMMAND, ID_OK, 0, 0, 0);
  }
  // The roster's slots in display order: the page's characters, then its first free slot (the create card).
  std::vector<int> Roster(UINewSelectCharWnd& w) {
    std::vector<int> slots;
    int firstFree = -1;
    for (int i = 0; i < w.m_slotsPerPage; ++i) {
      const int slot = w.m_page * w.m_slotsPerPage + i;
      if (slot >= w.m_totalSlots) break;
      if (Character(slot)) slots.push_back(slot);
      else if (firstFree < 0 && Available(static_cast<UIButton*>(w.m_slotButtons2[i]))) firstFree = slot;
    }
    if (firstFree >= 0) slots.push_back(firstFree);
    return slots;
  }
  // The hovered element's (or an ancestor's) `tip` ("Title|Body") as the shared tooltip.
  void Tips(const char* key) {
    auto* doc = FindDocument(key);
    if (!doc || !doc->GetContext()) return;
    for (auto* e = doc->GetContext()->GetHoverElement(); e && e != doc; e = e->GetParentNode()) {
      const auto tip = e->GetAttribute<Rml::String>("tip", "");
      if (tip.empty()) continue;
      const auto bar = tip.find('|');
      Hover(tip.substr(0, bar), bar == tip.npos ? std::string() : Rml::StringUtilities::EncodeRml(tip.substr(bar + 1)));
      return;
    }
  }

  class Characters final : public Studio {
  public:
    Characters() : Studio(WID_NEWSELECTCHARWND, "characters", "Character selection", 760) {}
    void Update(Rml::DataModelHandle h) override {
      Studio::Update(h);
      Tips(Key());
    }
    // The game's own Up/Down/Enter do not move this window's selection. Up/Down walk the roster, Enter enters the
    // world (or opens the creator on the free slot); consumed, so the game's Enter handling does not run as well.
    bool OnKey(unsigned key) override {
      if (key != VK_UP && key != VK_DOWN && key != VK_RETURN) return false;
      auto* w = static_cast<UINewSelectCharWnd*>(Lookup(Id()));
      if (!w || !w->geometry.visible || g_windowMgr.HasModalWindow()) return false;
      if (key == VK_RETURN) {
        Defer([] { if (auto* win = static_cast<UINewSelectCharWnd*>(Lookup(WID_NEWSELECTCHARWND))) Enter(*win); });
        return true;
      }
      const int step = key == VK_DOWN ? 1 : -1;
      Defer([step] {
        auto* win = static_cast<UINewSelectCharWnd*>(Lookup(WID_NEWSELECTCHARWND));
        if (!win) return;
        const auto slots = Roster(*win);
        if (slots.empty()) return;
        const int current = win->m_page * win->m_slotsPerPage + win->m_pageSlot;
        const auto at = std::find(slots.begin(), slots.end(), current);
        int index = at == slots.end() ? (step > 0 ? -1 : 0) : static_cast<int>(at - slots.begin());
        index = std::clamp(index + step, 0, static_cast<int>(slots.size()) - 1);
        // The free slot opens the creator when selected: only Enter goes there from the keyboard.
        if (slots[index] != current && Character(slots[index])) Select(*win, slots[index]);
      });
      return true;
    }
    void Bind(Rml::DataModelConstructor& model) override {
      Studio::Bind(model);
      model.BindEventCallback("pickSlot", [](Rml::DataModelHandle, Rml::Event& e, const Rml::VariantList& args) {
        if (args.empty()) return;
        const int slot = args[0].Get<int>();
        const int button = e.GetParameter<int>("button", 0);
        const bool start = e.GetId() == Rml::EventId::Dblclick;
        if (button != 0 && button != 1) return;
        Defer([slot, button, start] {
          auto* w = static_cast<UINewSelectCharWnd*>(Lookup(WID_NEWSELECTCHARWND));
          if (!w) return;
          if (button == 1) {
            if (auto* source = Slot(*w, slot)) source->OnRBtnDown(0, 0);
          } else if (start) {
            if (slot == w->m_page * w->m_slotsPerPage + w->m_pageSlot && Character(slot)) Enter(*w);
          } else Select(*w, slot);
        });
      });
    }
    std::uint64_t Stamp(UIWindow& root) const override {
      auto& w = static_cast<UINewSelectCharWnd&>(root);
      Hash h;
      h.Add(w.m_page); h.Add(w.m_pageCount); h.Add(w.m_pageSlot); h.Add(w.m_gameStartPending); h.Add(w.m_slotMoveSource);
      for (int i = 0; i < w.m_slotsPerPage; ++i) {
        int slot = w.m_slotsPerPage * w.m_page + i;
        if (slot >= w.m_totalSlots) break;
        AddCharacter(h, Character(slot));
        h.Add(Available(static_cast<UIButton*>(w.m_slotButtons2[i])));
      }
      h.Add(Available(w.m_windowC0)); h.Add(Available(w.m_windowC4)); h.Add(Available(w.m_window100));
      h.Add(Available(w.m_button416)); h.Add(Available(w.m_button417)); h.Add(Available(w.m_textButton));
      return h.value;
    }
    void Build(Controls& c, UIWindow& root) override {
      using Rml::StringUtilities::EncodeRml;
      auto& w = static_cast<UINewSelectCharWnd&>(root);
      const int base = w.m_page * w.m_slotsPerPage;
      const int selected = base + w.m_pageSlot;
      const auto* info = selected < w.m_totalSlots ? Character(selected) : nullptr;
      auto icon = [](const char* name) { return std::string("<img class='ro-icon' src='?icon/sel_") + name + "'/>"; };
      // A labelled button (primary actions) or, with a tip, an icon-only one (secondary actions).
      auto button = [&](const char* cls, const char* glyph, const std::string& label, Action action, bool enabled, const char* tip = nullptr) {
        std::string out = "<div class='cui-button " + std::string(cls) + (enabled ? "'" + c.On("click", std::move(action)) : std::string(" cc-disabled'"));
        if (tip) out += " tip='" + EncodeRml(tip) + "'";
        out += ">";
        if (glyph) out += icon(glyph);
        if (!label.empty()) out += "<span class='ro-label'>" + EncodeRml(label) + "</span>";
        return out + "</div>";
      };
      // Slim header: back on the left, paging on the right (only with several pages).
      std::string rml = "<div class='ro-top'>" + button("ro-minor", "chevron_left", "Back", Command(ID_CANCEL), true);
      if (w.m_pageCount > 1) {
        rml += "<div class='ro-pager'>" + button("ro-minor ro-square", "chevron_left", {}, Command(ID_PREV_PAGE), w.m_page > 0, "Previous page") +
               "<span class='ro-page'>" + std::to_string(w.m_page + 1) + " / " + std::to_string(w.m_pageCount) + "</span>" +
               button("ro-minor ro-square", "chevron_right", {}, Command(ID_NEXT_PAGE), w.m_page + 1 < w.m_pageCount, "Next page") + "</div>";
      }
      rml += "</div><div class='ro-select'><div class='ro-roster'>";
      // The roster: one horizontal card per character (head crop, name, class, level), then a single card for the
      // first free slot; the other empty slots are only counted.
      int firstFree = -1, free = 0, locked = 0;
      for (int i = 0; i < w.m_slotsPerPage; ++i) {
        const int slot = base + i;
        if (slot >= w.m_totalSlots) break;
        const auto* character = Character(slot);
        const bool enabled = Available(static_cast<UIButton*>(w.m_slotButtons2[i]));
        if (!character) {
          if (!enabled) ++locked;
          else if (++free == 1) firstFree = slot;
          continue;
        }
        const std::string event = "pickSlot(" + std::to_string(slot) + ")";
        rml += "<div class='ro-card";
        if (slot == selected) rml += " chosen";
        if (!enabled) rml += " locked";
        rml += "' data-event-mousedown='" + event + "' data-event-dblclick='" + event + "'>";
        auto& view = w.m_charSlotInfos[slot];
        // The head and shoulders: the sprite's feet are at (x, y), its head about 95 px above.
        rml += "<div class='ro-face'>" + CharacterPortrait(Id(), view.x - 24, view.y - 100, 48, 48, 44, 44) + "</div>";
        rml += "<div class='ro-card-text'><span class='ro-name'>" + EncodeRml(Name(*character)) + "</span>";
        if (character->deleteDate) rml += "<span class='ro-job ro-deleting'>Pending deletion</span>";
        else rml += "<span class='ro-job'>" + EncodeRml(ToUtf8(g_session.GetJobName(character->job, character->sex))) + "</span>";
        rml += "</div>";
        if (slot >= g_session.m_normalSlotCount && slot < g_session.m_normalSlotCount + g_session.m_premiumSlotCount) rml += "<span class='ro-tag'>Premium</span>";
        else if (slot >= g_session.m_normalSlotCount + g_session.m_premiumSlotCount && slot < w.m_maxCharacters) rml += "<span class='ro-tag'>Billing</span>";
        rml += "<span class='ro-level'>" + std::to_string(character->level) + "</span></div>";
      }
      if (firstFree >= 0) {
        // Selecting an empty slot opens the creator; a right-click there is a slot move's destination.
        const std::string event = "pickSlot(" + std::to_string(firstFree) + ")";
        rml += std::string("<div class='ro-card ro-create") + (firstFree == selected ? " chosen" : "") + "' data-event-mousedown='" + event +
               "'><span class='ro-plus'>" + icon("user_plus") + "</span><span class='ro-create-text'>Create character</span></div>";
      }
      if (free || locked) {
        rml += "<span class='ro-free'>" + std::to_string(free) + (free == 1 ? " free slot" : " free slots");
        if (locked) rml += "  \xC2\xB7  " + std::to_string(locked) + " locked";
        rml += "</span>";
      }
      rml += "<span class='ro-free'>\xE2\x86\x91 \xE2\x86\x93 to choose, Enter to play</span></div><div class='ro-hero'>";
      const bool startable = !w.m_gameStartPending &&
        (info ? !info->deleteDate : selected < w.m_totalSlots && Available(static_cast<UIButton*>(w.m_slotButtons2[w.m_pageSlot])));
      if (info) {
        auto& view = w.m_charSlotInfos[selected];
        // The figure at 1.5x: crop 90x122 from 104 px above the feet, so the feet sit 156 dp from the top, centred at
        // 75 dp. The shadow is three stacked translucent pills centred there (RmlUi has no elliptic radii or blur).
        rml += "<div class='ro-hero-top'><div class='ro-figure'><div class='ro-shadow s1'/><div class='ro-shadow s2'/><div class='ro-shadow s3'/>"
               "<div class='ro-sprite'>" + CharacterPortrait(Id(), view.x - 45, view.y - 104, 90, 122, 135, 183) + "</div></div>";
        rml += "<div class='ro-hero-body'><span class='ro-hero-name'>" + EncodeRml(Name(*info)) + "</span><div class='ro-hero-line'><span class='ro-badge'>Lv " +
               std::to_string(info->level) + "</span><span class='ro-hero-job'>" + EncodeRml(ToUtf8(g_session.GetJobName(info->job, info->sex))) +
               "</span></div><div class='ro-hero-map'>" + icon("map_pin") + "<span>" +
               EncodeRml(ToUtf8(g_session.GetMapDisplayName(info->mapName))) + "</span></div><div class='ro-stats'>";
        // Stats as bars (max 130 at base level, longer when higher): easier to compare at a glance than numbers.
        constexpr const char* names[] = {"STR", "AGI", "VIT", "INT", "DEX", "LUK"};
        int top = 130;
        for (int i = 0; i < 6; ++i) top = std::max(top, static_cast<int>(info->stats[i]));
        for (int i = 0; i < 6; ++i) {
          const int value = info->stats[i];
          rml += "<div class='ro-stat'><span class='ro-stat-name'>" + std::string(names[i]) + "</span><div class='ro-stat-track'><div class='ro-stat-fill' style='width:" +
                 std::to_string(value * 100 / top) + "%'/></div><span class='ro-stat-value'>" + std::to_string(value) + "</span></div>";
        }
        rml += "</div><div class='ro-vitals'><span class='ro-vital hp' tip='HP'>" + icon("heart") + "<span>" + Grouped(info->hp) +
               "</span></span><span class='ro-vital sp' tip='SP'>" + icon("droplet") + "<span>" + Grouped(info->sp) +
               "</span></span><span class='ro-vital' tip='Base experience'>" + icon("star") + "<span>" + Grouped(info->exp) + "</span></span></div></div></div>";
      } else {
        rml += "<div class='ro-empty'>" + icon("user_plus") + "<span class='ro-empty-title'>Empty slot</span><span class='ro-empty-text'>Create a new adventurer to fill it.</span></div>";
      }
      // Footer of the card: status notes on the left, the quiet management icons on the right.
      rml += "<div class='ro-foot'><div class='ro-notes'>";
      if (info && info->deleteDate) rml += "<span class='ro-note ro-deleting'>Scheduled for deletion.</span>";
      if (w.m_slotMoveSource >= 0) rml += "<span class='ro-note'>Moving slot " + std::to_string(w.m_slotMoveSource + 1) + ": right-click the destination.</span>";
      rml += "</div><div class='ro-manage'>";
      if (info && !w.m_gameStartPending) {
        if (info->nameChangeCount || info->slotChangeCount)
          rml += button("ro-minor ro-square", "ellipsis_vertical", {}, [selected](UIWindow& window) {
            if (auto* source = Slot(static_cast<UINewSelectCharWnd&>(window), selected)) source->OnRBtnDown(0, 0);
          }, true, "Rename or move|Rename this character or move it to another slot (also: right-click its card).");
        auto deletion = [&](const char* glyph, const char* tip, UIButton* source, int command, bool danger) {
          rml += button(danger ? "ro-minor ro-square ro-danger" : "ro-minor ro-square", glyph, {}, [selected, gid = info->gid, command](UIWindow& window) {
            auto& win = static_cast<UINewSelectCharWnd&>(window);
            if (win.m_page * win.m_slotsPerPage + win.m_pageSlot != selected || win.m_gameStartPending) return;
            auto* current = Character(selected);
            if (!current || current->gid != gid) return;
            UIButton* target = command == ID_DELETE ? win.m_window100 : command == SELECTCHAR_BUTTON_DELETE ? win.m_windowC0 : win.m_windowC4;
            if (Available(target)) win.SendMsg(target, UM_COMMAND, command, 0, 0, 0);
          }, Available(source), tip);
        };
        if (info->deleteDate) {
          deletion("undo_2", "Cancel deletion|Keep this character.", w.m_windowC4, SELECTCHAR_BUTTON_CANCEL_DELETE, false);
          deletion("trash", "Delete permanently|Asks for confirmation.", w.m_window100, ID_DELETE, true);
        } else deletion("trash", "Schedule deletion|The character is deleted after the server's waiting period; it can be cancelled until then.",
                        w.m_windowC0, SELECTCHAR_BUTTON_DELETE, true);
      }
      if (Available(w.m_button416))
        rml += button("ro-minor ro-square", "key_round", {}, Command(SELECTCHAR_BUTTON_CHANGE_SECOND_PASSWORD), true, "Change PIN|Change the account's second password.");
      if (Available(w.m_button417))
        rml += button("ro-minor ro-square", "key_round", {}, Command(SELECTCHAR_BUTTON_EDIT_SECOND_PASSWORD), true, "Manage PIN|Set up or remove the account's second password.");
      if (Available(w.m_textButton)) rml += button("ro-minor ro-square", "bell", {}, Command(ID_NOTICE), true, "Notices|Server notices.");
      rml += "</div></div>";
      rml += "<div class='ro-enter-wrap'><div class='ro-enter-glow'/><div class='cui-button ro-enter" +
             std::string(startable ? "'" + c.On("click", Command(ID_OK)) : std::string(" cc-disabled'")) +
             "><div class='ro-enter-content'>" + icon(info ? "play" : "user_plus") +
             "<span class='ro-label'>" + (w.m_gameStartPending ? "Entering\xE2\x80\xA6" : info ? "Enter world" : "Create character") +
             "</span></div></div></div>";
      c.Raw(rml + "</div></div>");
    }
  };

  class Transfer final : public Studio {
  public:
    Transfer() : Studio(WID_SELCHARFORUSERVERWND, "transfercharacters", "Choose characters to keep", 510) {}
    std::uint64_t Stamp(UIWindow& root) const override {
      auto& w = static_cast<UISelCharForUServerWnd&>(root);
      Hash h;
      for (int i = 0; i < g_session.characterCount; ++i) {
        AddCharacter(h, Character(i));
        h.Add(w.m_checkBoxes[i]->geometry.state);
      }
      return h.value;
    }
    void Build(Controls& c, UIWindow& root) override {
      auto& w = static_cast<UISelCharForUServerWnd&>(root);
      c.Label(std::to_string(w.m_checkedCount) + " / 9 selected");
      c.BeginList();
      for (int i = 0; i < g_session.characterCount; ++i) {
        const auto* info = Character(i);
        if (!info) continue;
        auto& view = w.m_slots[info->slot];
        c.Rich(Avatar(Id(), view.x, view.y, 78, 96));
        const bool checked = w.m_checkBoxes[i]->geometry.state != CHECKBOX_UNCHECKED;
        c.Check(Name(*info) + "\n" + Details(*info), checked, [i](UIWindow& window) {
          auto& win = static_cast<UISelCharForUServerWnd&>(window);
          auto* box = win.m_checkBoxes[i];
          if (win.m_checkedCount < 9 || box->geometry.state != CHECKBOX_UNCHECKED) box->OnLBtnDown(0, 0);
        }, checked || w.m_checkedCount < 9);
      }
      c.EndList();
      c.Button("Confirm selection", Command(ID_OK), w.m_checkedCount > 0);
    }
  };

  class Creator final : public Studio {
  public:
    using Studio::Studio;
    // Draw only the sprites into separate regions, not the native creator's painted background.
    void Update(Rml::DataModelHandle model) override {
      if (Id() != WID_NEWMAKECHARWND) return Studio::Update(model);
      auto& w = *static_cast<UINewMakeCharWnd*>(Lookup(Id()));
      w.m_overlayPrimitives.clear();
      const auto& ch = w.m_character;
      auto draw = [&](int x, short job, short head, int palette, int facing) {
        FuncDrawWNDChar(&w, x, 180, ch.sex, job, job, 0, head, 0, 0, 0, 0, 0, 0, 0, palette, facing, 0, 0).Draw(true);
      };
      draw(100, JT_NOVICE, 1, 0, 0);
      if (g_session.m_makeableDoram) draw(280, JT_DO_SUMMONER, 1, 0, 0);
      draw(500, ch.job, ch.head, ch.headPalette, w.m_view.action);
      ControlsWindow::Update(model);
    }
    UIEditCtrl* NameEdit(UIWindow& w) const {
      if (Id() == WID_NEWMAKECHARWND) return static_cast<UINewMakeCharWnd&>(w).m_nameEdit;
      return static_cast<UIMakeCharWnd&>(w).m_nameEdit;
    }
    std::uint64_t Stamp(UIWindow& w) const override {
      Hash h;
      auto* name = NameEdit(w);
      name->Text();
      h.Add(name->text);
      h.Add(g_windowMgr.hoverWindow == name);
      if (Id() == WID_NEWMAKECHARWND) {
        auto& win = static_cast<UINewMakeCharWnd&>(w);
        h.Add(win.m_race); h.Add(win.m_character.sex); h.Add(win.m_character.head); h.Add(win.m_character.headPalette);
      } else {
        auto& win = static_cast<UIMakeCharWnd&>(w);
        h.Add(win.m_hairStyle); h.Add(win.m_hairColor);
      }
      return h.value;
    }
    void Build(Controls& c, UIWindow& root) override {
      auto* edit = NameEdit(root);
      auto nameField = [&] {
        c.Row(edit->Length() ? ToUtf8(edit->Text()) : "Character name", g_windowMgr.hoverWindow == edit,
              [this](UIWindow& w) { g_windowMgr.SetFocus(NameEdit(w)); });
      };
      if (Id() == WID_NEWMAKECHARWND) {
        auto& w = static_cast<UINewMakeCharWnd&>(root);
        auto choose = [](int command, int index) {
          return [command, index](UIWindow& window) {
            auto& win = static_cast<UINewMakeCharWnd&>(window);
            UIWindow* source = nullptr;
            switch (command) {
            case ID_SLOT: source = win.m_raceViews[index]; break;
            case MAKECHAR_BUTTON_GENDER: source = win.m_genderButtons[index]; break;
            case MAKECHAR_BUTTON_HAIR_STYLE: source = win.m_hairStyleButtons[index]; break;
            case ID_RADIOBTN: source = win.m_hairColorButtons[index]; break;
            }
            win.SendMsg(source, UM_COMMAND, command, command == ID_RADIOBTN ? 0x1EF : 0, 0, 0);
          };
        };
        using std::to_string;
        c.Raw("<div class='mk-columns'><div class='mk-races'>");
        for (int i = 0; i < (g_session.m_makeableDoram ? 2 : 1); ++i) {
          c.Raw("<div class='mk-tile mk-race" + std::string(w.m_race == i ? " chosen'" : "'") + c.On("click", choose(ID_SLOT, i)) + ">" +
                Avatar(Id(), 100 + 180 * i, 180, 90, 120) + "<div class='mk-description'><div class='mk-title'>" +
                (i ? "Doram" : "Human") + "</div>" + (i ? "Start as a Summoner. Master the powers of land, sea and life." :
                "Start as a Novice. Choose your first job as you explore Rune Midgard.") + "</div></div>");
        }
        c.Raw("</div><div class='mk-center'>");
        c.BeginRow();
        c.Tab("Male", w.m_character.sex == 1, choose(MAKECHAR_BUTTON_GENDER, 1));
        c.Tab("Female", w.m_character.sex == 0, choose(MAKECHAR_BUTTON_GENDER, 0));
        c.EndRow();
        c.Raw("<div class='mk-preview'><div class='mk-turn'" + c.On("click", Command(ID_LEFT)) +
              "><img class='ro-icon' src='?icon/sel_chevron_left'/></div>" +
              CharacterPortrait(Id(), 449, 76, 102, 120, 136, 160) +
              "<div class='mk-turn'" + c.On("click", Command(ID_RIGHT)) + "><img class='ro-icon' src='?icon/sel_chevron_right'/></div></div>");
        c.Label("Name");
        nameField();
        c.Raw("</div><div class='mk-hair'>");
        const char* style = w.m_race ? (w.m_character.sex ? "img_hairStyle_doramBoy" : "img_hairStyle_doramGirl") :
                                      (w.m_character.sex ? "img_hairStyle" : "img_hairStyle_girl");
        for (bool colors : {false, true}) {
          c.Label(colors ? "Hair color" : "Hair style");
          const int count = colors ? 9 : w.m_race ? 6 : 23;
          for (int i = 0; i < count; ++i) {
            if (i % 5 == 0) c.Raw("<div class='mk-grid'>");
            const bool selected = colors ? w.m_character.headPalette == i : w.m_character.head == i + 1;
            const std::string file = std::string("\xC0\xAF\xC0\xFA\xC0\xCE\xC5\xCD\xC6\xE4\xC0\xCC\xBD\xBA\\make_character_ver2\\") +
              (colors ? "color" : style) + (i < 9 ? "0" : "") + to_string(i + 1) + (colors ? "_off.bmp" : ".bmp");
            c.Raw("<div class='mk-tile" + std::string(colors ? " swatch" : "") + (selected ? " chosen'" : "'") +
                  c.On("click", choose(colors ? ID_RADIOBTN : MAKECHAR_BUTTON_HAIR_STYLE, i)) +
                  "><img src='" + ResourceSource(file) + "'/></div>");
            if (i % 5 == 4 || i + 1 == count) c.Raw("</div>");
          }
        }
        c.Raw("</div></div>");
      } else {
        auto& w = static_cast<UIMakeCharWnd&>(root);
        nameField();
        c.Rich(Avatar(Id(), w.m_view.x, w.m_view.y, 112, 112));
        c.BeginRow();
        c.Button("Turn left", Command(ID_LEFT));
        c.Button("Turn right", Command(ID_RIGHT));
        c.EndRow();
        for (bool style : {true, false}) {
          auto change = [style](int message) {
            return [style, message](UIWindow& window) {
              auto& win = static_cast<UIMakeCharWnd&>(window);
              win.SendMsg(style ? win.m_hairStyleBar : win.m_hairColorBar, message, 0, 0, 0, 0);
            };
          };
          c.BeginRow();
          c.Button("Previous", change(UM_SCROLLHORZPAGEUP));
          c.Label(std::string(style ? "Style " : "Color ") + std::to_string(1 + (style ? w.m_hairStyle : w.m_hairColor)));
          c.Button("Next", change(UM_SCROLLHORZPAGEDOWN));
          c.EndRow();
        }
      }
      c.BeginActions();
      c.Button("Back", Command(ID_CANCEL));
      c.Primary("Create character", Command(ID_OK), edit->Length() > 0);
      c.EndActions();
    }
  };

  class Costume final : public Studio {
  public:
    Costume() : Studio(WID_SECONDCOSTUMEWND, "secondcostume", "Dress room", 440) {}
    std::uint64_t Stamp(UIWindow& root) const override {
      auto& w = static_cast<UISecondCostumeWnd&>(root);
      Hash h;
      h.Add(w.m_tab); h.Add(w.m_list->selected);
      for (const auto& line : w.m_list->lines) h.Add(line);
      return h.value;
    }
    void Build(Controls& c, UIWindow& root) override {
      auto& w = static_cast<UISecondCostumeWnd&>(root);
      const char* tabs[] = {"Hair color", "Hair style", "Clothing dye", "Outfit"};
      c.BeginRow();
      for (int i = 0; i < 4; ++i) c.Tab(tabs[i], w.m_tab == i, [i](UIWindow& window) {
        auto& win = static_cast<UISecondCostumeWnd&>(window);
        win.m_typeCombo->Select(i);
        win.SendMsg(win.m_typeCombo, UM_COMBOBOX_SELECTED, i, 0, 0, 0);
      });
      c.EndRow();
      c.Rich(Avatar(Id(), w.geometry.width - 104, w.geometry.height - 35, 156, 156));
      c.BeginRow();
      c.Button("Turn left", Command(ID_LEFT));
      c.Button("Turn right", Command(ID_RIGHT));
      c.EndRow();
      c.BeginList();
      for (int i = 0; i < static_cast<int>(w.m_list->lines.size()); ++i) {
        c.Row(ToUtf8(w.m_list->lines[i].c_str()), i == w.m_list->selected, [i](UIWindow& window) {
          auto& win = static_cast<UISecondCostumeWnd&>(window);
          win.m_list->SendMsg(nullptr, UM_SETCURITEM, i, 0, 0, 0);
          win.SendMsg(win.m_list, UM_COMMAND, ID_SELECT_ITEM, 0, 0, 0);
        });
      }
      c.EndList();
      c.Button("Close", Command(ID_CLOSE));
    }
  };
}

namespace cui {
  void PaintPortraitWindow(UIWindow* window) {
    // Overlays from an earlier frame point into the renderer's primitive pool, rewound since then.
    window->m_overlayPrimitives.clear();
    window->Invalidate();
    window->Update(0);
  }
  void RegisterCharacterPortrait() {
    static Rml::ElementInstancerGeneric<Portrait> instancer;
    static const bool registered = (Rml::Factory::RegisterElementInstancer("character-portrait", &instancer), true);
    (void)registered;
  }
  std::string CharacterPortrait(int id, int left, int top, int width, int height, int shownWidth, int shownHeight) {
  return "<character-portrait window='" + std::to_string(id) + "' left='" + std::to_string(left) + "' top='" +
         std::to_string(top) + "' width='" + std::to_string(width) + "' height='" + std::to_string(height) +
         "' style='display:block;margin:auto;width:" + std::to_string(shownWidth) + "dp;height:" + std::to_string(shownHeight) +
         "dp;pointer-events:none;'/>";
}
std::string CharacterPortrait(int id, int left, int top, int width, int height) {
  return CharacterPortrait(id, left, top, width, height, width, height);
}
  std::unique_ptr<Window> MakeCharacters() { return std::make_unique<Characters>(); }
  std::unique_ptr<Window> MakeTransferCharacters() { return std::make_unique<Transfer>(); }
  std::unique_ptr<Window> MakeCreateCharacter() { return std::make_unique<Creator>(WID_NEWMAKECHARWND, "createcharacter", "Create character", 790); }
  std::unique_ptr<Window> MakeClassicCreation() { return std::make_unique<Creator>(WID_MAKECHARWND, "classiccreation", "Create character"); }
  std::unique_ptr<Window> MakeSecondCostume() { return std::make_unique<Costume>(); }
  std::string CharactersSheet() {
    return R"RCSS(
/* Character selection: slim header, roster on the left, one hero card on the right. */
.ro-icon { display:inline-block; width:16dp; height:16dp; image-color:#MUTED; pointer-events:none; vertical-align:middle; }
.ro-label { display:inline-block; vertical-align:middle; }
.ro-top { display:flex; align-items:center; justify-content:space-between; margin-bottom:8dp; }
.ro-pager { display:flex; align-items:center; }
.ro-page { display:inline-block; margin:0 8dp; color:#MUTED; font-size:12dp; }
.ro-select { display:flex; align-items:flex-start; }
.ro-roster { flex:0 0 268dp; max-height:460dp; overflow-y:auto; margin-right:12dp; }
.ro-card { display:flex; align-items:center; position:relative; height:56dp; box-sizing:border-box; padding:0 10dp 0 6dp; margin-bottom:5dp;
  border-radius:8dp; background-color:#ACCENT11; border:1dp #ACCENT11; cursor:pointer; white-space:nowrap; }
.ro-card:hover { background-color:#ACCENT33; }
.ro-card.chosen { background-color:#ACCENT55; border-color:#ACCENT; }
.ro-card.locked { opacity:0.45; pointer-events:none; }
.ro-face { flex:0 0 44dp; width:44dp; height:44dp; margin-right:8dp; border-radius:8dp; overflow:hidden; background-color:#TRACK; }
.ro-card-text { flex:1 1 0dp; min-width:0; }
.ro-name { display:block; font-size:14dp; font-weight:bold; line-height:18dp; color:#TEXT; overflow:hidden; text-overflow:ellipsis; }
.ro-job { display:block; font-size:11dp; line-height:15dp; color:#MUTED; overflow:hidden; text-overflow:ellipsis; }
.ro-deleting { color:#E0625A; }
.ro-tag { display:inline-block; flex:0 0 auto; margin-right:6dp; padding:0 5dp; border-radius:3dp; font-size:10dp; line-height:15dp;
  background-color:#ACCENT; color:#PANEL; }
/* Exactly centred: a square box whose line height is its height, no padding or border. */
.ro-level { display:block; flex:0 0 28dp; width:28dp; height:28dp; line-height:28dp; padding:0; box-sizing:border-box; border-radius:14dp;
  background-color:#ACCENT; color:#PANEL; font-size:11dp; font-weight:bold; text-align:center; }
.ro-create { border:1dp #ACCENT44; background-color:transparent; height:44dp; }
.ro-plus { display:block; flex:0 0 28dp; width:28dp; height:28dp; padding:6dp; box-sizing:border-box; margin:0 10dp 0 4dp;
  border-radius:14dp; background-color:#ACCENT33; }
.ro-plus .ro-icon { display:block; image-color:#ACCENT; }
.ro-create-text { display:block; color:#ACCENT; font-weight:bold; font-size:13dp; }
.ro-create:hover .ro-plus { background-color:#ACCENT; }
.ro-create:hover .ro-plus .ro-icon { image-color:#PANEL; }
.ro-free { display:block; margin:4dp 6dp; color:#MUTED; font-size:11dp; }
.ro-hero { flex:1 1 0dp; min-width:0; padding:10dp 12dp 12dp 4dp; border-radius:10dp; background-color:#ACCENT11; border:1dp #ACCENT33; }
.ro-hero-top { display:flex; align-items:flex-start; }
.ro-figure { position:relative; flex:0 0 150dp; width:150dp; height:188dp; margin-right:12dp; }
.ro-sprite { position:absolute; left:7.5dp; top:0; width:135dp; height:183dp; z-index:1; }
/* A soft ellipse under the feet (156 dp down, 75 dp across): wide faint pill, narrower darker ones on top. */
.ro-shadow { position:absolute; z-index:0; }
.ro-shadow.s1 { left:39dp; width:72dp; top:152dp; height:8dp; border-radius:4dp; background-color:#00000030; }
.ro-shadow.s2 { left:49dp; width:52dp; top:153dp; height:6dp; border-radius:3dp; background-color:#00000038; }
.ro-shadow.s3 { left:59dp; width:32dp; top:154dp; height:4dp; border-radius:2dp; background-color:#00000040; }
.ro-hero-body { flex:1 1 0dp; min-width:0; padding-top:6dp; }
.ro-hero-name { display:block; font-size:24dp; line-height:30dp; font-weight:bold; color:#TEXT; overflow:hidden; text-overflow:ellipsis; white-space:nowrap; }
.ro-hero-line { display:flex; align-items:center; margin:4dp 0 6dp; }
.ro-badge { display:block; height:22dp; line-height:22dp; padding:0 9dp; border-radius:11dp; margin-right:8dp; background-color:#ACCENT;
  color:#PANEL; font-size:12dp; font-weight:bold; }
.ro-hero-job { display:block; color:#ACCENT; font-size:14dp; }
.ro-hero-map { display:flex; align-items:center; margin-bottom:10dp; color:#MUTED; font-size:12dp; }
.ro-hero-map .ro-icon { width:14dp; height:14dp; margin-right:5dp; image-color:#ACCENT; }
.ro-stats { display:flex; flex-wrap:wrap; }
.ro-stat { display:flex; align-items:center; width:50%; box-sizing:border-box; padding-right:12dp; margin-bottom:5dp; }
.ro-stat-name { width:34dp; color:#MUTED; font-size:12dp; }
.ro-stat-track { flex:1 1 0dp; height:7dp; border-radius:4dp; background-color:#TRACK; }
.ro-stat-fill { height:100%; border-radius:4dp; background-color:#ACCENT; }
.ro-stat-value { width:36dp; text-align:right; font-weight:bold; font-size:12dp; }
.ro-vitals { display:flex; flex-wrap:wrap; margin-top:4dp; }
.ro-vital { display:flex; align-items:center; margin-right:14dp; color:#MUTED; font-size:12dp; }
.ro-vital .ro-icon { width:13dp; height:13dp; margin-right:4dp; }
.ro-vital.hp .ro-icon { image-color:#E0625A; }
.ro-vital.sp .ro-icon { image-color:#5A9BE0; }
.ro-empty { display:block; padding:44dp 12dp; text-align:center; }
.ro-empty .ro-icon { display:block; width:40dp; height:40dp; margin:0 auto 10dp; image-color:#ACCENT; }
.ro-empty-title { display:block; font-size:20dp; font-weight:bold; margin-bottom:6dp; }
.ro-empty-text { display:block; color:#MUTED; }
.ro-foot { display:flex; align-items:center; min-height:30dp; margin:8dp 0 0 8dp; padding-top:6dp; border-top:1dp #ACCENT22; }
.ro-notes { flex:1 1 0dp; min-width:0; }
.ro-note { display:block; color:#MUTED; font-size:12dp; }
.ro-manage { display:flex; flex:0 0 auto; }
/* Quiet secondary buttons: muted icon (and label), accent on hover; destructive ones turn red only on hover. */
.cc-body .cui-button.ro-minor { display:flex; align-items:center; height:28dp; line-height:28dp; padding:0 10dp; margin:0 0 0 4dp; font-size:12dp;
  color:#MUTED; background-color:transparent; }
.cc-body .cui-button.ro-minor .ro-icon { margin-right:4dp; }
.cc-body .cui-button.ro-square { width:28dp; padding:0 6dp; }
.cc-body .cui-button.ro-square .ro-icon { margin:0; }
.cc-body .cui-button.ro-minor:hover { color:#TEXT; background-color:#ACCENT33; }
.cc-body .cui-button.ro-minor:hover .ro-icon { image-color:#TEXT; }
.cc-body .cui-button.ro-danger:hover { background-color:#E0625A33; }
.cc-body .cui-button.ro-danger:hover .ro-icon { image-color:#E0625A; }
.ro-top .cui-button.ro-minor { margin:0; }
.mk-columns, .mk-preview, .mk-grid { display:flex; align-items:center; }
.mk-columns { align-items:flex-start; justify-content:space-between; }
.mk-center { width:206dp; }
.mk-center .cc-row { justify-content:center; }
.mk-preview { height:178dp; margin:10dp 0; border-radius:10dp; background-color:#ACCENT14; }
.mk-turn { width:36dp; height:42dp; line-height:42dp; text-align:center; cursor:pointer; border-radius:6dp; }
.mk-turn:hover { background-color:#ACCENT55; }
.mk-hair { width:230dp; }
.mk-races { width:282dp; }
.mk-race { display:flex; align-items:center; height:136dp; margin-bottom:10dp; }
.mk-description { width:156dp; margin:0 10dp; line-height:19dp; color:#MUTED; }
.mk-title { display:block; font-size:18dp; font-weight:bold; margin-bottom:8dp; color:#TEXT; }
.mk-grid { justify-content:flex-start; margin-bottom:4dp; }
.mk-tile { flex:0 0 auto; border:2dp #ACCENT22; border-radius:6dp; padding:2dp; margin:0 2dp 4dp 0; cursor:pointer; }
.mk-tile:hover { border-color:#MUTED; }
.mk-tile.chosen { border-color:#ACCENT; background-color:#ACCENT44; }
.mk-grid .mk-tile { flex:0 0 42dp; width:42dp; height:42dp; box-sizing:border-box; padding:4dp; margin-right:4dp; }
.mk-grid .swatch { padding:6dp; }
.mk-tile img { display:block; width:30dp; height:30dp; pointer-events:none; }
.mk-tile.swatch img { width:26dp; height:26dp; }
.ro-enter-wrap { position:relative; margin:12dp 3dp 3dp 11dp; }
.ro-enter-glow { position:absolute; left:-3dp; right:-3dp; top:-3dp; bottom:-3dp; border-radius:12dp; background-color:#ACCENT22; }
.cc-body .cui-button.ro-enter { display:block; position:relative; height:46dp; line-height:46dp; padding:0; margin:0;
  border-radius:9dp; background-color:#245DB6; border:1dp #FFFFFF33; text-align:center; }
.ro-enter-content { display:inline-block; }
.ro-enter .ro-icon { width:18dp; height:18dp; margin-right:8dp; image-color:#FFFFFF; }
.ro-enter .ro-label { font-size:17dp; font-weight:bold; color:#FFFFFF; }
.ro-enter-wrap:hover .ro-enter-glow { background-color:#ACCENT55; }
.cc-body .cui-button.ro-enter:hover { background-color:#286ACD; }
.cc-body .cui-button.ro-enter:active { background-color:#194786; }
)RCSS";
  }
}
