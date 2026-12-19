// The HUD (14) and expanded map (273) have independent lifetimes. The HUD artwork is submitted *before*
// DrawWindows by DrawMiniMap, which also advances pings, effect markers, party positions and native town buttons.
// Keep that call and place only its frame-local quads at the Rml element's position in the draw order.
#include "CustomUI.h"
#include "RoPlugin.h"

#include "Client/Mode/CGameMode.h"
#include "Client/Mode/ModeMgr.h"
#include "Client/Session/Session.h"
#include "Contents/World/World.h"
#include "Render/DeviceContext/DeviceContext.h"
#include "Render/Renderer.h"
#include "Resource/Bitmap/TextureNames.h"
#include "UI/Buttons/UIBitmapButton.h"
#include "UI/Buttons/UICheckBox.h"
#include "UI/Buttons/UISpriteButton.h"
#include "UI/Dialogs/UIEditctrlWnd.h"
#include "UI/Edit/UIEditCtrl.h"
#include "UI/Navigation/UIMiniMapWnd.h"
#include "UI/Navigation/UIMinimapZoomWnd.h"
#include "UI/Window/UIEnums.h"
#include "UI/Window/UIWindowMgr.h"
#include "UI/Window/WindowId.h"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <string>
#include <vector>

namespace {
  constexpr float kHudSide = 128, kHudTop = 16;
  constexpr int kLeft = 2, kTop = 19, kSide = 512;
  constexpr int kTown = 1000, kQuest = 2001;

  void (CGameMode::*g_drawMinimap)();
  std::vector<DepthPrimitive> g_layer;
  unsigned g_layerFrame;

  struct MapHook : CGameMode {
    void DrawMinimapDetour() {
      g_layer.clear();
      if (!cui::Enabled()) return (this->*g_drawMinimap)();
      auto& queue = g_renderer->noDepthAlphaQueue;
      const auto first = queue.size();
      (this->*g_drawMinimap)();
      // Includes the native path before the Rml context exists, on load failure and during native dialogs.
      if (first == queue.size() || !cui::Replaces(WID_MINIMAPZOOMWND)) return;
      if (!g_windowMgr.modal && g_windowMgr.minimapZoomWnd && g_windowMgr.minimapZoomWnd->geometry.visible) {
        g_layerFrame = g_renderer->frame;
        g_layer.assign(queue.begin() + first, queue.end());
      }
      queue.resize(first);
    }
  };

  class HudLayer final : public Rml::Element {
  public:
    using Element::Element;
    void OnRender() override {
      if (g_layer.empty() || g_layerFrame != g_renderer->frame) return;
      auto& queue = g_renderer->noDepthAlphaQueue;
      const auto first = queue.size();
      queue.insert(queue.end(), g_layer.begin(), g_layer.end());
      g_layer.clear();
      cui::FitMapLayer(*this, first, g_renderer->viewport.width - 144.f, kHudTop, kHudSide, kHudSide);
    }
  };

  // Use the head button's painted sprite, including the character's palette, not a generic player icon.
  class HeadLayer final : public Rml::Element {
  public:
    using Element::Element;
    void OnRender() override {
      auto* w = g_windowMgr.miniMapWnd;
      if (!w || !w->m_playerHead) return;
      auto* head = w->m_playerHead;
      const auto& r = head->geometry;
      if (!r.surface) return;
      if (head->m_dirty) head->Update(0);
      const auto first = g_renderer->noDepthAlphaQueue.size();
      r.surface->Draw(0, 0, r.width, r.height, 0xFFFFFFFF);
      cui::FitMapLayer(*this, first, 0, 0, static_cast<float>(r.width), static_cast<float>(r.height));
    }
  };

  CGameMode* ActiveMap() {
    auto* game = g_modeMgr.GetGameMode();
    return game && game->scene && game->scene->terrain && game->scene->player ? game : nullptr;
  }

  void HudCommand(int command) {
    cui::Defer([command] {
      if (auto* w = g_windowMgr.minimapZoomWnd) w->SendMsg(nullptr, UM_COMMAND, command, 0, 0, 0);
    });
  }

  // Rml's type registry is shared by the documents. Distinct pin types let either document be installed alone.
  template <bool Hud>
  class MiniBase : public cui::Window {
  protected:
    struct Pin {
      int command;
      float x, y;
      std::string icon, title;
    };
    std::vector<Pin> pins;
    std::uint64_t lastHash = 0;
    std::string map, title, code;
    int x = 0, y = 0, hovered = -1;
    virtual bool WasPan() const { return false; }

