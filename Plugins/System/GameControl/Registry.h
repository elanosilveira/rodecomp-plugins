#pragma once
#include "Control.h"
#include "ExtensionApi.h"
#include <vector>

namespace gamecontrol {
  struct Binding { std::string id; const PanelControl* control; std::wstring page; };
  struct Provider {
    std::string plugin;
    PanelSettings settings = nullptr;
    std::string category;
    const ExtensionPanel* panel = nullptr;
    const char* version = nullptr;
    const ExtensionV2* api = nullptr;
    std::vector<Binding> bindings;
  };
  std::vector<Binding> Bind(const Provider& provider);
  const std::vector<Provider>& Providers();
  std::string SaveProvider(const Provider& provider);
  Json PageRecords(Json records, const Json& args);
}
