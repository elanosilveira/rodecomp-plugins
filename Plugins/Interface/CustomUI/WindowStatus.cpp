// Status (WID_STATUSWND): the six stats with their bonus and next-point cost, the derived values, status points and
// guild, as UIStatusWnd::Paint reads them from g_session. "+" sends the game window the UM_COMMAND of its own stat
// button (UIStatusWnd::SendMsg -> RequestStatusPointUp), and the close button its ID_CLOSE.
#include "CustomUI.h"

#include "Client/Session/Session.h"
#include "Contents/Guild/GuildInfo.h"
#include "UI/Window/UIEnums.h"
#include "UI/Window/UIWindow.h"
#include "UI/Window/UIWindowMgr.h"
#include "UI/Window/WindowId.h"

#include <string>
#include <vector>

namespace {
  struct Stat {
    std::string name;
    int value = 0, bonus = 0, cost = 0, command = 0;

  };

  class Status final : public cui::Window {
  public:
    const char* Key() const override { return "status"; }
    int Id() const override { return WID_STATUSWND; }

    const char* Markup() const override {
      return R"RML(
<handle class="cui-title" move_target="#document"><span class="cui-title-text">Status</span>
  <div class="cui-title-buttons"><span class="cui-icon-button" data-event-click="command(201)">&#215;</span></div></handle>
<div class="cui-content cui-columns" style="flex-wrap: nowrap;">
  <div class="cui-column cui-attributes" style="width: 172dp; margin: 0; padding: 0 10dp 0 0; border-bottom: 0dp;">
    <div class="cui-row" data-for="s : stats" style="height: 22dp; line-height: 22dp; white-space: nowrap;"><span class="cui-stat-name">{{s.name}}</span><span
      class="cui-stat-value" style="width: 42dp; margin-right: 3dp;">{{s.value}}</span><span class="cui-muted"
      style="display: inline-block; width: 30dp; font-size: 12dp;">{{s.bonus != 0 ? (s.bonus > 0 ? '+' : '') + s.bonus : ''}}</span><span
      class="cui-icon-button" style="width: 20dp; height: 20dp; line-height: 20dp; margin: 1dp 4dp 0 0;" data-class-disabled="points < s.cost"
      data-event-click="command(s.command)">+</span><span class="cui-muted" style="font-size: 12dp;">{{s.cost}}</span></div>
    <div class="cui-row" style="height: 26dp; line-height: 26dp; margin-top: 4dp;"><span class="cui-muted">Status points</span><span
      style="margin-left: 8dp; font-weight: bold; font-size: 16dp;">{{points}}</span></div>
  </div>
  <div class="cui-column" style="width: 134dp; white-space: nowrap;">
    <div class="cui-row"><span class="cui-muted">Atk</span><span class="cui-right">{{atk}}</span></div>
    <div class="cui-row"><span class="cui-muted">Matk</span><span class="cui-right">{{matk}}</span></div>
    <div class="cui-row"><span class="cui-muted">Hit</span><span class="cui-right">{{hit}}</span></div>
    <div class="cui-row"><span class="cui-muted">Critical</span><span class="cui-right">{{critical}}</span></div>
  </div>
  <div class="cui-column" style="width: 134dp; margin-left: 10dp; white-space: nowrap;">
    <div class="cui-row"><span class="cui-muted">Def</span><span class="cui-right">{{def}}</span></div>
    <div class="cui-row"><span class="cui-muted">Mdef</span><span class="cui-right">{{mdef}}</span></div>
    <div class="cui-row"><span class="cui-muted">Flee</span><span class="cui-right">{{flee}}</span></div>
    <div class="cui-row"><span class="cui-muted">Aspd</span><span class="cui-right">{{aspd}}</span></div>
    <div class="cui-row"><span class="cui-muted">Guild</span><span class="cui-right">{{guild}}</span></div>
  </div>
</div>
)RML";
    }