    void BindCommon(Rml::DataModelConstructor& c) {
      auto pin = c.RegisterStruct<Pin>();
      pin.RegisterMember("command", &Pin::command);
      pin.RegisterMember("x", &Pin::x);
      pin.RegisterMember("y", &Pin::y);
      pin.RegisterMember("icon", &Pin::icon);
      pin.RegisterMember("title", &Pin::title);
      c.RegisterArray<std::vector<Pin>>();
      c.Bind("pins", &pins);
      c.Bind("title", &title);
      c.Bind("code", &code);
      c.Bind("x", &x);
      c.Bind("y", &y);
      c.BindEventCallback("pinHover", [this](Rml::DataModelHandle, Rml::Event&, const Rml::VariantList& args) {
        hovered = args.empty() ? -1 : args.front().Get<int>();
      });
      c.BindEventCallback("pinClick", [this](Rml::DataModelHandle, Rml::Event& e, const Rml::VariantList& args) {
        e.StopPropagation();
        if (args.empty() || WasPan()) return;
        const auto i = args.front().Get<int>();
        if (static_cast<size_t>(i) >= pins.size()) return;
        const int command = pins[i].command;
        if (!command) return;
        if constexpr (Hud) {
          HudCommand(command);
        } else {
          cui::Defer([command] {
            auto* w = g_windowMgr.miniMapWnd;
            if (!w || w->dragging) return;
            if (command >= kQuest && !w->questMarks.count(command)) return;
            w->SendMsg(nullptr, UM_COMMAND, command, 0, 0, 0);
          });
        }
      });
    }

    bool UpdatePlayer(Rml::DataModelHandle h, CGameMode& game) {
      int column, row;
      game.PlayerCell(&column, &row);
      cui::Set(h, "x", x, column);
      cui::Set(h, "y", y, row);
      if (map == g_session.m_navigationPlayerMap && !title.empty()) return false;
      map = g_session.m_navigationPlayerMap;
      cui::Set(h, "code", code, cui::ToUtf8(map.c_str()));
      cui::Set(h, "title", title, cui::ToUtf8(g_session.GetPlayerMapDisplayName()));
      return true;
    }

    void AddButton(const UIBitmapButton& button, int command, float left, float top) {
      const float scale = 100.f / (Hud ? kHudSide : kSide);
      const auto& r = button.geometry;
      pins.push_back({command, (left + r.width * 0.5f) * scale, (top + r.height * 0.5f) * scale,
                      cui::ResourceSource(button.m_normalName), cui::ToUtf8(button.m_tooltip.c_str())});
    }

    void ShowHover() const {
      if (static_cast<size_t>(hovered) >= pins.size()) return;
      const auto& pin = pins[hovered];
      if (!pin.title.empty()) cui::Hover(pin.title, pin.command >= kTown ? "Click for directions" : "Click to delete this bookmark");
    }

    void OnHide() override { hovered = -1; }
  };

  class MinimapZoom final : public MiniBase<true> {
  public:
    const char* Key() const override { return "minimapzoom"; }
    int Id() const override { return WID_MINIMAPZOOMWND; }
    const char* Markup() const override {
      return R"RML(
<handle class="cui-title" move_target="#document"><span class="cui-title-text">{{title}}</span>
  <div class="cui-title-buttons" data-if="controls"><span class="cui-icon-button" data-class-disabled="zoom == 1" data-event-click="zoomOut">&#8722;</span><span
    class="cui-icon-button" data-class-disabled="zoom == 4" data-event-click="zoomIn">+</span></div></handle>
<div class="hud-viewport map-passthrough" data-event-mousescroll="wheel">
  <minimap-layer/>
  <div class="mini-pin" data-for="pin, i : pins" data-style-left="pin.x + '%'" data-style-top="pin.y + '%'"
    data-event-click="pinClick(i)" data-event-mouseover="pinHover(i)" data-event-mouseout="pinHover"><img data-attr-src="pin.icon"/></div>
  <div class="hud-location">{{x}}, {{y}} &#183; {{percent}}%</div>
</div>
<div class="hud-actions" data-if="controls"><span class="cui-button" data-class-active="markers" data-event-click="markersToggle">NPCs</span>
  <span class="cui-button" data-event-click="local">Local</span><span class="cui-button" data-event-click="world">World</span></div>
)RML";
    }

