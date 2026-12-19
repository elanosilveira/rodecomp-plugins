// Basic Info (WID_BASICINFOWND): name, job, levels, HP/SP/AP gauges, base and job experience, weight and zeny, and the
// game's window buttons. Values come from g_session as UIBasicInfoWnd::DrawExpanded/DrawCollapsed read them; a button
// sends the game window the UM_COMMAND its own button sends (UIBasicInfoWnd::SendMsg), so every check the game makes
// (merchant, chat room, equip tab) still applies.
#include "CustomUI.h"

#include "Client/Session/Session.h"
#include "UI/Status/UIBasicInfoWnd.h"
#include "UI/Window/UIEnums.h"
#include "UI/Window/UIWindowMgr.h"
#include "UI/Window/WindowId.h"

#include <cstdint>
#include <cstdio>
#include <string>

namespace {
  constexpr int kTraitAp = 232, kTraitMaxAp = 233;  // CSession::GetTraitStat, as UIBasicInfoWnd::DrawCollapsed

  std::string Percent(std::int64_t current, std::int64_t maximum) {
    if (maximum <= 0) {
      return "MAX";
    }
    char text[32];
    std::snprintf(text, sizeof(text), "%.1f%%", static_cast<double>(current) * 100.0 / static_cast<double>(maximum));
    return text;
  }

  float Ratio(std::int64_t current, std::int64_t maximum) {
    if (maximum <= 0) {
      return 100.0f;
    }
    const double r = static_cast<double>(current) * 100.0 / static_cast<double>(maximum);
    return static_cast<float>(r < 0 ? 0 : r > 100 ? 100 : r);
  }

  struct Model {
    std::string name, job;
    int baseLevel = 0, jobLevel = 0;
    int hp = 0, maxHp = 0, sp = 0, maxSp = 0, ap = 0, maxAp = 0;
    float hpRatio = 0, spRatio = 0, apRatio = 0, baseRatio = 0, jobRatio = 0;
    bool hpLow = false, spLow = false, hasAp = false, overweight = false;
    std::string basePercent, jobPercent, weight, zeny;
    bool expanded = true, quickAccess = true;
  };

  class BasicInfo final : public cui::Window {
  public:
    const char* Key() const override { return "basicinfo"; }
    int Id() const override { return WID_BASICINFOWND; }

    const char* Markup() const override {
      return R"RML(
<handle class="cui-title" move_target="#document"><span class="cui-title-text">{{name}}</span>
  <div class="cui-title-buttons"><span class="cui-icon-button" data-event-click="toggle">{{expanded ? '-' : '+'}}</span></div></handle>
<div class="cui-content">
  <div class="cui-row"><span class="cui-muted">{{job}}</span><span class="cui-right">Lv. {{baseLevel}} / {{jobLevel}}</span></div>
  <div class="cui-gauge hp" data-class-low="hpLow"><div class="cui-gauge-fill" data-style-width="hpRatio + '%'"></div>
    <span class="cui-gauge-label">HP</span><span class="cui-gauge-text">{{hp}} / {{maxHp}}</span></div>
  <div class="cui-gauge sp" data-class-low="spLow"><div class="cui-gauge-fill" data-style-width="spRatio + '%'"></div>
    <span class="cui-gauge-label">SP</span><span class="cui-gauge-text">{{sp}} / {{maxSp}}</span></div>
  <div class="cui-gauge ap" data-if="hasAp"><div class="cui-gauge-fill" data-style-width="apRatio + '%'"></div>
    <span class="cui-gauge-label">AP</span><span class="cui-gauge-text">{{ap}} / {{maxAp}}</span></div>
  <div data-if="expanded">
    <div class="cui-row"><span class="cui-muted">Base Lv. {{baseLevel}}</span><span class="cui-right">{{basePercent}}</span></div>
    <div class="cui-gauge thin base"><div class="cui-gauge-fill" data-style-width="baseRatio + '%'"></div></div>
    <div class="cui-row"><span class="cui-muted">Job Lv. {{jobLevel}}</span><span class="cui-right">{{jobPercent}}</span></div>
    <div class="cui-gauge thin job"><div class="cui-gauge-fill" data-style-width="jobRatio + '%'"></div></div>
    <div class="cui-row"><span data-class-cui-warn="overweight">Weight {{weight}}</span><span class="cui-right">{{zeny}} z</span></div>
    <div class="cui-buttons" data-if="quickAccess">
      <span class="cui-button" data-event-click="command(192)">Status</span><span class="cui-button" data-event-click="command(194)">Items</span><span
       class="cui-button" data-event-click="command(195)">Equip</span><span class="cui-button" data-event-click="command(196)">Skills</span><span
       class="cui-button" data-event-click="command(219)">Map</span><span class="cui-button" data-event-click="command(373)">Guild</span><span
       class="cui-button" data-event-click="command(361)">Quests</span><span class="cui-button" data-event-click="command(199)">Friends</span><span
       class="cui-button" data-event-click="command(193)">Options</span>
    </div>
  </div>
</div>
)RML";
    }

