// Off-game-thread tools: plugin settings and switches (the files RoPluginHost reads at start and the plugin manager
// edits), the instance registry, and relaunching or adding clients. Nothing here touches game state; what needs the
// game (a clean quit, a state snapshot) goes through Call() to the game thread.
#include "Control.h"
#include "RoPlugin.h"

#include "../../Host/tomlplusplus/toml.hpp"

#include <windows.h>

#include <cmath>
#include <format>
#include <fstream>
#include <map>
#include <set>
#include <stdexcept>
#include <string>
#include <vector>

namespace gamecontrol {
namespace {
  using std::runtime_error;
  using std::invalid_argument;

  std::wstring g_exe;          // full path of the running exe
  std::wstring g_commandLine;  // GetCommandLineW at start
  std::wstring g_cwd;          // working directory at start
  std::wstring g_directory;    // client folder, with trailing backslash
  std::string g_started;       // ISO local start time
  SRWLOCK g_fileLock = SRWLOCK_INIT;  // one writer per file kind inside this process

  // ---- text ----------------------------------------------------------------------------------------------------
  std::wstring Wide(std::string_view text) {
    if (text.empty()) return {};
    std::wstring result(MultiByteToWideChar(CP_UTF8, 0, text.data(), static_cast<int>(text.size()), nullptr, 0), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, text.data(), static_cast<int>(text.size()), result.data(), static_cast<int>(result.size()));
    return result;
  }

  std::string Narrow(std::wstring_view text) {
    if (text.empty()) return {};
    std::string result(WideCharToMultiByte(CP_UTF8, 0, text.data(), static_cast<int>(text.size()), nullptr, 0, nullptr, nullptr), '\0');
    WideCharToMultiByte(CP_UTF8, 0, text.data(), static_cast<int>(text.size()), result.data(), static_cast<int>(result.size()), nullptr, nullptr);
    return result;
  }

  std::string Lower(std::string text) {
    for (char& c : text) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return text;
  }

  // ---- files -----------------------------------------------------------------------------------------------------
  bool ReadText(const std::wstring& path, std::string& text) {
    std::ifstream input(path, std::ios::binary);
    if (!input) return false;
    text.assign(std::istreambuf_iterator<char>(input), std::istreambuf_iterator<char>());
    return !input.bad();
  }