    void Bind(Rml::DataModelConstructor& c) override {
      static Rml::ElementInstancerGeneric<HudLayer> instancer;
      Rml::Factory::RegisterElementInstancer("minimap-layer", &instancer);
      BindCommon(c);
      c.Bind("zoom", &m_zoom);
      c.Bind("percent", &m_percent);
      c.Bind("markers", &m_markers);
      c.Bind("controls", &m_controls);
      const auto command = [&c](const char* name, int id) {
        c.BindEventCallback(name, [id](Rml::DataModelHandle, Rml::Event&, const Rml::VariantList&) { HudCommand(id); });
      };
      command("zoomIn", ID_PLUS);
      command("zoomOut", ID_MINUS);
      command("markersToggle", ID_TOGGLE_MINIMAP_MARKERS);
      command("local", ID_BUTTON1);
      command("world", ID_OPEN_WORLD_MAP);
      c.BindEventCallback("wheel", [this](Rml::DataModelHandle, Rml::Event& e, const Rml::VariantList&) {
        e.StopPropagation();
        const float delta = e.GetParameter<float>("wheel_delta_y", 0);
        if (m_controls && delta) HudCommand(delta < 0 ? ID_PLUS : ID_MINUS);
      });
    }

    void Update(Rml::DataModelHandle h) override {
      auto* w = g_windowMgr.minimapZoomWnd;
      auto* game = ActiveMap();
      if (!w || !game) return;
      const bool changed = UpdatePlayer(h, *game);
      cui::Set(h, "controls", m_controls, !w->m_buttons.empty() && w->m_buttons.front()->geometry.visible != 0);
      cui::Set(h, "markers", m_markers, g_windowMgr.minimapMarkersVisible != 0);
      cui::Set(h, "zoom", m_zoom, g_windowMgr.minimapZoom);
      cui::Set(h, "percent", m_percent, static_cast<int>(std::lround(100 * m_zoom)));
      cui::Hash hash;
      hash.Add(w->Uid());
      hash.Add(m_markers);
      if (m_markers) {
        for (const auto& [index, button] : w->m_zoom) {
          if (!button->geometry.visible) continue;
          hash.Add(index);
          hash.Add(button->geometry.x);
          hash.Add(button->geometry.y);
        }
      }
      if (changed || hash.value != lastHash) {
        lastHash = hash.value;
        pins.clear();
        if (m_markers) {
          for (const auto& [index, button] : w->m_zoom) {
            if (!button->geometry.visible) continue;
            const float left = static_cast<float>(button->geometry.x + w->geometry.x - g_renderer->viewport.width + 144);
            const float top = button->geometry.y + w->geometry.y - kHudTop;
            AddButton(*button, index + kTown, left, top);
          }
        }
        h.DirtyVariable("pins");
      }
      ShowHover();
    }

