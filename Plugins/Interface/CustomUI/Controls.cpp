#include "Controls.h"
#include "Contents/Items/ItemInfo.h"
#include "Render/DeviceContext/DeviceContext.h"
#include "Render/Renderer.h"
#include "Render/Textures/Texture.h"
#include "UI/Cooldowns/CooldownOwner.h"
#include "UI/Window/UIEnums.h"
#include "UI/Window/UIWindow.h"
#include "UI/Window/UIWindowMgr.h"
#include "UI/Window/WindowId.h"
#include <algorithm>

namespace {
  // RmlUi's EncodeRml plus "{": RmlUi looks for {{ data bindings before decoding entities, so game text with
  // "{{" (a name, an item, a chat line) would fail to instance and vanish.
  std::string EncodeRml(const std::string& text) {
    std::string out = Rml::StringUtilities::EncodeRml(text);
    for (size_t at = out.find('{'); at != std::string::npos; at = out.find('{', at + 6)) out.replace(at, 1, "&#123;");
    return out;
  }
  using std::to_string;
  std::string Icon(const std::string& src) {
    return src.empty() ? std::string{} : "<img class='cc-icon' src=\"" + EncodeRml(src) + "\"/>";
  }
  std::string Event(const char* type, int id) {
    return id < 0 ? std::string{} : " data-event-" + std::string(type) + "='ccAction(" + to_string(id) + ")'";
  }

  enum class Input { Move, Down, Up, Double, RightDown, RightUp, Wheel };

  // UIWindowMgr::ProcessMouse for one root window: the capturing control (scroll bar thumb, edit selection) or the
  // deepest visible child under the point gets the event in its own coordinates. A press on the root itself would
  // start the native frame's move; the document's title bar moves the document instead.
  void Dispatch(UIWindow& root, Input input, int x, int y, int wheel) {
    const int screenX = root.geometry.x + x, screenY = root.geometry.y + y;
    UIWindow* target = g_windowMgr.Capture();
    if (!target || (target != &root && !target->IsDescendantOf(&root))) target = root.HitTest(screenX, screenY);
    if (!target) return;
    int left = 0, top = 0;
    target->ToScreen(left, top);
    const int lx = screenX - left, ly = screenY - top;
    const bool own = target == &root;
    switch (input) {
    case Input::Move: target->OnMouseMove(lx, ly); target->OnMouseHover(lx, ly); break;
    case Input::Down:
      if (target->IsEditable()) g_windowMgr.SetFocus(target);
      if (!own) target->OnLBtnDown(lx, ly);
      break;
    case Input::Double: if (!own) { target->OnLBtnDown(lx, ly); target->OnLBtnDblClk(lx, ly); } break;
    case Input::Up: target->OnLBtnUp(lx, ly); break;
    case Input::RightDown: target->OnRBtnDown(lx, ly); break;
    case Input::RightUp: target->OnRBtnUp(lx, ly); break;
    case Input::Wheel: target->OnWheel(wheel); break;
    }
  }

  // <cui-native wid="…" rx="…" ry="…" rw="…" rh="…">: a rectangle of the game window's own drawing (window
  // coordinates), placed and clipped like the world map's layers.
  class NativeLayer final : public Rml::Element {
  public:
    using Element::Element;

    struct Area {
      int x, y, width, height;
    };
    Area Rect(const UIWindow& w) const {
      const int x = GetAttribute<int>("rx", 0), y = GetAttribute<int>("ry", 0);
      const int width = GetAttribute<int>("rw", 0), height = GetAttribute<int>("rh", 0);
      return {x, y, width > 0 ? width : w.geometry.width - x, height > 0 ? height : w.geometry.height - y};
    }

