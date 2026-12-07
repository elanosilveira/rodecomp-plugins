// Names for code addresses, from the PDBs next to the exe and the plugins (DbgHelp). DbgHelp serves one caller at
// a time: hold SymbolsMutex() around every other function here. Nothing is loaded before the first Resolve.
#ifndef RAGEXE_PLUGIN_PERFMONITOR_SYMBOLS_H
#define RAGEXE_PLUGIN_PERFMONITOR_SYMBOLS_H

#include <cstdint>
#include <mutex>
#include <string>

namespace perf {
  std::mutex& SymbolsMutex();
  // The function `address` is in, as an id: every address of one function gives the same id. A function of the exe
  // is its plain name ("CGameMode::Update"), another module's is "module!function", and code of a module without a
  // known function is "module![unnamed]".
  std::uint32_t Resolve(std::uint32_t address);
  std::uint32_t Intern(const std::string& name);
  const std::string& SymbolName(std::uint32_t id);
}

#endif