  private:
    float m_zoom = 1;
    int m_percent = 100;
    bool m_markers = false, m_controls = false;
  };

  class Minimap final : public MiniBase<false> {
  public:
    const char* Key() const override { return "minimap"; }
    int Id() const override { return WID_MINIMAPWND; }
    const char* Markup() const override {
      return R"RML(
<handle class="cui-title" move_target="#document"><span class="cui-title-text">{{title}} ({{code}}) &#183; {{x}}, {{y}}</span>
  <div class="cui-title-buttons"><span class="cui-icon-button" data-event-click="close">&#215;</span></div></handle>
<div class="local-tools">
  <span class="cui-button" data-class-active="quests" data-event-click="toggleQuests">Quests</span>
  <span class="cui-button" data-class-active="towns" data-event-click="toggleTowns">NPCs</span>
  <span class="cui-button" data-class-active="members" data-event-click="toggleMembers">Members</span>
  <span class="cui-button" data-class-active="placing" data-event-click="bookmark">{{placing ? 'Cancel' : 'Bookmark'}}</span>
  <div class="map-magnify"><span class="cui-icon-button" data-event-click="magnify(-1)" data-class-disabled="zoom == 1">&#8722;</span><span
    class="cui-button" data-event-click="magnify(0)">Fit</span><span class="cui-icon-button" data-event-click="magnify(1)" data-class-disabled="zoom == 4">+</span></div>
</div>
<div class="local-body" data-style-height="side + 'px'" data-style-width="side + 'px'">
  <div class="map-viewport" data-class-placing="placing" data-event-mousescroll="zoomWheel" data-event-mousedown="panBegin"
    data-event-drag="panMove" data-event-click="place" data-event-mouseup="cancelRight">
    <div class="map-plane" data-style-left="(0 - panX * zoom * 100) + '%'" data-style-top="(0 - panY * zoom * 100) + '%'"
      data-style-width="zoom * 100 + '%'" data-style-height="zoom * 100 + '%'">
      <img class="local-art" data-attr-src="image"/>
      <div class="mini-pin" data-for="pin, i : pins" data-class-passive="pin.command == 0" data-style-left="pin.x + '%'" data-style-top="pin.y + '%'"
        data-event-click="pinClick(i)" data-event-mouseover="pinHover(i)" data-event-mouseout="pinHover"><img data-attr-src="pin.icon"/></div>
      <head-layer data-style-left="playerX + '%'" data-style-top="playerY + '%'"/>
      <div class="local-target" data-if="editing" data-style-left="targetX + '%'" data-style-top="targetY + '%'"></div>
    </div>
  </div>
</div>
<div class="local-editor" data-if="editing"><input id="bookmark-label" type="text" placeholder="Bookmark name" maxlength="20" data-value="label" data-event-keydown="memoKey"/>
  <span class="cui-button" data-event-click="save">Save</span><span class="cui-button" data-event-click="cancel">Cancel</span></div>
<div class="local-hint cui-muted">{{hint}}</div>
)RML";
    }

    void Bind(Rml::DataModelConstructor& c) override {
      static Rml::ElementInstancerGeneric<HeadLayer> instancer;
      Rml::Factory::RegisterElementInstancer("head-layer", &instancer);
      BindCommon(c);
      m_view.Bind(c);
      c.Bind("image", &m_image);
      c.Bind("side", &m_side);
      c.Bind("playerX", &m_playerX);
      c.Bind("playerY", &m_playerY);
      c.Bind("towns", &m_towns);
      c.Bind("quests", &m_quests);
      c.Bind("members", &m_members);
      c.Bind("placing", &m_placing);
      c.Bind("editing", &m_editing);
      c.Bind("targetX", &m_targetX);
      c.Bind("targetY", &m_targetY);
      c.Bind("label", &m_label);
      c.Bind("hint", &m_hint);
      const auto toggle = [&c](const char* name, UICheckBox* UIMiniMapWnd::*box) {
        c.BindEventCallback(name, [box](Rml::DataModelHandle, Rml::Event&, const Rml::VariantList&) {
          cui::Defer([box] {
            if (auto* w = g_windowMgr.miniMapWnd) (w->*box)->OnLBtnDown(0, 0);
          });
        });
      };
      toggle("toggleQuests", &UIMiniMapWnd::questCheckBox);
      toggle("toggleTowns", &UIMiniMapWnd::townCheckBox);
      toggle("toggleMembers", &UIMiniMapWnd::guildCheckBox);
      c.BindEventCallback("close", [](Rml::DataModelHandle, Rml::Event&, const Rml::VariantList&) {
        cui::Defer([] { g_windowMgr.CloseWindow(WID_MINIMAPWND); });
      });
      c.BindEventCallback("bookmark", [this](Rml::DataModelHandle h, Rml::Event&, const Rml::VariantList&) {
        if (m_placing) {
          Cancel(h);
        } else if (m_memos >= 20) {
          Hint(h, "20 bookmarks saved. Select one to delete it first.");
        } else {
          cui::Defer([] {
            if (auto* w = g_windowMgr.miniMapWnd) w->SendMsg(nullptr, UM_COMMAND, ID_BOOKMARK, 0, 0, 0);
          });
        }
      });
      c.BindEventCallback("place", &Minimap::Place, this);
      c.BindEventCallback("save", &Minimap::Save, this);
      c.BindEventCallback("memoKey", &Minimap::Save, this);
      c.BindEventCallback("cancel", [this](Rml::DataModelHandle h, Rml::Event&, const Rml::VariantList&) { Cancel(h); });
      c.BindEventCallback("cancelRight", [this](Rml::DataModelHandle h, Rml::Event& e, const Rml::VariantList&) {
        if (m_placing && e.GetParameter<int>("button", 0) == 1) Cancel(h);
      });
    }

    void Update(Rml::DataModelHandle h) override {
      auto* w = g_windowMgr.miniMapWnd;
      auto* game = ActiveMap();
      if (!w || !game) return;
      const bool changed = UpdatePlayer(h, *game);
      if (changed || m_uid != w->Uid()) {
        m_uid = w->Uid();
        m_view.Reset(h);
        cui::Set(h, "editing", m_editing, false);
        cui::Set(h, "label", m_label, std::string());
        if (changed) {
          if (!m_image.empty()) Rml::ReleaseTexture(m_image);
          cui::Set(h, "image", m_image, cui::ResourceSource(std::string(g_uiTexturePathPrefix) + "map\\" + map + ".bmp"));
        }
        Hint(h, kGuide);
      }
      const auto& screen = g_renderer->viewport;
      const float scale = cui::g_settings.scale;
      const float side = std::min({kSide * scale, screen.width - 24 * scale, std::max(150 * scale, screen.height - 154 * scale)});
      cui::Set(h, "side", m_side, side);
      cui::Set(h, "towns", m_towns, w->townCheckBox->geometry.state != CHECKBOX_UNCHECKED);
      cui::Set(h, "quests", m_quests, w->questCheckBox->geometry.state != CHECKBOX_UNCHECKED);
      cui::Set(h, "members", m_members, w->guildCheckBox->geometry.state != CHECKBOX_UNCHECKED);
      cui::Set(h, "playerX", m_playerX, Left(*w, x));
      cui::Set(h, "playerY", m_playerY, Top(*w, y));
      if (m_placing != (w->dragging != 0)) {
        cui::Set(h, "placing", m_placing, w->dragging != 0);
        Hint(h, m_placing ? "Click a point on the map. Right-click to cancel." : kGuide);
        if (!m_placing) cui::Set(h, "editing", m_editing, false);
      }
      UpdatePins(h, *w, *game);
      if (!m_placing) ShowHover();
    }

  private:
    bool WasPan() const override { return m_view.panned; }
    static constexpr const char* kGuide = "Click a marker for directions. Scroll to zoom, drag to pan.";
    static float Left(const UIMiniMapWnd& w, int cell) { return (w.originX + cell * w.scale - kLeft) * 100.f / kSide; }
    static float Top(const UIMiniMapWnd& w, int cell) { return (w.originY - cell * w.scale - kTop) * 100.f / kSide; }

    void UpdatePins(Rml::DataModelHandle h, const UIMiniMapWnd& w, const CGameMode& game) {
      cui::Hash hash;
      hash.Add(w.Uid());
      hash.Add(m_towns);
      hash.Add(m_members);
      hash.Add(m_quests);
      if (m_quests) hash.Add(w.questMarks.size());
      if (m_members) {
        const auto members = [&hash](const auto& list) {
          hash.Add(list.size());
          for (const auto& [account, pos] : list) {
            hash.Add(account);
            hash.Add(pos.x);
            hash.Add(pos.y);
          }
        };
        members(game.partyPosList);
        members(game.guildPosList);
      }
      hash.Add(game.bossAlarmAndCopyNameFlags[0]);
      hash.Add(game.bossMonsterX);
      hash.Add(game.bossMonsterY);
      for (const auto* button : w.memoButtons) {
        if (button->geometry.x <= 0) continue;
        hash.Add(button->geometry.x);
        hash.Add(button->geometry.y);
        hash.Add(button->m_tooltip);
      }
      if (hash.value == lastHash) return;
      lastHash = hash.value;
      pins.clear();
      const auto buttonPin = [&](const UIBitmapButton* button, int command) {
        AddButton(*button, command, static_cast<float>(button->geometry.x - kLeft), static_cast<float>(button->geometry.y - kTop));
      };
      const auto icon = [](const char* name) { return cui::ResourceSource(std::string(g_uiTexturePathPrefix) + "minimap\\" + name); };
      if (!w.marks[2].empty()) {
        static const std::string warp = icon("warp.bmp");
        for (const auto& mark : w.marks[2]) {
          pins.push_back({0, (mark.x + 6 - kLeft) * 100.f / kSide, (mark.y + 6 - kTop) * 100.f / kSide, warp, {}});
        }
      }
      if (m_members) {
        static const std::string guild = icon("guild.bmp"), party = icon("Party.bmp");
        for (const auto& [account, pos] : game.guildPosList) {
          if (!game.partyPosList.count(account)) pins.push_back({0, Left(w, pos.x), Top(w, pos.y), guild, {}});
        }
        for (const auto& [account, pos] : game.partyPosList) pins.push_back({0, Left(w, pos.x), Top(w, pos.y), party, {}});
      }
      if (game.bossAlarmAndCopyNameFlags[0] && game.bossMonsterX >= 0 && game.bossMonsterY >= 0) {
        auto* boss = static_cast<UIBitmapButton*>(w.bossButton);
        pins.push_back({0, Left(w, game.bossMonsterX), Top(w, game.bossMonsterY), cui::ResourceSource(boss->m_normalName), {}});
      }
      if (m_towns) {
        for (const auto& [index, button] : w.townButtons) buttonPin(button, kTown + index);
      }
      if (m_quests) {
        // ReceiveMinimapMarker appends a fresh set of buttons for every packet. Only the last set represents the
        // current markers. Keep its actual command IDs so SendMsg resolves the corresponding navigation targets.
        auto button = w.questButtons.rbegin();
        for (auto it = game.minimapMarkers.rbegin(); it != game.minimapMarkers.rend() && button != w.questButtons.rend(); ++it) {
          const auto& mark = it->second;
          if (!mark.questIconId) continue;
          if (mark.x >= 0 && mark.y >= 0) buttonPin(button->second, button->first);
          ++button;
        }
      }
      m_memos = 0;
      for (const auto* button : w.memoButtons) {
        if (button->geometry.x <= 0 || button->geometry.y <= 0) continue;
        buttonPin(button, button->geometry.id);
        ++m_memos;
      }
      h.DirtyVariable("pins");
    }

    void Hint(Rml::DataModelHandle h, const std::string& value) { cui::Set(h, "hint", m_hint, value); }

    void Cancel(Rml::DataModelHandle h) {
      cui::Set(h, "editing", m_editing, false);
      cui::Set(h, "label", m_label, std::string());
      cui::Defer([] {
        if (auto* w = g_windowMgr.miniMapWnd) w->dragging = 0;
      });
    }

    void Place(Rml::DataModelHandle h, Rml::Event& e, const Rml::VariantList&) {
      if (!m_placing || m_view.panned) return;
      auto* viewport = e.GetCurrentElement();
      const auto delta = e.GetUnprojectedMouseScreenPos() - viewport->GetAbsoluteOffset();
      const auto size = viewport->GetBox().GetSize();
      m_clickX = kLeft + static_cast<int>(kSide * (m_view.x + delta.x / size.x / m_view.zoom));
      m_clickY = kTop + static_cast<int>(kSide * (m_view.y + delta.y / size.y / m_view.zoom));
      if (m_clickX <= 6) {
        Hint(h, "Choose a point farther from the left edge.");
        return;
      }
      cui::Set(h, "targetX", m_targetX, (m_clickX - kLeft) * 100.f / kSide);
      cui::Set(h, "targetY", m_targetY, (m_clickY - kTop) * 100.f / kSide);
      cui::Set(h, "editing", m_editing, true);
      Hint(h, "Enter a name and press Enter to save.");
      if (auto* input = viewport->GetOwnerDocument()->GetElementById("bookmark-label")) input->Focus();
    }

    void Save(Rml::DataModelHandle h, Rml::Event& e, const Rml::VariantList&) {
      if (e.GetId() == Rml::EventId::Keydown) {
        const int key = e.GetParameter<int>("key_identifier", 0);
        if (key != Rml::Input::KI_RETURN) return;
        e.StopPropagation();
      }
      if (!m_editing) return;
      auto label = cui::FromUtf8(m_label);
      if (label.find_first_not_of(' ') == std::string::npos || label.find_first_of(",\t\r\n") != std::string::npos || label.size() > 20 ||
          cui::ToUtf8(label.c_str()) != m_label) {
        Hint(h, "Use a short name (20 bytes max) without commas or line breaks.");
        return;
      }
      // Let the game place, write and reload the bookmark. Open the native editor only for the commit, so there
      // is no hidden input stealing focus while the player types or after a map change.
      cui::Defer([this, h, label = std::move(label)] {
        auto* w = g_windowMgr.miniMapWnd;
        if (!w || w->Uid() != m_uid || !w->dragging || g_windowMgr.editCtrlWnd) return;
        if (w->LoadMemos() >= 20) {
          Hint(h, "20 bookmarks saved. Select one to delete it first.");
          return;
        }
        w->OnLBtnDown(m_clickX, m_clickY);
        auto* editor = g_windowMgr.editCtrlWnd;
        if (!editor) return;
        editor->edit->SetText(label.c_str());
        editor->SendMsg(editor->edit, UM_COMMAND, ID_OK, 0, 0, 0);
        if (g_windowMgr.editCtrlWnd) {
          g_windowMgr.CloseWindow(WID_EDITCTRLWND);
          w->SendMsg(nullptr, UM_COMMAND, ID_BOOKMARK, 0, 0, 0);
          Hint(h, "Unable to save. Check the client's Memo folder.");
          return;
        }
        if (auto* doc = cui::FindDocument(Key())) {
          if (auto* input = doc->GetElementById("bookmark-label")) input->Blur();
        }
        cui::Set(h, "label", m_label, std::string());
      });
    }

    cui::MapView m_view;
    std::string m_image, m_label, m_hint;
    unsigned m_uid = 0;
    int m_clickX = 0, m_clickY = 0, m_memos = 0;
    float m_side = kSide, m_playerX = 0, m_playerY = 0, m_targetX = 0, m_targetY = 0;
    bool m_towns = false, m_quests = false, m_members = false, m_placing = false, m_editing = false;
  };
}