    void OnRender() override {
      UIWindow* w = cui::Lookup(GetAttribute<int>("wid", 0));
      if (!w || !w->geometry.surface) return;
      const Area area = Rect(*w);
      if (area.width <= 0 || area.height <= 0) return;
      const auto& g = w->geometry;
      const auto first = g_renderer->noDepthAlphaQueue.size();
      // Same order as UIWindowMgr::DrawWindows.
      w->Update(0);
      if (w->m_cached == 1) {
        if (w->m_texture) w->m_texture->Draw(g.x, g.y, g.width, g.height, w->Color());
      } else {
        g.surface->Draw(g.x, g.y, g.width, g.height, w->Color());
      }
      w->FlushPrimitives();
      // UIWindowMgr::DrawWindows submits cooldown overlays right after a window's surface.
      g_cooldownOwner->SubmitNormal();
      cui::FitMapLayer(*this, first, static_cast<float>(g.x + area.x), static_cast<float>(g.y + area.y), static_cast<float>(area.width),
                       static_cast<float>(area.height));
    }

    void ProcessDefaultAction(Rml::Event& event) override {
      Element::ProcessDefaultAction(event);
      Input input;
      int wheel = 0;
      const int button = event.GetParameter<int>("button", 0);
      switch (event.GetId()) {
      case Rml::EventId::Mousemove: input = Input::Move; break;
      case Rml::EventId::Mousedown: input = button == 1 ? Input::RightDown : Input::Down; break;
      case Rml::EventId::Mouseup: input = button == 1 ? Input::RightUp : Input::Up; break;
      case Rml::EventId::Dblclick: if (button != 0) return; input = Input::Double; break;
      case Rml::EventId::Mousescroll:
        // RmlUi counts lines down; the game reads WM_MOUSEWHEEL deltas (120 per notch, up positive).
        wheel = static_cast<int>(-event.GetParameter<float>("wheel_delta_y", 0.f) * WHEEL_DELTA);
        if (!wheel) return;
        input = Input::Wheel;
        event.StopPropagation();
        break;
      default: return;
      }
      const int id = GetAttribute<int>("wid", 0);
      UIWindow* w = cui::Lookup(id);
      if (!w) return;
      const Area area = Rect(*w);
      const auto size = GetBox().GetSize();
      if (size.x <= 0 || size.y <= 0) return;
      const auto at = GetAbsoluteOffset();
      const float mx = event.GetParameter<float>("mouse_x", 0.f) - at.x, my = event.GetParameter<float>("mouse_y", 0.f) - at.y;
      const int x = static_cast<int>(mx * area.width / size.x) + area.x;
      const int y = static_cast<int>(my * area.height / size.y) + area.y;
      const auto uid = w->Uid();
      cui::Defer([id, uid, input, x, y, wheel] {
        if (UIWindow* live = cui::Lookup(id); live && live->Uid() == uid) Dispatch(*live, input, x, y, wheel);
      });
    }
  };
}

namespace cui {
  Action Message(int message, int a, int b, int c, int d) {
    return [=](UIWindow& w) { w.SendMsg(nullptr, message, a, b, c, d); };
  }
  Action Command(int command, int value) { return Message(UM_COMMAND, command, value); }
  Action Close(int id) { return [id](UIWindow&) { g_windowMgr.CloseWindow(static_cast<WindowId>(id)); }; }
  void Click(UIWindow& control) {
    const int x = control.geometry.width / 2, y = control.geometry.height / 2;
    control.OnLBtnDown(x, y);
    control.OnLBtnUp(x, y);
    if (g_windowMgr.Capture() == &control) g_windowMgr.ReleaseCapture();
  }

