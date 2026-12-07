#include "Symbols.h"

#include <windows.h>

#include <dbghelp.h>
#include <psapi.h>

#include <unordered_map>
#include <vector>

namespace perf {
  namespace {
    struct Module {
      std::uint32_t begin, end;
      std::string name;  // file name without extension; empty for the exe
      bool symbols;      // DbgHelp has names for it
      bool exact;        // from a PDB: every function, not only the exported ones
    };

    HANDLE g_process;  // this process, under a handle of DbgHelp's own
    std::vector<Module> g_modules;
    std::unordered_map<std::uint32_t, std::uint32_t> g_addresses;
    std::unordered_map<std::string, std::uint32_t> g_ids;
    std::vector<const std::string*> g_names;

    bool Start() {
      if (g_process != nullptr) {
        return true;
      }
      if (!DuplicateHandle(GetCurrentProcess(), GetCurrentProcess(), GetCurrentProcess(), &g_process, 0, FALSE, DUPLICATE_SAME_ACCESS)) {
        return false;
      }
      // The PDBs are installed next to the exe and in plugins\; nothing is fetched from a symbol server.
      std::wstring path(MAX_PATH, L'\0');
      path.resize(GetModuleFileNameW(nullptr, path.data(), static_cast<DWORD>(path.size())));
      path.resize(path.find_last_of(L"\\/") + 1);
      path = path + L";" + path + L"plugins";
      SymSetOptions((SymGetOptions() | SYMOPT_UNDNAME | SYMOPT_FAIL_CRITICAL_ERRORS | SYMOPT_NO_PROMPTS) & ~SYMOPT_DEFERRED_LOADS);
      return SymInitializeW(g_process, path.c_str(), FALSE) != FALSE;
    }

    const Module* FindModule(std::uint32_t address) {
      for (const Module& module : g_modules) {
        if (address >= module.begin && address < module.end) {
          return &module;
        }
      }
      HMODULE handle = nullptr;
      MODULEINFO info;
      if (!GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                              reinterpret_cast<LPCWSTR>(static_cast<std::uintptr_t>(address)), &handle) ||
          !GetModuleInformation(GetCurrentProcess(), handle, &info, sizeof(info))) {
        return nullptr;
      }
      wchar_t path[MAX_PATH];
      const DWORD length = GetModuleFileNameW(handle, path, MAX_PATH);
      if (length == 0 || length >= MAX_PATH) {
        return nullptr;
      }
      Module module = {};
      module.begin = static_cast<std::uint32_t>(reinterpret_cast<std::uintptr_t>(info.lpBaseOfDll));
      module.end = module.begin + info.SizeOfImage;
      if (handle != GetModuleHandleW(nullptr)) {
        const wchar_t* file = path + length;
        while (file > path && file[-1] != L'\\' && file[-1] != L'/') {
          --file;
        }
        const wchar_t* dot = path + length;
        while (dot > file && *dot != L'.') {
          --dot;
        }
        char name[MAX_PATH];
        const int bytes = WideCharToMultiByte(CP_UTF8, 0, file, static_cast<int>((dot > file ? dot : path + length) - file), name, sizeof(name), nullptr, nullptr);
        module.name.assign(name, bytes);
      }
      SymLoadModuleExW(g_process, nullptr, path, nullptr, module.begin, info.SizeOfImage, nullptr, 0);
      IMAGEHLP_MODULEW64 loaded = {};
      loaded.SizeOfStruct = sizeof(loaded);
      if (SymGetModuleInfoW64(g_process, module.begin, &loaded)) {
        module.exact = loaded.SymType == SymPdb || loaded.SymType == SymDia;
        module.symbols = module.exact || loaded.SymType == SymExport;
      }
      g_modules.push_back(std::move(module));
      return &g_modules.back();
    }

    std::string Describe(std::uint32_t address) {
      if (!Start()) {
        return "[no symbols]";
      }
      const Module* module = FindModule(address);
      if (module == nullptr) {
        return "[unknown]";
      }
      if (module->symbols) {
        alignas(SYMBOL_INFO) char buffer[sizeof(SYMBOL_INFO) + 512];
        SYMBOL_INFO* symbol = reinterpret_cast<SYMBOL_INFO*>(buffer);
        symbol->SizeOfStruct = sizeof(SYMBOL_INFO);
        symbol->MaxNameLen = 512;
        DWORD64 offset = 0;
        // A PDB gives each function's size: past it, the address is in code the PDB does not name. An export table
        // names few functions and no sizes: only an address right at the export is that function.
        if (SymFromAddr(g_process, address, &offset, symbol) &&
            (module->exact ? symbol->Size == 0 || offset < symbol->Size : offset < 0x40)) {
          return module->name.empty() ? std::string(symbol->Name) : module->name + "!" + symbol->Name;
        }
      }
      return module->name.empty() ? "[exe]" : module->name + "![unnamed]";
    }
  }

  std::mutex& SymbolsMutex() {
    static std::mutex mutex;
    return mutex;
  }

  std::uint32_t Intern(const std::string& name) {
    const auto [entry, added] = g_ids.try_emplace(name, static_cast<std::uint32_t>(g_names.size()));
    if (added) {
      g_names.push_back(&entry->first);
    }
    return entry->second;
  }

  std::uint32_t Resolve(std::uint32_t address) {
    const auto known = g_addresses.find(address);
    if (known != g_addresses.end()) {
      return known->second;
    }
    const std::uint32_t id = Intern(Describe(address));
    g_addresses.emplace(address, id);
    return id;
  }

  const std::string& SymbolName(std::uint32_t id) {
    return *g_names[id];
  }
}