bool cui::InstallMinimap(const RoHostApi* host) {
  if (std::find(g_settings.windows.begin(), g_settings.windows.end(), "minimapzoom") == g_settings.windows.end()) return true;
  return ro::Hook(host, &CGameMode::DrawMiniMap, &MapHook::DrawMinimapDetour, g_drawMinimap, kName);
}

std::unique_ptr<cui::Window> cui::MakeMinimap() { return std::make_unique<Minimap>(); }
std::unique_ptr<cui::Window> cui::MakeMinimapZoom() { return std::make_unique<MinimapZoom>(); }

std::string cui::MinimapSheet() {
  return R"(
.cui-minimapzoom { width: 184dp; background-color: transparent; }
.cui-minimapzoom .cui-title-text { margin-right: 56dp; }
.hud-viewport { position: relative; width: 184dp; height: 184dp; overflow: hidden; clip: always; }
minimap-layer { display: block; position: absolute; width: 100%; height: 100%; pointer-events: none; }
.hud-location { position: absolute; bottom: 3dp; left: 3dp; font-size: 11dp; line-height: 18dp; padding: 0 5dp;
  background-color: #000000aa; color: #ffffff; border-radius: 4dp; pointer-events: none; }
.hud-actions, .local-tools, .local-editor { display: flex; flex-wrap: wrap; align-items: center; justify-content: space-between; padding: 5dp 6dp 2dp; }
.hud-actions { background-color: #TITLE; border-radius: 0 0 8dp 8dp; }
.hud-actions .cui-button { width: 32%; margin-right: 0; padding: 0; text-align: center; }
.local-tools .active, .hud-actions .active { background-color: #ACCENT; color: #ffffff; }
.cui-minimap { width: 524dp; }
.local-body { position: relative; margin: 0 auto; overflow: hidden; background-color: #TRACK; }
.local-art { position: absolute; width: 100%; height: 100%; opacity: 0.82; }
.mini-pin { position: absolute; margin-left: -10dp; margin-top: -10dp; width: 20dp; height: 20dp;
  cursor: pointer; pointer-events: auto; border-radius: 6dp; }
.mini-pin:hover { background-color: #ACCENT; }
.mini-pin img { position: absolute; width: 16dp; height: 16dp; left: 2dp; top: 2dp; pointer-events: none; }
.mini-pin.passive, .placing .mini-pin { pointer-events: none; }
head-layer { display: block; position: absolute; width: 26dp; height: 26dp; margin: -14dp 0 0 -14dp;
  background-color: #00000066; border: 1dp #ffffff; border-radius: 13dp; pointer-events: none; }
.local-target { position: absolute; width: 14dp; height: 14dp; margin: -9dp 0 0 -9dp;
  background-color: #ACCENT; border: 2dp #ffffff; border-radius: 9dp; pointer-events: none; }
.local-hint { padding: 5dp 10dp; }
)";
}