  int Controls::Add(Action action) {
    if (!action) return -1;
    actions.push_back(std::move(action));
    return static_cast<int>(actions.size()) - 1;
  }
  std::string Controls::On(const char* event, Action action) { return Event(event, Add(std::move(action))); }
  void Controls::Label(const std::string& text) { Rich(EncodeRml(text)); }
  void Controls::Rich(const std::string& rml) { body += "<div class='cc-label'>" + rml + "</div>"; }
  void Controls::Image(const std::string& src, const std::string& caption) {
    body += "<img class='cc-image' src=\"" + EncodeRml(src) + "\"/>";
    if (!caption.empty()) Label(caption);
  }
  void Controls::Button(const std::string& text, Action action, bool enabled, const std::string& icon) {
    body += "<div class='cui-button cc-button";
    body += enabled ? "'" + Event("click", Add(std::move(action))) : " cc-disabled'";
    body += ">" + Icon(icon) + EncodeRml(text) + "</div>";
  }
  void Controls::Check(const std::string& text, bool checked, Action toggle, bool enabled) {
    // A styled box and its label, the whole row clickable (Fitts): never ASCII brackets.
    body += "<div class='cc-check";
    body += checked ? " checked" : "";
    body += enabled ? "'" : " cc-disabled'";
    body += Event("click", Add(std::move(toggle))) + "><span class='cc-box'><span class='cc-tick'/></span><span class='cc-check-text'>" +
            EncodeRml(text) + "</span></div>";
  }
  void Controls::Tab(const std::string& text, bool selected, Action select) {
    body += "<div class='cui-tab cc-button";
    body += selected ? " selected'" : "'";
    body += Event("click", Add(std::move(select))) + ">" + EncodeRml(text) + "</div>";
  }
  void Controls::BeginActions() { body += "<div class='cc-actions'>"; }
  void Controls::Gap() { body += "<div class='cc-actions-gap'/>"; }
  void Controls::Primary(const std::string& text, Action action, bool enabled, const std::string& icon) {
    body += "<div class='cc-primary'>";
    Button(text, std::move(action), enabled, icon);
    body += "</div>";
  }
  void Controls::Danger(const std::string& text, Action action, bool enabled, const std::string& icon) {
    body += "<div class='cc-danger'>";
    Button(text, std::move(action), enabled, icon);
    body += "</div>";
  }
  void Controls::EndActions() { body += "</div>"; }
  void Controls::BeginRow() { body += "<div class='cc-row'>"; }
  void Controls::EndRow() { body += "</div>"; }
  void Controls::BeginList() { body += "<div class='cc-list'>"; }
  void Controls::EndList() { body += "</div>"; }
  void Controls::Row(const std::string& text, bool selected, Action select, Action activate, const std::string& icon) {
    body += "<div class='cc-option'";
    this->selected.push_back(selected);
    body += Event("click", Add(std::move(select)));
    body += Event("dblclick", Add(std::move(activate))) + ">" + Icon(icon) + EncodeRml(text) + "</div>";
  }
  void Controls::Field(const std::string& key, const std::string& label, const std::string& initial, int maxLength,
                       FieldType type, Action submit) {
    if (!label.empty()) Label(label);
    if (type == FieldType::Multiline) {
      body += "<textarea class='cc-field' id='" + EncodeRml(key) + "' maxlength='" + to_string(maxLength) + "'>" + EncodeRml(initial) + "</textarea>";
      return;
    }
    body += "<input class='cc-field' id=\"" + EncodeRml(key) + "\" type='";
    body += type == FieldType::Password ? "password'" : "text'";
    if (type == FieldType::Number) body += " data-event-change='ccNumber'";
    if (maxLength > 0) body += " maxlength='" + to_string(maxLength) + "'";
    body += Event("keydown", Add(std::move(submit))) + " value=\"" + EncodeRml(initial) + "\"/>";
  }
  void Controls::Item(const ITEM_INFO& item, Action activate, int dragSource, int slot, Action describe, Action drag) {
    const auto index = hovers.size();
    hovers.emplace_back([item] { Hover(ItemTitle(item), ItemDescription(item)); });
    if (!describe) describe = [item](UIWindow&) { DescribeItem(item); };
    const int right = Add(std::move(describe));
    if (!drag && dragSource) drag = [=](UIWindow&) { DragItem(dragSource, item, slot); };
    const int left = Add(std::move(drag));
    body += "<div class='cui-slot' data-event-mouseover='ccHover(" + to_string(index) + ")' data-event-mouseout='ccHover(-1)'";
    body += " data-event-mousedown='ccAction(" + to_string(left) + "," + to_string(right) + ")'";
    body += Event("dblclick", Add(std::move(activate))) + ">" + Icon(ItemIcon(item));
    if (item.quantity > 1) body += "<span class='cui-slot-count'>" + to_string(item.quantity) + "</span>";
    body += "</div>";
  }
  void Controls::Progress(const std::string& label, int current, int maximum) {
    Label(label + "  " + to_string(current) + " / " + to_string(maximum));
    const auto pct = maximum > 0 ? std::clamp(current * 100LL / maximum, 0LL, 100LL) : 0LL;
    body += "<div class='cc-track'><div class='cc-fill' style='width:" + to_string(pct) + "%;'></div></div>";
  }
  void Controls::Native(UIWindow& window, int top) {
    NativeArea(window, 0, top, window.geometry.width, window.geometry.height - top);
  }
  void Controls::NativeArea(UIWindow& window, int x, int y, int width, int height) {
    if (width <= 0 || height <= 0) return;
    body += "<cui-native class='cc-native' wid='" + to_string(window.geometry.id) + "' rx='" + to_string(x) + "' ry='" + to_string(y) +
            "' rw='" + to_string(width) + "' rh='" + to_string(height) + "' style='width:" + to_string(width) + "dp;height:" +
            to_string(height) + "dp;'/>";
  }
  void Controls::NativeButtons(UIWindow& window, const std::vector<std::pair<int, std::string>>& labels) {
    BeginRow();
    for (const auto& [id, label] : labels) {
      for (auto* child : window.m_children) {
        if (child->geometry.visible && child->geometry.id == id && child->geometry.x > -50) {
          Button(label, Command(id));
          break;
        }
      }
    }
    EndRow();
  }
  void Controls::Confirm(const std::string& rml, Action accept, Action cancel, const std::string& yes, const std::string& no) {
    Rich(rml);
    BeginRow();
    if (accept) Button(yes, std::move(accept));
    if (cancel) Button(no, std::move(cancel));
    EndRow();
  }

