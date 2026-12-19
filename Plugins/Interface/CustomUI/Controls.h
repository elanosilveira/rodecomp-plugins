#pragma once
#include "CustomUI.h"

namespace cui {
  // Build inside a ControlsWindow subclass. Labels, titles and captions are UTF-8 plain text;
  // Rich takes escaped RML. All actions run deferred, with the live window resolved again.
  using Action = std::function<void(UIWindow&)>;
  Action Command(int command, int value = 0);
  Action Message(int message, int a = 0, int b = 0, int c = 0, int d = 0);
  Action Close(int id);
  // A left click on one of the game window's controls (press then release at its centre, as ProcessMouse delivers
  // them): runs the control's own handler (CUIButton onClick, CUICheckBox onCheck, CUIRadioButton onSelect...).
  void Click(UIWindow& control);
  enum class FieldType { Text, Number, Password, Multiline };
  class Controls {
  public:
    void Label(const std::string& text);
    void Rich(const std::string& rml);
    void Image(const std::string& src, const std::string& caption = {});
    void Button(const std::string& text, Action action, bool enabled = true, const std::string& icon = {});
    void Check(const std::string& text, bool checked, Action toggle, bool enabled = true);
    void Tab(const std::string& text, bool selected, Action select);
    void BeginRow();
    void EndRow();
    void BeginList();
    void Row(const std::string& text, bool selected, Action select, Action activate = {}, const std::string& icon = {});
    void EndList();
    void Field(const std::string& key, const std::string& label, const std::string& initial, int maxLength,
               FieldType type = FieldType::Text, Action submit = {});
    void Item(const ITEM_INFO& item, Action activate = {}, int dragSource = 0, int slot = -1, Action describe = {}, Action drag = {});
    void Progress(const std::string& label, int current, int maximum);
    void Confirm(const std::string& rml, Action accept, Action cancel, const std::string& yes = "OK", const std::string& no = "Cancel");
    // A window's footer: options (checkboxes) on the left, Gap(), then the buttons with the one expected action last
    // and emphasised (Hick's law: one obvious next step). Without Gap() everything sits on the right.
    void BeginActions();
    void Gap();
    void Primary(const std::string& text, Action action, bool enabled = true, const std::string& icon = {});
    void Danger(const std::string& text, Action action, bool enabled = true, const std::string& icon = {});
    void EndActions();
    // The game window's own drawing, inside the document, with the mouse routed to its controls (scroll bars, lists,
    // sprites, edit boxes) as the game's ProcessMouse does. `top` crops the game's title bar (the document has one).
    void Native(UIWindow& window, int top = 17);
    // Only a picture or scene the game draws inside its window (window coordinates), e.g. a captcha image or a sprite.
    void NativeArea(UIWindow& window, int x, int y, int width, int height);
    // A button per visible native child with one of these command IDs, sending UM_COMMAND as that button does.
    void NativeButtons(UIWindow& window, const std::vector<std::pair<int, std::string>>& labels);
    // Custom markup for a window's own layout (cards, grids). Escape game text with EncodeRml after ToUtf8.
    void Raw(const std::string& rml) { body += rml; }
    // An event attribute running `action` deferred, e.g. On("click", act) -> " data-event-click='ccAction(3)'".
    std::string On(const char* event, Action action);
  private:
    friend class ControlsWindow;
    int Add(Action action);
    std::string body;
    std::vector<Action> actions;
    std::vector<bool> selected;
    std::vector<std::function<void()>> hovers;
  };

  class ControlsWindow : public Window {
  public:
    // close: the title bar's close button (none when empty).
    ControlsWindow(int id, const char* key, const char* title, int width = 360, Action close = {});
    const char* Key() const override { return key_; }
    const char* BodyClass() const override { return "cui-framed"; }
    int Id() const override { return id_; }
    const char* Markup() const override;
    void Bind(Rml::DataModelConstructor& model) override;
    void Update(Rml::DataModelHandle model) override;
    void OnHide() override;
    // Build on first show, native replacement, Stamp change or Refresh(). Include all dynamic data in Stamp.
    virtual void Build(Controls& controls, UIWindow& window) = 0;
    virtual std::uint64_t Stamp(UIWindow& window) const { return 0; }
    std::string Value(const std::string& key) const; // UTF-8 field value, read from an action
    void Refresh() { dirty_ = true; }
  private:
    int id_;
    const char* key_;
    std::string markup_;
    Action close_;
    Controls controls_;
    std::uint64_t stamp_ = 0;
    unsigned uid_ = 0;
    int hovered_ = -1;
    bool dirty_ = true;
  };
  std::string ControlsSheet();
}