  // Write to a temporary file next to `path`, then replace it in one step: a reader (host, plugin manager) sees the
  // old or the new file, never a part of one.
  void ReplaceText(const std::wstring& path, std::string_view text) {
    const std::wstring temporary = path + L"." + std::to_wstring(GetCurrentProcessId()) + L".tmp";
    const HANDLE file = CreateFileW(temporary.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (file == INVALID_HANDLE_VALUE) throw runtime_error("Could not write " + Narrow(temporary) + '.');
    DWORD written = 0;
    const bool ok = WriteFile(file, text.data(), static_cast<DWORD>(text.size()), &written, nullptr) && written == text.size() &&
                    FlushFileBuffers(file);
    CloseHandle(file);
    if (!ok || !MoveFileExW(temporary.c_str(), path.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
      DeleteFileW(temporary.c_str());
      throw runtime_error("Could not replace " + Narrow(path) + '.');
    }
  }

  std::wstring PluginsPath(std::wstring_view file) {
    return g_directory + L"plugins\\" + std::wstring(file);
  }

  // ---- status.txt and manifests ----------------------------------------------------------------------------------
  struct StatusLine {
    std::string name, version, state, reason;
    std::vector<std::string> dependencies;  // name=version
  };

  std::vector<StatusLine> ReadStatus() {
    std::string text;
    if (!ReadText(PluginsPath(L"status.txt"), text)) throw runtime_error("plugins\\status.txt is missing.");
    std::vector<StatusLine> lines;
    std::size_t start = text.find('\n');  // skip the RoPluginHost header
    while (start != text.npos && start + 1 < text.size()) {
      const std::size_t end = text.find('\n', start + 1);
      const std::string line = text.substr(start + 1, (end == text.npos ? text.size() : end) - start - 1);
      start = end;
      std::vector<std::string> fields;
      for (std::size_t from = 0;;) {
        const std::size_t tab = line.find('\t', from);
        fields.push_back(line.substr(from, tab == line.npos ? line.npos : tab - from));
        if (tab == line.npos) break;
        from = tab + 1;
      }
      if (fields.size() < 3 || fields[0].empty()) continue;
      StatusLine entry{fields[0], fields[1], fields[2], fields.size() > 3 ? fields[3] : ""};
      if (fields.size() > 4) {
        for (std::size_t from = 0; from < fields[4].size();) {
          const std::size_t comma = fields[4].find(',', from);
          entry.dependencies.push_back(fields[4].substr(from, comma == fields[4].npos ? fields[4].npos : comma - from));
          from = comma == fields[4].npos ? fields[4].size() : comma + 1;
        }
      }
      lines.push_back(std::move(entry));
    }
    return lines;
  }

  toml::table Manifest(const std::string& plugin) {
    std::string text;
    const std::wstring path = PluginsPath(Wide(plugin) + L".toml");
    if (!ReadText(path, text)) throw runtime_error("plugins\\" + plugin + ".toml is missing.");
    try {
      return toml::parse(text, Narrow(path));
    } catch (const toml::parse_error& error) {
      throw runtime_error("plugins\\" + plugin + ".toml: line " + std::to_string(error.source().begin.line) + ": " +
                          std::string(error.description()));
    }
  }

  Json ToJson(const toml::node& node) {
    if (const auto* value = node.as_boolean()) return Json(value->get());
    if (const auto* value = node.as_integer()) return Json(value->get());
    if (const auto* value = node.as_floating_point()) return Json(value->get());
    if (const auto* value = node.as_string()) return Json(value->get());
    if (const auto* array = node.as_array()) {
      Json result(jsoncons::json_array_arg);
      for (const toml::node& item : *array) result.push_back(ToJson(item));
      return result;
    }
    if (const auto* table = node.as_table()) {
      Json result(jsoncons::json_object_arg);
      for (const auto& [key, value] : *table) result.insert_or_assign(std::string(key.str()), ToJson(value));
      return result;
    }
    return Json::null();
  }

  std::vector<std::string> Dependencies(const toml::table& manifest) {
    std::vector<std::string> names;
    if (const toml::table* dependencies = manifest["dependencies"].as_table()) {
      for (const auto& [key, value] : *dependencies) names.emplace_back(key.str());
    }
    return names;
  }

  // ---- disabled.txt ----------------------------------------------------------------------------------------------
  // The name on a line (before any `#`, trimmed), as the host reads it.
  std::string LineName(std::string_view line) {
    line = line.substr(0, line.find('#'));
    const auto begin = line.find_first_not_of(" \t\r\n");
    if (begin == line.npos) return {};
    const auto end = line.find_first_of(" \t\r\n", begin);
    return std::string(line.substr(begin, end == line.npos ? line.npos : end - begin));
  }

  std::set<std::string> TurnedOff(const std::string& text) {
    std::set<std::string> names;
    for (std::size_t from = 0; from < text.size();) {
      const std::size_t end = text.find('\n', from);
      if (std::string name = LineName(std::string_view(text).substr(from, end == text.npos ? text.npos : end - from)); !name.empty()) {
        names.insert(Lower(name));
      }
      from = end == text.npos ? text.size() : end + 1;
    }
    return names;
  }

  // ---- values ----------------------------------------------------------------------------------------------------
  bool IsInteger(const Json& value) {
    return value.is_int64() || value.is_uint64();
  }

  // scripts/plugin_toml.py check_value, on the caller's JSON value.
  std::string CheckValue(const toml::table& declaration, const Json& value) {
    const std::string type = declaration["type"].value_or(std::string());
    if (type == "bool") return value.is_bool() ? "" : "not a boolean";
    if (type == "int" || type == "float") {
      if (type == "int" ? !IsInteger(value) : !(IsInteger(value) || value.is_double())) return type == "int" ? "not an integer" : "not a number";
      const double number = value.as<double>();
      const auto bound = [&](const char* key) { return declaration[key].value<double>(); };
      const auto text = [&](const char* key) {
        const toml::node* node = declaration.get(key);
        return node->is_integer() ? std::to_string(node->as_integer()->get()) : std::format("{}", node->as_floating_point()->get());
      };
      if (const auto min = bound("min"); min && number < *min) return value.to_string() + " is below min " + text("min");
      if (const auto max = bound("max"); max && number > *max) return value.to_string() + " is above max " + text("max");
      return "";
    }
    if (type == "string" || type == "path" || type == "enum") {
      if (!value.is_string()) return "not a string";
      if (type == "enum") {
        const toml::array* values = declaration["values"].as_array();
        const bool found = values && std::any_of(values->begin(), values->end(), [&](const toml::node& item) {
          return item.value<std::string_view>() == value.as_string_view();
        });
        if (!found) return "\"" + std::string(value.as_string_view()) + "\" is not one of its values";
      }
      return "";
    }
    if (type != "list") return "unknown type";
    if (!value.is_array()) return "not a list";
    const bool integers = declaration["of"].value_or(std::string()) == "int";
    std::size_t index = 0;
    for (const Json& item : value.array_range()) {
      if (integers ? !IsInteger(item) : !item.is_string()) {
        return "element " + std::to_string(index) + " is not " + (integers ? "an integer" : "a string");
      }
      ++index;
    }
    return "";
  }

  // scripts/plugin_toml.py _string / _value.
  std::string TomlString(std::string_view text) {
    std::string out = "\"";
    for (const char c : text) {
      switch (c) {
      case '"': out += "\\\""; break;
      case '\\': out += "\\\\"; break;
      case '\b': out += "\\b"; break;
      case '\t': out += "\\t"; break;
      case '\n': out += "\\n"; break;
      case '\f': out += "\\f"; break;
      case '\r': out += "\\r"; break;
      default:
        if (static_cast<unsigned char>(c) < 0x20 || c == 0x7F) out += std::format("\\u{:04X}", static_cast<unsigned char>(c));
        else out += c;
      }
    }
    return out + '"';
  }

  std::string TomlValue(const Json& value) {
    if (value.is_bool()) return value.as<bool>() ? "true" : "false";
    if (value.is_int64()) return std::to_string(value.as<long long>());
    if (value.is_uint64()) return std::to_string(value.as<unsigned long long>());
    if (value.is_double()) {
      const double number = value.as<double>();
      if (std::isnan(number)) return "nan";
      if (std::isinf(number)) return number > 0 ? "inf" : "-inf";
      std::string text = std::format("{}", number);
      if (text.find_first_of(".en") == text.npos) text += ".0";
      return text;
    }
    if (value.is_string()) return TomlString(value.as_string_view());
    std::string out = "[";
    bool first = true;
    for (const Json& item : value.array_range()) {
      out += first ? "" : ", ";
      out += TomlValue(item);
      first = false;
    }
    return out + "]";
  }

  // Replace the `value = ...` line of [settings.<key>], or add one after its `default` line, leaving every other
  // byte of the file as it was.
  std::string SetValueLine(const std::string& text, const std::string& key, const std::string& line) {
    const std::string header = "[settings." + key + "]";
    std::size_t tableEnd = text.npos, defaultEnd = text.npos, valueBegin = text.npos, valueEnd = text.npos;
    bool inTable = false;
    for (std::size_t from = 0; from < text.size();) {
      std::size_t end = text.find('\n', from);
      if (end == text.npos) end = text.size();
      std::string_view row = std::string_view(text).substr(from, end - from);
      if (!row.empty() && row.back() == '\r') row.remove_suffix(1);
      const auto begin = row.find_first_not_of(" \t");
      const std::string_view trimmed = begin == row.npos ? std::string_view() : row.substr(begin);
      if (trimmed.starts_with('[')) {
        if (inTable) {
          tableEnd = from;
          break;
        }
        inTable = trimmed.substr(0, trimmed.find(']') + 1) == header;
      } else if (inTable) {
        const auto equals = trimmed.find('=');
        if (equals != trimmed.npos) {
          std::string_view name = trimmed.substr(0, equals);
          name = name.substr(0, name.find_last_not_of(" \t") + 1);
          if (name == "value") {
            valueBegin = from;
            valueEnd = from + row.size();
          } else if (name == "default") {
            defaultEnd = from + row.size();
          }
        }
      }
      from = end + 1;
    }
    if (valueBegin != text.npos) return text.substr(0, valueBegin) + line + text.substr(valueEnd);
    if (defaultEnd == text.npos) throw runtime_error("The installed manifest has no [settings." + key + "] default to place the value after.");
    const bool crlf = defaultEnd < text.size() && text[defaultEnd] == '\r';
    return text.substr(0, defaultEnd) + (crlf ? "\r\n" : "\n") + line + text.substr(defaultEnd);
  }

  const toml::table& Declaration(const toml::table& manifest, const std::string& plugin, const std::string& key) {
    const toml::table* settings = manifest["settings"].as_table();
    const toml::table* declaration = settings ? (*settings)[key].as_table() : nullptr;
    if (!declaration) throw invalid_argument(plugin + " has no setting " + key + "; check plugin_list.");
    return *declaration;
  }

  std::string ArgumentString(const Json& arguments, const char* name) {
    if (arguments.contains(name) && arguments.at(name).is_string() && !arguments.at(name).as_string_view().empty()) {
      return std::string(arguments.at(name).as_string_view());
    }
    throw invalid_argument(std::string(name) + " must be a nonempty string.");
  }

  // The status line of `plugin`, matched case-insensitively as the host does.
  const StatusLine& FindPlugin(const std::vector<StatusLine>& status, const std::string& plugin) {
    for (const StatusLine& line : status) {
      if (Lower(line.name) == Lower(plugin)) return line;
    }
    throw invalid_argument("No plugin named " + plugin + " is installed; check plugin_list.");
  }

  // ---- plugin tools ----------------------------------------------------------------------------------------------
  Json PluginList() {
    Json plugins(jsoncons::json_array_arg);
    for (const StatusLine& line : ReadStatus()) {
      Json entry(jsoncons::json_object_arg);
      entry.insert_or_assign("name", line.name);
      entry.insert_or_assign("version", line.version);
      entry.insert_or_assign("state", line.state);
      entry.insert_or_assign("reason", line.reason);
      Json resolved(jsoncons::json_array_arg);
      for (const std::string& dependency : line.dependencies) resolved.push_back(dependency);
      entry.insert_or_assign("resolved_dependencies", std::move(resolved));
      try {
        const toml::table manifest = Manifest(line.name);
        entry.insert_or_assign("category", manifest["category"].value_or(std::string()));
        entry.insert_or_assign("description", manifest["description"].value_or(std::string()));
        Json dependencies(jsoncons::json_object_arg);
        if (const toml::table* table = manifest["dependencies"].as_table()) {
          for (const auto& [key, value] : *table) dependencies.insert_or_assign(std::string(key.str()), ToJson(value));
        }
        entry.insert_or_assign("dependencies", std::move(dependencies));
        Json settings(jsoncons::json_array_arg);
        if (const toml::table* table = manifest["settings"].as_table()) {
          for (const auto& [key, node] : *table) {
            const toml::table* declaration = node.as_table();
            if (!declaration) continue;
            Json setting = ToJson(*declaration);
            setting.insert_or_assign("key", std::string(key.str()));
            const Json fallback = setting.contains("default") ? setting.at("default") : Json::null();
            const bool valid = setting.contains("value") && CheckValue(*declaration, setting.at("value")).empty();
            setting.insert_or_assign("current", valid ? setting.at("value") : fallback);
            settings.push_back(std::move(setting));
          }
        }
        entry.insert_or_assign("settings", std::move(settings));
      } catch (const std::exception& error) {
        entry.insert_or_assign("manifest_error", error.what());
      }
      plugins.push_back(std::move(entry));
    }
    return Json(jsoncons::json_object_arg, {{"plugins", std::move(plugins)}});
  }

  Json PluginSet(const Json& arguments) {
    const std::string plugin = FindPlugin(ReadStatus(), ArgumentString(arguments, "plugin")).name;
    const std::string key = ArgumentString(arguments, "key");
    if (!arguments.contains("value")) throw invalid_argument("value is required.");
    const Json& value = arguments.at("value");
    AcquireSRWLockExclusive(&g_fileLock);
    try {
      const std::wstring path = PluginsPath(Wide(plugin) + L".toml");
      std::string text;
      if (!ReadText(path, text)) throw runtime_error("plugins\\" + plugin + ".toml is missing.");
      const toml::table manifest = Manifest(plugin);
      const toml::table& declaration = Declaration(manifest, plugin, key);
      if (const std::string why = CheckValue(declaration, value); !why.empty()) throw invalid_argument("setting " + key + ": " + why);
      const Json old = declaration.get("value") ? ToJson(*declaration.get("value")) : Json::null();
      ReplaceText(path, SetValueLine(text, key, "value = " + TomlValue(value)));
      ReleaseSRWLockExclusive(&g_fileLock);
      return Json(jsoncons::json_object_arg, {{"plugin", plugin}, {"key", key}, {"old_value", old}, {"new_value", value},
                                              {"default", ToJson(*declaration.get("default"))}, {"restart_required", true}});
    } catch (...) {
      ReleaseSRWLockExclusive(&g_fileLock);
      throw;
    }
  }

  Json PluginSwitch(const Json& arguments, bool enable) {
    const std::vector<StatusLine> status = ReadStatus();
    const std::string plugin = FindPlugin(status, ArgumentString(arguments, "plugin")).name;
    // The dependency graph from the installed manifests.
    std::map<std::string, std::vector<std::string>> dependencies;  // lower name -> lower dependencies
    std::map<std::string, std::string> names;                       // lower -> display
    for (const StatusLine& line : status) {
      names[Lower(line.name)] = line.name;
      try {
        for (const std::string& dependency : Dependencies(Manifest(line.name))) dependencies[Lower(line.name)].push_back(Lower(dependency));
      } catch (const std::exception&) {
      }
    }
    AcquireSRWLockExclusive(&g_fileLock);
    try {
      const std::wstring path = PluginsPath(L"disabled.txt");
      std::string text;
      ReadText(path, text);
      const std::string target = Lower(plugin);
      std::string output;
      bool changed = false;
      if (enable) {
        for (std::size_t from = 0; from < text.size();) {
          std::size_t end = text.find('\n', from);
          const std::size_t next = end == text.npos ? text.size() : end + 1;
          const std::string_view line = std::string_view(text).substr(from, next - from);
          if (Lower(LineName(line)) == target) {
            changed = true;
            // Keep a comment that shared the line.
            if (const auto hash = line.find('#'); hash != line.npos) output += line.substr(hash);
          } else {
            output += line;
          }
          from = next;
        }
      } else if (!TurnedOff(text).contains(target)) {
        // Same line ending as the file (the manager writes CRLF).
        const char* newline = text.find("\r\n") != text.npos ? "\r\n" : "\n";
        output = text;
        if (!output.empty() && output.back() != '\n') output += newline;
        output += plugin + newline;
        changed = true;
      }
      if (changed) ReplaceText(path, output);
      const std::set<std::string> off = TurnedOff(changed ? output : text);
      ReleaseSRWLockExclusive(&g_fileLock);

      Json result(jsoncons::json_object_arg, {{"plugin", plugin}, {"enabled", enable}, {"changed", changed}, {"restart_required", true}});
      if (enable) {
        // Dependencies (transitively) still turned off keep the plugin disabled.
        Json blocking(jsoncons::json_array_arg);
        std::set<std::string> seen;
        std::vector<std::string> stack = dependencies[target];
        while (!stack.empty()) {
          const std::string name = stack.back();
          stack.pop_back();
          if (!seen.insert(name).second) continue;
          if (off.contains(name)) blocking.push_back(names.contains(name) ? names[name] : name);
          for (const std::string& next : dependencies[name]) stack.push_back(next);
        }
        result.insert_or_assign("still_off_dependencies", std::move(blocking));
      } else {
        // Every plugin that needs it, directly or not, is disabled with it.
        Json dependents(jsoncons::json_array_arg);
        std::set<std::string> affected{target};
        for (bool grew = true; grew;) {
          grew = false;
          for (const auto& [name, needs] : dependencies) {
            if (affected.contains(name)) continue;
            if (std::any_of(needs.begin(), needs.end(), [&](const std::string& need) { return affected.contains(need); })) {
              affected.insert(name);
              dependents.push_back(names.contains(name) ? names[name] : name);
              grew = true;
            }
          }
        }
        result.insert_or_assign("dependents_turned_off", std::move(dependents));
      }
      return result;
    } catch (...) {
      ReleaseSRWLockExclusive(&g_fileLock);
      throw;
    }
  }

  // ---- instance registry -----------------------------------------------------------------------------------------
  // Last game_login credentials, for client_restart/client_launch with login.
  struct Credentials {
    std::string user, password;
    unsigned slot = 0;
    bool known = false;
  };
  Credentials g_credentials;
  SRWLOCK g_credentialLock = SRWLOCK_INIT;

  std::wstring InstancePath(DWORD pid) {
    return g_directory + L"instances\\" + std::to_wstring(pid) + L".json";
  }

  bool ProcessAlive(DWORD pid, const std::string& exe) {
    const HANDLE process = OpenProcess(SYNCHRONIZE | PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
    if (!process) return false;
    bool alive = WaitForSingleObject(process, 0) == WAIT_TIMEOUT;
    if (alive && !exe.empty()) {
      wchar_t path[MAX_PATH * 2];
      DWORD size = static_cast<DWORD>(std::size(path));
      alive = QueryFullProcessImageNameW(process, 0, path, &size) && _wcsicmp(path, Wide(exe).c_str()) == 0;
    }
    CloseHandle(process);
    return alive;
  }

  struct Instance {
    DWORD pid;
    Json entry;
  };

  // Live entries; stale ones (process gone or another program under that pid) are deleted.
  std::vector<Instance> Instances() {
    std::vector<Instance> list;
    WIN32_FIND_DATAW found;
    const HANDLE search = FindFirstFileW((g_directory + L"instances\\*.json").c_str(), &found);
    if (search == INVALID_HANDLE_VALUE) return list;
    do {
      const std::wstring path = g_directory + L"instances\\" + found.cFileName;
      std::string text;
      if (!ReadText(path, text)) continue;
      try {
        Json entry = Json::parse(text);
        const auto pid = entry.at("pid").as<DWORD>();
        if (!ProcessAlive(pid, entry.get_value_or<std::string>("exe", ""))) {
          DeleteFileW(path.c_str());
          continue;
        }
        list.push_back({pid, std::move(entry)});
      } catch (const std::exception&) {
      }
    } while (FindNextFileW(search, &found));
    FindClose(search);
    return list;
  }

  std::string Arguments() {
    // The command line after the exe name, as the client parsed it (Launcher.cpp WinMain).
    const wchar_t* tail = g_commandLine.c_str();
    if (*tail == L'"') {
      tail = std::wcschr(tail + 1, L'"');
      tail = tail ? tail + 1 : g_commandLine.c_str() + g_commandLine.size();
    } else {
      while (*tail && *tail != L' ' && *tail != L'\t') ++tail;
    }
    while (*tail == L' ' || *tail == L'\t') ++tail;
    return Narrow(tail);
  }

  int PerfMonitorPort() {
    // PerfMonitor 1.5.0 exports PerfMonitor_Port (bound port, 0 if none); optional, no dependency.
    const HMODULE module = GetModuleHandleA("PerfMonitor.dll");
    const auto port = module ? reinterpret_cast<int (*)()>(GetProcAddress(module, "PerfMonitor_Port")) : nullptr;
    return port ? port() : 0;
  }

  bool g_registered = false;

  struct RegistryCleanup {
    ~RegistryCleanup() {
      if (g_registered) DeleteFileW(InstancePath(GetCurrentProcessId()).c_str());
    }
  } g_registryCleanup;

  // ---- other clients ---------------------------------------------------------------------------------------------
  bool PluginLoaded(const char* name) {
    for (const StatusLine& line : ReadStatus()) {
      if (Lower(line.name) == Lower(name)) return line.state == "loaded";
    }
    return false;
  }

  PROCESS_INFORMATION Spawn() {
    STARTUPINFOW startup{sizeof(startup)};
    PROCESS_INFORMATION process{};
    std::wstring commandLine = g_commandLine;
    if (!CreateProcessW(g_exe.c_str(), commandLine.data(), nullptr, nullptr, FALSE, 0, nullptr, g_cwd.c_str(), &startup, &process)) {
      throw runtime_error("Could not start the client (error " + std::to_string(GetLastError()) + ").");
    }
    CloseHandle(process.hThread);
    return process;
  }

  // The new client's GameControl port, once its registry entry exists and it answers.
  int WaitForClient(const PROCESS_INFORMATION& process, ULONGLONG deadline) {
    while (GetTickCount64() < deadline) {
      if (WaitForSingleObject(process.hProcess, 0) != WAIT_TIMEOUT) throw runtime_error("The new client exited during startup.");
      std::string text;
      if (ReadText(InstancePath(process.dwProcessId), text)) {
        try {
          const int port = Json::parse(text).at("gamecontrol_port").as<int>();
          RemoteTool(port, "game_state", Json(jsoncons::json_object_arg), 2000);
          return port;
        } catch (const std::exception&) {
        }
      }
      Sleep(250);
    }
    throw runtime_error("The new client's GameControl did not answer within the time limit.");
  }

  // Log the client at `port` in with the last game_login credentials and wait until it is in the game.
  Json RemoteLogin(int port, ULONGLONG deadline) {
    AcquireSRWLockShared(&g_credentialLock);
    const Credentials credentials = g_credentials;
    ReleaseSRWLockShared(&g_credentialLock);
    if (!credentials.known) throw runtime_error("No game_login has run in this client yet, so there are no credentials to reuse.");
    const Json login(jsoncons::json_object_arg, {{"user", credentials.user}, {"password", credentials.password},
                                                 {"character_slot", credentials.slot}});
    std::string lastError;
    while (GetTickCount64() < deadline) {
      try {
        const Json state = RemoteTool(port, "game_state", Json(jsoncons::json_object_arg), 3000);
        const std::string mode = state.get_value_or<std::string>("mode", "");
        if (mode == "game") return state;
        if (mode == "login" || mode == "char_select") RemoteTool(port, "game_login", login, 8000);
      } catch (const std::exception& error) {
        lastError = error.what();  // game_login gives up after 5 s per call; the next call continues from that screen
      }
      Sleep(500);
    }
    throw runtime_error("The new client did not reach the game: " + lastError);
  }

  Json Launch(const Json& arguments) {
    if (!PluginLoaded("AllowMultipleInstances")) {
      throw runtime_error("A second client needs the AllowMultipleInstances plugin: plugin_enable {plugin: \"AllowMultipleInstances\"}, then client_restart.");
    }
    const bool login = arguments.get_value_or<bool>("login", false);
    if (arguments.contains("user") || arguments.contains("password") || arguments.contains("slot")) {
      AcquireSRWLockExclusive(&g_credentialLock);
      if (arguments.contains("user")) g_credentials.user = ArgumentString(arguments, "user");
      if (arguments.contains("password")) g_credentials.password = ArgumentString(arguments, "password");
      if (arguments.contains("slot")) g_credentials.slot = arguments.at("slot").as<unsigned>();
      g_credentials.known = !g_credentials.user.empty() && !g_credentials.password.empty();
      ReleaseSRWLockExclusive(&g_credentialLock);
    }
    const PROCESS_INFORMATION process = Spawn();
    try {
      const ULONGLONG deadline = GetTickCount64() + 90000;
      const int port = WaitForClient(process, deadline);
      Json result(jsoncons::json_object_arg, {{"pid", process.dwProcessId}, {"gamecontrol_port", port}});
      result.insert_or_assign("state", login ? RemoteLogin(port, GetTickCount64() + 120000)
                                             : RemoteTool(port, "game_state", Json(jsoncons::json_object_arg), 3000));
      CloseHandle(process.hProcess);
      return result;
    } catch (...) {
      CloseHandle(process.hProcess);
      throw;
    }
  }

  // PowerShell that waits for this process to end, then starts the client again with the same exe, arguments and
  // working directory; it inherits this process's environment.
  void SpawnRelauncher() {
    const auto quote = [](const std::wstring& text) {
      std::wstring out = L"'";
      for (const wchar_t c : text) out += c == L'\'' ? std::wstring(L"''") : std::wstring(1, c);
      return out + L"'";
    };
    const std::wstring arguments = Wide(Arguments());
    std::wstring script = L"Wait-Process -Id " + std::to_wstring(GetCurrentProcessId()) + L" -ErrorAction SilentlyContinue; "
                          L"Start-Process -FilePath " + quote(g_exe) + L" -WorkingDirectory " + quote(g_cwd);
    if (!arguments.empty()) script += L" -ArgumentList " + quote(arguments);
    // -EncodedCommand takes UTF-16LE in base64: no quoting of the command line through cmd.
    const auto* bytes = reinterpret_cast<const BYTE*>(script.data());
    DWORD size = 0;
    CryptBinaryToStringW(bytes, static_cast<DWORD>(script.size() * 2), CRYPT_STRING_BASE64 | CRYPT_STRING_NOCRLF, nullptr, &size);
    std::wstring encoded(size, L'\0');
    CryptBinaryToStringW(bytes, static_cast<DWORD>(script.size() * 2), CRYPT_STRING_BASE64 | CRYPT_STRING_NOCRLF, encoded.data(), &size);
    encoded.resize(size);
    std::wstring commandLine = L"powershell.exe -NoProfile -NonInteractive -WindowStyle Hidden -EncodedCommand " + encoded;
    STARTUPINFOW startup{sizeof(startup)};
    PROCESS_INFORMATION process{};
    if (!CreateProcessW(nullptr, commandLine.data(), nullptr, nullptr, FALSE, CREATE_NO_WINDOW | DETACHED_PROCESS, nullptr,
                        g_cwd.c_str(), &startup, &process)) {
      throw runtime_error("Could not start the relauncher (error " + std::to_string(GetLastError()) + ").");
    }
    CloseHandle(process.hThread);
    CloseHandle(process.hProcess);
  }

  Json Restart(const Json& arguments) {
    const bool login = arguments.get_value_or<bool>("login", false);
    if (IsDebuggerPresent()) {
      Call(Tool::Quit, Json(jsoncons::json_object_arg));
      return Json(jsoncons::json_object_arg, {{"exiting", true}, {"relaunched", false},
                                              {"reason", "A debugger owns this process; it exits cleanly and the debugger relaunches it."}});
    }
    if (PluginLoaded("AllowMultipleInstances")) {
      // The new client can start beside this one: wait until it answers (and is logged in), then quit this one.
      const PROCESS_INFORMATION process = Spawn();
      Json result;
      try {
        const int port = WaitForClient(process, GetTickCount64() + 90000);
        result = Json(jsoncons::json_object_arg, {{"pid", process.dwProcessId}, {"gamecontrol_port", port}});
        result.insert_or_assign("state", login ? RemoteLogin(port, GetTickCount64() + 120000)
                                               : RemoteTool(port, "game_state", Json(jsoncons::json_object_arg), 3000));
      } catch (...) {
        CloseHandle(process.hProcess);
        throw;
      }
      CloseHandle(process.hProcess);
      result.insert_or_assign("previous_pid", GetCurrentProcessId());
      Call(Tool::Quit, Json(jsoncons::json_object_arg));
      return result;
    }
    // One client at a time ("MutexInit"): the new one can only start after this one has exited, so this answer comes
    // first and the caller reconnects to the port in the new registry entry.
    SpawnRelauncher();
    Call(Tool::Quit, Json(jsoncons::json_object_arg));
    return Json(jsoncons::json_object_arg, {
      {"exiting", true}, {"relaunched", true}, {"previous_pid", GetCurrentProcessId()},
      {"note", login ? "Only one client may run (AllowMultipleInstances is off): this client exits first, so log the new one in with "
                       "game_login once its GameControl answers (see game_instances or the same port)."
                     : "Only one client may run (AllowMultipleInstances is off): the new client starts after this one exits; "
                       "it answers on the port in its instances entry."}});
  }
}

void InitHost() {
  wchar_t buffer[32768];
  DWORD length = GetModuleFileNameW(nullptr, buffer, static_cast<DWORD>(std::size(buffer)));
  g_exe.assign(buffer, length);
  g_directory = g_exe.substr(0, g_exe.find_last_of(L"\\/") + 1);
  g_commandLine = GetCommandLineW();
  length = GetCurrentDirectoryW(static_cast<DWORD>(std::size(buffer)), buffer);
  g_cwd.assign(buffer, length);
  SYSTEMTIME now;
  GetLocalTime(&now);
  g_started = std::format("{:04}-{:02}-{:02}T{:02}:{:02}:{:02}", now.wYear, now.wMonth, now.wDay, now.wHour, now.wMinute, now.wSecond);
}

void RememberLogin(const std::string& user, const std::string& password, unsigned slot) {
  AcquireSRWLockExclusive(&g_credentialLock);
  g_credentials = {user, password, slot, true};
  ReleaseSRWLockExclusive(&g_credentialLock);
}

void RememberSlot(unsigned slot) {
  AcquireSRWLockExclusive(&g_credentialLock);
  g_credentials.slot = slot;
  ReleaseSRWLockExclusive(&g_credentialLock);
}

std::string LoginUser() {
  AcquireSRWLockShared(&g_credentialLock);
  std::string user = g_credentials.user;
  ReleaseSRWLockShared(&g_credentialLock);
  return user;
}

void WriteRegistry(const RegistryState& state) {
  Json entry(jsoncons::json_object_arg);
  entry.insert_or_assign("pid", GetCurrentProcessId());
  entry.insert_or_assign("exe", Narrow(g_exe));
  entry.insert_or_assign("cwd", Narrow(g_cwd));
  entry.insert_or_assign("args", Arguments());
  entry.insert_or_assign("started", g_started);
  entry.insert_or_assign("gamecontrol_port", ServerPort());
  entry.insert_or_assign("perfmonitor_port", state.perfMonitorPort ? Json(state.perfMonitorPort) : Json::null());
  entry.insert_or_assign("mode", state.mode);
  entry.insert_or_assign("account", state.account.empty() ? Json::null() : Json(state.account));
  entry.insert_or_assign("character", state.character.empty() ? Json::null() : Json(state.character));
  entry.insert_or_assign("map", state.map.empty() ? Json::null() : Json(state.map));
  SYSTEMTIME now;
  GetLocalTime(&now);
  entry.insert_or_assign("updated", std::format("{:04}-{:02}-{:02}T{:02}:{:02}:{:02}", now.wYear, now.wMonth, now.wDay, now.wHour, now.wMinute, now.wSecond));
  std::string text;
  entry.dump(text);
  try {
    CreateDirectoryW((g_directory + L"instances").c_str(), nullptr);
    ReplaceText(InstancePath(GetCurrentProcessId()), text);
    g_registered = true;
  } catch (const std::exception&) {
    // A locked or read-only folder only costs the registry entry; the next change retries.
  }
}

int CurrentPerfMonitorPort() {
  return PerfMonitorPort();
}

std::string PluginCategory(const std::string& plugin) {
  AcquireSRWLockShared(&g_fileLock);
  std::string category;
  try { category = Manifest(plugin)["category"].value_or(std::string()); } catch (const std::exception&) {}
  ReleaseSRWLockShared(&g_fileLock);
  return category;
}

void SaveSettings(const std::string& plugin, const Json& values) {
  if (!values.is_object()) throw std::invalid_argument("Panel settings must be a JSON object.");
  AcquireSRWLockExclusive(&g_fileLock);
  try {
    const std::wstring path = PluginsPath(Wide(plugin) + L".toml");
    std::string text;
    if (!ReadText(path, text)) throw std::runtime_error("plugins\\" + plugin + ".toml is missing.");
    const toml::table manifest = Manifest(plugin);
    for (const auto& member : values.object_range()) {
      const std::string key(member.key());
      const toml::table& declaration = Declaration(manifest, plugin, key);
      if (const std::string why = CheckValue(declaration, member.value()); !why.empty())
        throw std::invalid_argument("setting " + key + ": " + why);
      text = SetValueLine(text, key, "value = " + TomlValue(member.value()));
    }
    ReplaceText(path, text);
  } catch (...) {
    ReleaseSRWLockExclusive(&g_fileLock);
    throw;
  }
  ReleaseSRWLockExclusive(&g_fileLock);
}

Json CallHost(Tool tool, const Json& arguments) {
  switch (tool) {
  case Tool::PluginList: return PluginList();
  case Tool::PluginSet: return PluginSet(arguments);
  case Tool::PluginEnable: return PluginSwitch(arguments, true);
  case Tool::PluginDisable: return PluginSwitch(arguments, false);
  case Tool::ClientRestart: return Restart(arguments);
  case Tool::ClientLaunch: return Launch(arguments);
  case Tool::Instances: {
    Json list(jsoncons::json_array_arg);
    for (Instance& instance : Instances()) {
      instance.entry.insert_or_assign("self", instance.pid == GetCurrentProcessId());
      list.push_back(std::move(instance.entry));
    }
    return Json(jsoncons::json_object_arg, {{"instances", std::move(list)}});
  }
  default: throw std::logic_error("Not a host tool.");
  }
}
}