  ControlsWindow::ControlsWindow(int id, const char* key, const char* title, int width, Action close)
      : id_(id), key_(key), close_(std::move(close)) {
    const bool prompt = id == kModalId || id == kAutoReturnId || id == WID_WAITWND;
    markup_ = prompt ? "<div class='cc-panel cc-prompt'" : "<div class='cc-panel'";
    if (width > 0) markup_ += " style='width:" + to_string(width) + "dp;'";
    markup_ += ">";
    if (*title) {
      markup_ += "<handle class='cui-title' move_target='#document'><span class='cui-title-text'>" + EncodeRml(title) + "</span>";
      if (close_) markup_ += "<div class='cui-title-buttons'><span class='cui-icon-button' data-event-click='ccClose'>&#215;</span></div>";
      markup_ += "</handle>";
    }
    markup_ += "<div class='cui-content cc-body' id='cc-body'></div></div>";
  }
  const char* ControlsWindow::Markup() const { return markup_.c_str(); }
  void ControlsWindow::Bind(Rml::DataModelConstructor& model) {
    static Rml::ElementInstancerGeneric<NativeLayer> native;
    Rml::Factory::RegisterElementInstancer("cui-native", &native);
    dirty_ = true;
    model.BindEventCallback("ccClose", [this](Rml::DataModelHandle, Rml::Event&, const Rml::VariantList&) {
      Defer([id = Id(), uid = uid_, action = close_] {
        if (auto* window = Lookup(id); window && window->Uid() == uid) action(*window);
      });
    });
    model.BindEventCallback("ccAction", [this](Rml::DataModelHandle, Rml::Event& event, const Rml::VariantList& args) {
      if (event.GetId() == Rml::EventId::Keydown && event.GetParameter<int>("key_identifier", 0) != Rml::Input::KI_RETURN) return;
      const unsigned button = args.size() > 1 ? event.GetParameter<int>("button", 0) : 0;
      if (button >= args.size()) return;
      const unsigned index = args[button].Get<int>();
      if (index >= controls_.actions.size()) return;
      Defer([id = Id(), uid = uid_, action = controls_.actions[index]] {
        if (auto* window = Lookup(id); window && window->Uid() == uid) action(*window);
      });
    });
    model.BindEventCallback("ccHover", [this](Rml::DataModelHandle, Rml::Event&, const Rml::VariantList& args) {
      hovered_ = args.empty() ? -1 : args.front().Get<int>();
    });
    model.BindEventCallback("ccNumber", [](Rml::DataModelHandle, Rml::Event& event, const Rml::VariantList&) {
      auto* field = rmlui_dynamic_cast<Rml::ElementFormControl*>(event.GetCurrentElement());
      if (!field) return;
      auto text = field->GetValue();
      auto end = std::remove_if(text.begin(), text.end(), [](char c) { return c < '0' || c > '9'; });
      if (end != text.end()) { text.erase(end, text.end()); field->SetValue(text); }
    });
  }
  std::string ControlsWindow::Value(const std::string& key) const {
    auto* doc = FindDocument(Key());
    auto* field = doc ? rmlui_dynamic_cast<Rml::ElementFormControl*>(doc->GetElementById(key)) : nullptr;
    return field ? field->GetValue() : std::string{};
  }
  void ControlsWindow::Update(Rml::DataModelHandle) {
    auto* window = Lookup(Id());
    if (!window) return;
    const auto stamp = Stamp(*window);
    if (dirty_ || window->Uid() != uid_ || stamp != stamp_) {
      auto* doc = FindDocument(Key());
      auto* body = doc ? doc->GetElementById("cc-body") : nullptr;
      if (!body) return;
      const bool reset = dirty_ || window->Uid() != uid_;
      uid_ = window->Uid();
      stamp_ = stamp;
      dirty_ = false;
      Controls next;
      Build(next, *window);
      const bool rebuild = reset || next.body != controls_.body;
      if (rebuild) {
        struct Edit { std::string id, text; bool focused; int start, end; };
        std::vector<Edit> edits;
        if (!reset) {
          Rml::ElementList fields;
          body->GetElementsByClassName(fields, "cc-field");
          for (auto* element : fields) {
            auto* field = rmlui_dynamic_cast<Rml::ElementFormControl*>(element);
            if (!field) continue;
            Edit edit{field->GetId(), field->GetValue(), field == doc->GetContext()->GetFocusElement(), 0, 0};
            if (edit.focused) {
              if (auto* input = rmlui_dynamic_cast<Rml::ElementFormControlInput*>(field)) input->GetSelection(&edit.start, &edit.end, nullptr);
              if (auto* area = rmlui_dynamic_cast<Rml::ElementFormControlTextArea*>(field)) area->GetSelection(&edit.start, &edit.end, nullptr);
            }
            edits.push_back(std::move(edit));
          }
        }
        hovered_ = -1;
        body->SetInnerRML(next.body);
        if (reset) body->SetScrollTop(0);
        for (auto& edit : edits) {
          auto* field = rmlui_dynamic_cast<Rml::ElementFormControl*>(doc->GetElementById(edit.id));
          if (!field) continue;
          field->SetValue(edit.text);
          if (edit.focused) {
            field->Focus();
            if (auto* input = rmlui_dynamic_cast<Rml::ElementFormControlInput*>(field)) input->SetSelectionRange(edit.start, edit.end);
            if (auto* area = rmlui_dynamic_cast<Rml::ElementFormControlTextArea*>(field)) area->SetSelectionRange(edit.start, edit.end);
          }
        }
      }
      // A first click must not replace the target before the double click arrives.
      if (!next.selected.empty() && (rebuild || next.selected != controls_.selected)) {
        Rml::ElementList rows;
        body->GetElementsByClassName(rows, "cc-option");
        for (size_t i = 0; i < rows.size() && i < next.selected.size(); ++i)
          rows[i]->SetClass("selected", next.selected[i]);
      }
      controls_ = std::move(next);
    }
    if (static_cast<unsigned>(hovered_) < controls_.hovers.size()) controls_.hovers[hovered_]();
  }
  void ControlsWindow::OnHide() {
    if (auto* doc = FindDocument(Key())) {
      if (auto* body = doc->GetElementById("cc-body")) body->SetInnerRML("");
    }
    controls_ = {};
    dirty_ = true;
    hovered_ = -1;
  }
  std::string ControlsSheet() {
    return R"RCSS(
/* The panel carries the window frame: its body is auto-width and RmlUi can lay that out narrower than the panel. */
.cc-panel { max-width: 94vw; background-color: #PANELALPHA; border: 1dp #BORDER; border-radius: 8dp; }
body.cui-framed { background-color: transparent; border-width: 0; }
.cc-body { max-height: 76vh; overflow-y: auto; overflow-x: hidden; white-space: normal; word-break: break-word; }
.cc-label { margin: 3dp 0 7dp; white-space: pre-wrap; }
.cc-prompt .cui-title, .cc-prompt .cc-body { text-align:center; }
.cc-prompt .cui-title-text { margin:0 28dp; }
.cc-prompt .cc-label { margin:10dp 14dp 16dp; line-height:21dp; white-space:normal; word-break:break-word; }
.cc-prompt .cc-row { justify-content:center; }
.cc-prompt .cc-body .cc-button { min-width:90dp; margin:0 4dp 4dp; }
.cc-row { display: flex; flex-wrap: wrap; align-items: center; margin-top: 5dp; }
/* Labels wrap (never overflow the window); a single word too long for the width breaks. */
.cc-body .cc-button { display: inline-block; box-sizing: border-box; min-width: 40dp; min-height: 32dp; height: auto;
  line-height: 20dp; padding: 6dp 10dp; margin: 0 4dp 4dp 0; white-space: normal; word-break: break-word; text-align: center; }
.cc-check { display: flex; align-items: center; min-height: 28dp; padding: 3dp 6dp; margin: 0 4dp 2dp 0; border-radius: 4dp; cursor: pointer; }
.cc-check:hover { background-color: #ACCENT11; }
.cc-box { display: block; flex: 0 0 auto; width: 16dp; height: 16dp; box-sizing: border-box; margin-right: 8dp;
  border: 1.5dp #MUTED; border-radius: 4dp; background-color: #TRACK; }
.cc-check:hover .cc-box { border-color: #ACCENT; }
.cc-check.checked .cc-box { background-color: #ACCENT; border-color: #ACCENT; }
/* The tick: the two lower borders of a rotated box. */
.cc-tick { display: none; width: 4dp; height: 8dp; margin: 1dp 0 0 4.5dp; border-right: 2dp #PANEL; border-bottom: 2dp #PANEL;
  transform: rotate(45deg); }
.cc-check.checked .cc-tick { display: block; }
.cc-check-text { flex: 0 1 auto; white-space: normal; word-break: break-word; }
/* In a row a checkbox keeps its label's width, like a button; on its own line it takes the full width. */
.cc-row .cc-check { flex: 0 0 auto; }
/* RmlUi shrinks flex items with max-width: 100% to nothing; let buttons keep their label width and wrap as a row. */
.cc-row .cc-button { flex: 0 0 auto; }
/* Text beside an icon or buttons takes the remaining width and wraps there instead of pushing them to a new line. */
.cc-row .cc-label { flex: 1 1 0dp; min-width: 0; margin: 0 6dp 4dp 6dp; }
.cc-disabled { opacity: 0.48; pointer-events: none; }
/* A footer: secondary actions first, the expected one last on the right, filled with the accent. */
.cc-actions { display: flex; flex-direction: row; flex-wrap: wrap; align-items: center; justify-content: flex-end;
  margin-top: 10dp; padding-top: 8dp; border-top: 1dp #BORDER; }
.cc-actions-gap { flex: 1 1 0dp; }
.cc-actions .cc-button { flex: 0 0 auto; margin: 0 0 0 6dp; }
.cc-actions .cc-check { flex: 0 0 auto; margin: 0 6dp 0 0; }
.cc-actions .cc-label { flex: 1 1 0dp; min-width: 0; margin: 0 6dp 0 0; }
.cc-primary .cc-button { background-color: #ACCENT; color: #ffffff; font-weight: bold; padding-left: 18dp; padding-right: 18dp; }
.cc-primary .cc-button:hover { background-color: #ACCENTdd; }
.cc-danger .cc-button { background-color: #c0392b; color: #ffffff; font-weight: bold; }
.cc-danger .cc-button:hover { background-color: #d9534f; }
/* A main action that can't run yet looks plainly unavailable, not just faded blue. */
.cc-primary .cc-button.cc-disabled, .cc-danger .cc-button.cc-disabled { background-color: #TRACK; color: #MUTED; font-weight: normal; }
/* Crafting windows: the item being worked on, the zeny you carry, and a risk warning. */
.craft-target { display: flex; flex-direction: row; align-items: center; min-height: 44dp; padding: 6dp 8dp;
  border-radius: 6dp; background-color: #TRACK; border: 1dp #BORDER; }
.craft-target .cui-slot { flex: 0 0 auto; margin: 0 10dp 0 0; }
.craft-target-name { flex: 1 1 0dp; min-width: 0; font-weight: bold; }
.craft-target-empty { flex: 1 1 0dp; min-width: 0; text-align: center; color: #MUTED; }
.craft-zeny { display: block; margin: 4dp 2dp 8dp; text-align: right; color: #MUTED; }
.craft-zeny b { color: #f2c94c; }
.craft-warn { display: block; margin: 6dp 0; padding: 6dp 8dp; border-radius: 5dp; background-color: #c0392b33;
  border-left: 3dp #c0392b; }
.cc-icon { width: 24dp; height: 24dp; vertical-align: middle; pointer-events: none; }
.cc-image { display: block; max-width: 100%; margin: 4dp auto; }
.cc-list { max-height: 42vh; overflow-y: auto; margin: 4dp 0; }
.cc-option { padding: 7dp 9dp; margin-bottom: 2dp; border-radius: 4dp; background-color: #ACCENT11; word-break: break-word; cursor: pointer; }
.cc-body .cc-button, .cui-tab { cursor: pointer; }
.cc-option:hover { background-color: #ACCENT44; }
.cc-option.selected, .cc-option:active { background-color: #ACCENT77; }
/* A text field reads as one: a sunken box with a border, the accent when it has the focus. */
.cc-body .cc-field { display: block; width: 100%; box-sizing: border-box; height: 32dp; padding: 6dp 8dp; margin-bottom: 6dp;
  background-color: #TRACK; border: 1dp #BORDER; border-radius: 5dp; color: #TEXT; cursor: text; }
.cc-body .cc-field:hover { border-color: #MUTED; }
.cc-body .cc-field:focus { border-color: #ACCENT; }
.cc-track { height: 6dp; margin-bottom: 7dp; background-color: #ACCENT33; }
.cc-native { display: block; max-width: 100%; margin: 2dp auto 6dp; }
.cc-fill { height: 100%; background-color: #ACCENT; }
)RCSS";
  }
}