    void Bind(Rml::DataModelConstructor& c) override {
      if (auto s = c.RegisterStruct<Stat>()) {
        s.RegisterMember("name", &Stat::name);
        s.RegisterMember("value", &Stat::value);
        s.RegisterMember("bonus", &Stat::bonus);
        s.RegisterMember("cost", &Stat::cost);
        s.RegisterMember("command", &Stat::command);
      }
      c.RegisterArray<std::vector<Stat>>();
      c.Bind("stats", &m_stats);
      c.Bind("atk", &m_atk);
      c.Bind("matk", &m_matk);
      c.Bind("hit", &m_hit);
      c.Bind("critical", &m_critical);
      c.Bind("def", &m_def);
      c.Bind("mdef", &m_mdef);
      c.Bind("flee", &m_flee);
      c.Bind("aspd", &m_aspd);
      c.Bind("points", &m_points);
      c.Bind("guild", &m_guild);
      c.BindEventCallback("command", [](Rml::DataModelHandle, Rml::Event&, const Rml::VariantList& arguments) {
        if (arguments.empty()) return;
        cui::Defer([command = arguments[0].Get<int>()] {
          if (UIWindow* window = cui::Lookup(WID_STATUSWND)) {
            window->SendMsg(nullptr, UM_COMMAND, command, 0, 0, 0);
          }
        });
      });
    }

    void Update(Rml::DataModelHandle h) override {
      static const char* const kNames[6] = {"Str", "Agi", "Vit", "Int", "Dex", "Luk"};
      static const int kCommands[6] = {ID_STR, ID_AGI, ID_VIT, ID_INT, ID_DEX, ID_LUK};
      const int bonuses[6] = {g_session.strengthBonus, g_session.agilityBonus, g_session.vitalityBonus,
                              g_session.intelligenceBonus, g_session.dexterityBonus, g_session.luckBonus};
      bool changed = false;
      for (int i = 0; i < 6; ++i) {
        Stat& stat = m_stats[i];
        if (stat.value != g_session.m_standardStats[i] || stat.bonus != bonuses[i] ||
            stat.cost != g_session.m_statusPointCost[i] || !stat.command) {
          stat = {kNames[i], g_session.m_standardStats[i], bonuses[i], g_session.m_statusPointCost[i], kCommands[i]};
          changed = true;
        }
      }
      if (changed) h.DirtyVariable("stats");
      Set(h, "atk", m_atk, std::to_string(g_session.m_atk1) + " + " + std::to_string(g_session.m_atk2));
      Set(h, "matk", m_matk, std::to_string(g_session.m_matk2) + " + " + std::to_string(g_session.m_matk1));
      Set(h, "hit", m_hit, g_session.m_hit);
      Set(h, "critical", m_critical, g_session.m_critical);
      Set(h, "def", m_def, std::to_string(g_session.m_def1) + " + " + std::to_string(g_session.m_def2));
      Set(h, "mdef", m_mdef, std::to_string(g_session.m_mdef1) + " + " + std::to_string(g_session.m_mdef2));
      Set(h, "flee", m_flee, std::to_string(g_session.m_flee1) + " + " + std::to_string(g_session.m_flee2));
      Set(h, "aspd", m_aspd, (2000 - g_session.m_aspd) / 10);
      Set(h, "points", m_points, g_session.m_statusPoint);
      Set(h, "guild", m_guild, cui::ToUtf8(g_guildInfo.guildName.c_str()));
    }

  private:
    template <class T>
    static void Set(Rml::DataModelHandle h, const char* name, T& field, const T& value) {
      if (!(field == value)) {
        field = value;
        h.DirtyVariable(name);
      }
    }

    std::vector<Stat> m_stats{6};
    std::string m_atk, m_matk, m_def, m_mdef, m_flee, m_guild;
    int m_hit = 0, m_critical = 0, m_aspd = 0, m_points = 0;
  };
}

std::unique_ptr<cui::Window> cui::MakeStatus() {
  return std::make_unique<Status>();
}
