#pragma once

#include "Contents/Items/JobCodeForItem.h"
#include "Script/LuaScript.h"

#include <algorithm>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

// Import the exe's getter; instantiating the inline template would use a DLL-local singleton.
template <>
CJobCodeForItem* Singleton<CJobCodeForItem>::GetInstance();

namespace shop {
  inline std::vector<std::string> jobNames;
  inline std::vector<JobId> jobIds;
  inline std::unordered_map<unsigned, int> equipJobs;

  inline void initializeJobs(const RoHostApi* host, const char* plugin) {
    if (!jobNames.empty()) return;
    const auto* jobs = CJobCodeForItem::GetInstance();
    if (!jobs || jobs->m_jobGroups.empty() || !g_session.m_hotkeyScript) {
      host->Log("%s: client equipment job data unavailable", plugin);
      return;
    }

    // Equipment groups overlap. Keep one choice per playable ID, in native ID order.
    for (const auto& group : jobs->m_jobGroups) {
      jobIds.insert(jobIds.end(), group.second.begin(), group.second.end());
    }
    std::sort(jobIds.begin(), jobIds.end());
    jobIds.erase(std::unique(jobIds.begin(), jobIds.end()), jobIds.end());
    jobNames.reserve(jobIds.size());
    const auto transcendent = jobs->m_jobGroups.find(17); // Third jobs reached through rebirth.
    for (JobId id : jobIds) {
      const char* name = g_session.GetJobName(id, -1);
      // InitJobNameTable fills missing translations with the monster name Poring.
      if (!name || !*name || std::string_view(name) == "Poring") continue;
      std::string label(name);
      if (transcendent != jobs->m_jobGroups.end() && transcendent->second.count(id)) {
        label += " (T)";
      }
      if (std::find(jobNames.begin(), jobNames.end(), label) != jobNames.end()) {
        label += " (" + std::to_string(id) + ")";
      }
      jobIds[jobNames.size()] = id;
      jobNames.push_back(std::move(label));
    }
    jobIds.resize(jobNames.size());
    if (jobNames.empty()) host->Log("%s: client job names unavailable", plugin);
  }

  inline int equipJob(unsigned itemId) {
    if (!itemId || !g_session.m_hotkeyScript) return 0;
    auto [entry, inserted] = equipJobs.try_emplace(itemId, 0);
    if (inserted) {
      int code = 0;
      if (g_session.m_hotkeyScript->Call("GetEquipJob", "d>d", static_cast<int>(itemId), &code)) {
        entry->second = code;
      }
    }
    return entry->second;
  }


  inline bool jobMatches(unsigned itemId, int choice) {
    if (!choice) return true;
    if (choice < 0 || static_cast<unsigned>(choice) > jobIds.size()) return false;
    const int code = equipJob(itemId);
    if (code <= 0) return false;
    auto* jobs = CJobCodeForItem::GetInstance();
    return jobs && jobs->IsJobAllowed(jobIds[choice - 1], code);
  }
}