    void Bind(Rml::DataModelConstructor& c) override {
      c.Bind("name", &m.name);
      c.Bind("job", &m.job);
      c.Bind("baseLevel", &m.baseLevel);
      c.Bind("jobLevel", &m.jobLevel);
      c.Bind("hp", &m.hp);
      c.Bind("maxHp", &m.maxHp);
      c.Bind("sp", &m.sp);
      c.Bind("maxSp", &m.maxSp);
      c.Bind("ap", &m.ap);
      c.Bind("maxAp", &m.maxAp);
      c.Bind("hpRatio", &m.hpRatio);
      c.Bind("spRatio", &m.spRatio);
      c.Bind("apRatio", &m.apRatio);
      c.Bind("baseRatio", &m.baseRatio);
      c.Bind("jobRatio", &m.jobRatio);
      c.Bind("hpLow", &m.hpLow);
      c.Bind("spLow", &m.spLow);
      c.Bind("hasAp", &m.hasAp);
      c.Bind("overweight", &m.overweight);
      c.Bind("basePercent", &m.basePercent);
      c.Bind("jobPercent", &m.jobPercent);
      c.Bind("weight", &m.weight);
      c.Bind("zeny", &m.zeny);
      c.Bind("expanded", &m.expanded);
      c.Bind("quickAccess", &m.quickAccess);
      c.BindEventCallback("toggle", [this](Rml::DataModelHandle handle, Rml::Event&, const Rml::VariantList&) {
        m.expanded = !m.expanded;
        handle.DirtyVariable("expanded");
      });
      c.BindEventCallback("command", [](Rml::DataModelHandle, Rml::Event&, const Rml::VariantList& arguments) {
        if (arguments.empty()) return;
        cui::Defer([command = arguments[0].Get<int>()] {
          if (g_windowMgr.basicInfoWnd) g_windowMgr.basicInfoWnd->SendMsg(nullptr, UM_COMMAND, command, 0, 0, 0);
        });
      });
    }

    void Update(Rml::DataModelHandle h) override {
      Set(h, "quickAccess", m.quickAccess, !cui::Replaces(WID_MENUICONWND) || !cui::Lookup(WID_MENUICONWND));
      const int job = g_session.GetDisplayJob();
      Set(h, "name", m.name, cui::ToUtf8(g_session.DecodePlayerName()));
      Set(h, "job", m.job, cui::ToUtf8(g_session.GetJobName(job, -1)));
      Set(h, "baseLevel", m.baseLevel, g_session.m_level);
      Set(h, "jobLevel", m.jobLevel, g_session.m_jobLevel);
      Set(h, "hp", m.hp, g_session.hp);
      Set(h, "maxHp", m.maxHp, g_session.maxHp);
      Set(h, "sp", m.sp, g_session.m_sp);
      Set(h, "maxSp", m.maxSp, g_session.m_maxSp);
      Set(h, "hpRatio", m.hpRatio, Ratio(g_session.hp, g_session.maxHp));
      Set(h, "spRatio", m.spRatio, Ratio(g_session.m_sp, g_session.m_maxSp));
      Set(h, "hpLow", m.hpLow, g_session.maxHp > 0 && g_session.hp * 4 < g_session.maxHp);
      Set(h, "spLow", m.spLow, g_session.m_maxSp > 0 && g_session.m_sp * 4 < g_session.m_maxSp);
      const bool fourth = g_session.IsTreeGroupThree(job);
      Set(h, "hasAp", m.hasAp, fourth);
      if (fourth) {
        const int ap = g_session.GetTraitStat(kTraitAp), maxAp = g_session.GetTraitStat(kTraitMaxAp);
        Set(h, "ap", m.ap, ap);
        Set(h, "maxAp", m.maxAp, maxAp);
        Set(h, "apRatio", m.apRatio, Ratio(ap, maxAp));
      }
      const bool baseMax = g_session.GetMaxBaseLevel(job) == g_session.m_level;
      const bool jobMax = g_session.GetMaxJobLevel(job) == g_session.m_jobLevel;
      Set(h, "baseRatio", m.baseRatio, baseMax ? 100.0f : Ratio(g_session.m_exp, g_session.m_nextExp));
      Set(h, "jobRatio", m.jobRatio, jobMax ? 100.0f : Ratio(g_session.m_jobExp, g_session.m_nextJobExp));
      Set(h, "basePercent", m.basePercent, baseMax ? std::string("MAX") : Percent(g_session.m_exp, g_session.m_nextExp));
      Set(h, "jobPercent", m.jobPercent, jobMax ? std::string("MAX") : Percent(g_session.m_jobExp, g_session.m_nextJobExp));
      Set(h, "weight", m.weight, std::to_string(g_session.m_weight) + " / " + std::to_string(g_session.m_maxWeight));
      const int capacity = g_session.m_maxWeight < 1 ? 1 : g_session.m_maxWeight;
      Set(h, "overweight", m.overweight, g_session.m_weight * 100 / capacity >= g_session.m_overweightThresholdPercent);
      Set(h, "zeny", m.zeny, cui::Grouped(g_session.m_zeny));
    }

  private:
    template <class T>
    static void Set(Rml::DataModelHandle h, const char* name, T& field, const T& value) {
      if (!(field == value)) {
        field = value;
        h.DirtyVariable(name);
      }
    }

    Model m;
  };
}

std::unique_ptr<cui::Window> cui::MakeBasicInfo() {
  return std::make_unique<BasicInfo>();
}
