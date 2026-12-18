// DX12Diagnostics: collects hardware, runtime, driver, overlay, DRED, ID3D12InfoQueue and crash stack/minidump reports
// into <exe dir>\DX12Diagnostics\ to pinpoint DirectX 12 failures and crashes on users' machines.
//
//   - Hook InitUnhandledExceptionHandler after the client installs its filters; CleanupUnhandledExceptionHandler
//     marks a clean session. A dedicated worker captures faults and optional timed-out renderer work.
//   - Validation and isolation settings are applied before device creation. The diagnostic sink supplies
//     borrowed partial devices, GPU events and optional texture lifetime events without frame callbacks.
#include "RoPlugin.h"
#include "RendererDX12Api.h"
#include "Client/Application/UnhandledExceptionHandler.h"

#include <wrl/client.h>

#include <intrin.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cctype>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <cwchar>
#include <exception>
#include <string>
#include <vector>

namespace {
  constexpr const char* kName = "DX12Diagnostics";


  struct Settings {
    bool enableDred = true;
    bool debugLayer = false;
    bool writeMiniDump = true;
    bool disablePsoCache = false;
    bool disableFastDrawing = false;
    bool disableDirectSwapChain = false;
    bool disableTableReuse = false;
    bool gpuValidation = false, syncValidation = false, contexts = true, live = false;
    bool track = false, watchdog = false;
    unsigned timeout = 30, keep = 10;
  };

  struct Breadcrumb {
    const char* name;
    unsigned code;
    unsigned long long value;
    DWORD threadId;
    ULONGLONG elapsedMs;
  };

  struct DbgHelp {
    HMODULE module = nullptr;
    BOOL(WINAPI* symInitialize)(HANDLE, PCSTR, BOOL) = nullptr;
    BOOL(WINAPI* symCleanup)(HANDLE) = nullptr;
    BOOL(WINAPI* stackWalk64)(DWORD, HANDLE, HANDLE, LPSTACKFRAME64, PVOID, PREAD_PROCESS_MEMORY_ROUTINE64,
                              PFUNCTION_TABLE_ACCESS_ROUTINE64, PGET_MODULE_BASE_ROUTINE64,
                              PTRANSLATE_ADDRESS_ROUTINE64) = nullptr;
    PVOID(WINAPI* symFunctionTableAccess64)(HANDLE, DWORD64) = nullptr;
    DWORD64(WINAPI* symGetModuleBase64)(HANDLE, DWORD64) = nullptr;
    BOOL(WINAPI* symFromAddr)(HANDLE, DWORD64, PDWORD64, PSYMBOL_INFO) = nullptr;
    BOOL(WINAPI* symGetLineFromAddr64)(HANDLE, DWORD64, PDWORD, PIMAGEHLP_LINE64) = nullptr;
    BOOL(WINAPI* miniDumpWriteDump)(HANDLE, DWORD, HANDLE, MINIDUMP_TYPE, PMINIDUMP_EXCEPTION_INFORMATION,
                                    PMINIDUMP_USER_STREAM_INFORMATION, PMINIDUMP_CALLBACK_INFORMATION) = nullptr;
    bool loaded = false;

    void Load() {
      if (loaded) return;
      loaded = true;
      module = LoadLibraryW(L"dbghelp.dll");
      if (!module) return;
      auto get = [this](const char* name) { return GetProcAddress(module, name); };
      symInitialize = reinterpret_cast<decltype(symInitialize)>(get("SymInitialize"));
      symCleanup = reinterpret_cast<decltype(symCleanup)>(get("SymCleanup"));
      stackWalk64 = reinterpret_cast<decltype(stackWalk64)>(get("StackWalk64"));
      symFunctionTableAccess64 = reinterpret_cast<decltype(symFunctionTableAccess64)>(get("SymFunctionTableAccess64"));
      symGetModuleBase64 = reinterpret_cast<decltype(symGetModuleBase64)>(get("SymGetModuleBase64"));
      symFromAddr = reinterpret_cast<decltype(symFromAddr)>(get("SymFromAddr"));
      symGetLineFromAddr64 = reinterpret_cast<decltype(symGetLineFromAddr64)>(get("SymGetLineFromAddr64"));
      miniDumpWriteDump = reinterpret_cast<decltype(miniDumpWriteDump)>(get("MiniDumpWriteDump"));
    }
  };

  struct State {
    const RoHostApi* host = nullptr;
    Settings settings;
    ULONGLONG startTick = 0;
    wchar_t exeDir[MAX_PATH] = {};
    wchar_t exePath[MAX_PATH] = {};
    wchar_t reportDir[MAX_PATH] = {};

    SRWLOCK deviceLock = SRWLOCK_INIT;
    ID3D12Device* device = nullptr;
    IDXGIFactory4* factory = nullptr;
    IDXGISwapChain3* swapChain = nullptr;
    RendererDX12DeviceInfo deviceInfo = {};
    char displayDevice[64] = {};
    bool hasDeviceInfo = false;
    bool deviceLostSeen = false;
    std::atomic<bool> infoQueueHadError{false};

    LPTOP_LEVEL_EXCEPTION_FILTER prevExceptionFilter = nullptr;
    std::terminate_handler prevTerminate = nullptr;
    _invalid_parameter_handler prevInvalidParam = nullptr;
    _purecall_handler prevPurecall = nullptr;
    volatile LONG handlingCrash = 0;
    DbgHelp dbgHelp;
  };

  State g_state;

  // Lightweight UTF-8 writer over a Win32 file handle so crash paths avoid std::ofstream allocations.
  class Writer {
  public:
    explicit Writer(HANDLE file) : m_file(file) {}
    bool Valid() const { return m_file != INVALID_HANDLE_VALUE && !error; }
    DWORD error = ERROR_SUCCESS;

    void Raw(const char* text, std::size_t length) {
      if (!Valid() || !text || !length) return;
      DWORD written = 0;
      if (!WriteFile(m_file, text, DWORD(length), &written, nullptr)) error = GetLastError();
      else if (written != length) error = ERROR_WRITE_FAULT;
    }

    void Line(const char* text = "") {
      Raw(text, std::strlen(text));
      Raw("\r\n", 2);
    }

    void Printf(const char* format, ...) {
      if (!Valid()) return;
      char buffer[2048];
      va_list args;
      va_start(args, format);
      const int count = std::vsnprintf(buffer, sizeof(buffer), format, args);
      va_end(args);
      if (count > 0) {
        const std::size_t length = count < int(sizeof(buffer)) ? std::size_t(count) : sizeof(buffer) - 1;
        Raw(buffer, length);
      }
    }

  private:
    HANDLE m_file;
  };

  std::string Narrow(const wchar_t* wide) {
    if (!wide || !*wide) return {};
    const int needed = WideCharToMultiByte(CP_UTF8, 0, wide, -1, nullptr, 0, nullptr, nullptr);
    if (needed <= 1) return {};
    std::string out(std::size_t(needed - 1), '\0');
    WideCharToMultiByte(CP_UTF8, 0, wide, -1, out.data(), needed, nullptr, nullptr);
    return out;
  }

  std::string LowerAscii(std::string text) {
    for (char& ch : text) ch = char(std::tolower(static_cast<unsigned char>(ch)));
    return text;
  }

#include "Sessions.h"
#include "History.h"
  const char* HResultName(HRESULT hr) {
    switch (hr) {
    case S_OK: return "S_OK";
    case E_FAIL: return "E_FAIL";
    case E_INVALIDARG: return "E_INVALIDARG";
    case E_OUTOFMEMORY: return "E_OUTOFMEMORY";
    case E_NOINTERFACE: return "E_NOINTERFACE";
    case E_ACCESSDENIED: return "E_ACCESSDENIED";
    case DXGI_ERROR_DEVICE_REMOVED: return "DXGI_ERROR_DEVICE_REMOVED";
    case DXGI_ERROR_DEVICE_HUNG: return "DXGI_ERROR_DEVICE_HUNG";
    case DXGI_ERROR_DEVICE_RESET: return "DXGI_ERROR_DEVICE_RESET";
    case DXGI_ERROR_DRIVER_INTERNAL_ERROR: return "DXGI_ERROR_DRIVER_INTERNAL_ERROR";
    case DXGI_ERROR_INVALID_CALL: return "DXGI_ERROR_INVALID_CALL";
    case DXGI_ERROR_UNSUPPORTED: return "DXGI_ERROR_UNSUPPORTED";
    case DXGI_ERROR_NOT_FOUND: return "DXGI_ERROR_NOT_FOUND";
    case DXGI_ERROR_WAS_STILL_DRAWING: return "DXGI_ERROR_WAS_STILL_DRAWING";
    case DXGI_ERROR_SDK_COMPONENT_MISSING: return "DXGI_ERROR_SDK_COMPONENT_MISSING";
    case D3D12_ERROR_ADAPTER_NOT_FOUND: return "D3D12_ERROR_ADAPTER_NOT_FOUND";
    case D3D12_ERROR_DRIVER_VERSION_MISMATCH: return "D3D12_ERROR_DRIVER_VERSION_MISMATCH";
    default: return "unknown";
    }
  }

  const char* ExceptionName(DWORD code) {
    switch (code) {
    case EXCEPTION_ACCESS_VIOLATION: return "EXCEPTION_ACCESS_VIOLATION";
    case EXCEPTION_ARRAY_BOUNDS_EXCEEDED: return "EXCEPTION_ARRAY_BOUNDS_EXCEEDED";
    case EXCEPTION_BREAKPOINT: return "EXCEPTION_BREAKPOINT";
    case EXCEPTION_DATATYPE_MISALIGNMENT: return "EXCEPTION_DATATYPE_MISALIGNMENT";
    case EXCEPTION_FLT_DIVIDE_BY_ZERO: return "EXCEPTION_FLT_DIVIDE_BY_ZERO";
    case EXCEPTION_ILLEGAL_INSTRUCTION: return "EXCEPTION_ILLEGAL_INSTRUCTION";
    case EXCEPTION_IN_PAGE_ERROR: return "EXCEPTION_IN_PAGE_ERROR";
    case EXCEPTION_INT_DIVIDE_BY_ZERO: return "EXCEPTION_INT_DIVIDE_BY_ZERO";
    case EXCEPTION_NONCONTINUABLE_EXCEPTION: return "EXCEPTION_NONCONTINUABLE_EXCEPTION";
    case EXCEPTION_PRIV_INSTRUCTION: return "EXCEPTION_PRIV_INSTRUCTION";
    case EXCEPTION_STACK_OVERFLOW: return "EXCEPTION_STACK_OVERFLOW";
    case 0xC0000374: return "STATUS_HEAP_CORRUPTION";
    case 0xC0000409: return "STATUS_STACK_BUFFER_OVERRUN";
    case 0xE06D7363: return "MSVC_CPP_EXCEPTION";
    default: return "UNKNOWN_EXCEPTION";
    }
  }

  const char* DredOperation(D3D12_AUTO_BREADCRUMB_OP op) {
    switch (op) {
    case D3D12_AUTO_BREADCRUMB_OP_SETMARKER: return "SetMarker";
    case D3D12_AUTO_BREADCRUMB_OP_BEGINEVENT: return "BeginEvent";
    case D3D12_AUTO_BREADCRUMB_OP_ENDEVENT: return "EndEvent";
    case D3D12_AUTO_BREADCRUMB_OP_DRAWINSTANCED: return "DrawInstanced";
    case D3D12_AUTO_BREADCRUMB_OP_DRAWINDEXEDINSTANCED: return "DrawIndexedInstanced";
    case D3D12_AUTO_BREADCRUMB_OP_DISPATCH: return "Dispatch";
    case D3D12_AUTO_BREADCRUMB_OP_COPYBUFFERREGION: return "CopyBufferRegion";
    case D3D12_AUTO_BREADCRUMB_OP_COPYTEXTUREREGION: return "CopyTextureRegion";
    case D3D12_AUTO_BREADCRUMB_OP_COPYRESOURCE: return "CopyResource";
    case D3D12_AUTO_BREADCRUMB_OP_RESOLVESUBRESOURCE: return "ResolveSubresource";
    case D3D12_AUTO_BREADCRUMB_OP_CLEARRENDERTARGETVIEW: return "ClearRenderTargetView";
    case D3D12_AUTO_BREADCRUMB_OP_CLEARDEPTHSTENCILVIEW: return "ClearDepthStencilView";
    case D3D12_AUTO_BREADCRUMB_OP_RESOURCEBARRIER: return "ResourceBarrier";
    case D3D12_AUTO_BREADCRUMB_OP_EXECUTEBUNDLE: return "ExecuteBundle";
    case D3D12_AUTO_BREADCRUMB_OP_PRESENT: return "Present";
    case D3D12_AUTO_BREADCRUMB_OP_RESOLVEQUERYDATA: return "ResolveQueryData";
    default: return "other";
    }
  }

  const char* AllocationTypeName(D3D12_DRED_ALLOCATION_TYPE type) {
    switch (type) {
    case D3D12_DRED_ALLOCATION_TYPE_COMMAND_QUEUE: return "CommandQueue";
    case D3D12_DRED_ALLOCATION_TYPE_COMMAND_ALLOCATOR: return "CommandAllocator";
    case D3D12_DRED_ALLOCATION_TYPE_PIPELINE_STATE: return "PipelineState";
    case D3D12_DRED_ALLOCATION_TYPE_COMMAND_LIST: return "CommandList";
    case D3D12_DRED_ALLOCATION_TYPE_FENCE: return "Fence";
    case D3D12_DRED_ALLOCATION_TYPE_DESCRIPTOR_HEAP: return "DescriptorHeap";
    case D3D12_DRED_ALLOCATION_TYPE_HEAP: return "Heap";
    case D3D12_DRED_ALLOCATION_TYPE_QUERY_HEAP: return "QueryHeap";
    case D3D12_DRED_ALLOCATION_TYPE_RESOURCE: return "Resource";
    default: return "Other";
    }
  }

  const char* FeatureLevelName(D3D_FEATURE_LEVEL level) {
    switch (level) {
    case D3D_FEATURE_LEVEL_12_1: return "12_1";
    case D3D_FEATURE_LEVEL_12_0: return "12_0";
    case D3D_FEATURE_LEVEL_11_1: return "11_1";
    case D3D_FEATURE_LEVEL_11_0: return "11_0";
    default: return "unknown";
    }
  }

  const char* MessageSeverityName(D3D12_MESSAGE_SEVERITY sev) {
    switch (sev) {
    case D3D12_MESSAGE_SEVERITY_CORRUPTION: return "CORRUPTION";
    case D3D12_MESSAGE_SEVERITY_ERROR: return "ERROR";
    case D3D12_MESSAGE_SEVERITY_WARNING: return "WARNING";
    case D3D12_MESSAGE_SEVERITY_INFO: return "INFO";
    case D3D12_MESSAGE_SEVERITY_MESSAGE: return "MESSAGE";
    default: return "OTHER";
    }
  }

  void FormatFileVersion(const wchar_t* path, char* out, std::size_t cap) {
    std::snprintf(out, cap, "-");
    if (!path || !*path) return;
    DWORD unused = 0;
    const DWORD size = GetFileVersionInfoSizeW(path, &unused);
    if (!size || size > 1024 * 1024) return;
    std::vector<std::uint8_t> data(size);
    if (!GetFileVersionInfoW(path, 0, size, data.data())) return;
    VS_FIXEDFILEINFO* info = nullptr;
    UINT len = 0;
    if (!VerQueryValueW(data.data(), L"\\", reinterpret_cast<void**>(&info), &len) || !info || len < sizeof(*info)) return;
    std::snprintf(out, cap, "%u.%u.%u.%u", HIWORD(info->dwFileVersionMS), LOWORD(info->dwFileVersionMS),
                  HIWORD(info->dwFileVersionLS), LOWORD(info->dwFileVersionLS));
  }

  void ReadRegistryString(HKEY root, const wchar_t* subkey, const wchar_t* name, char* out, std::size_t cap) {
    out[0] = '\0';
    wchar_t wide[256] = {};
    DWORD size = sizeof(wide);
    DWORD type = 0;
    if (RegGetValueW(root, subkey, name, RRF_RT_REG_SZ, &type, wide, &size) == ERROR_SUCCESS) {
      const std::string text = Narrow(wide);
      std::snprintf(out, cap, "%s", text.c_str());
    }
  }

  void WriteHeader(Writer& w, const char* trigger, HRESULT hr, const char* where) {
    SYSTEMTIME local = {}, utc = {};
    GetLocalTime(&local);
    GetSystemTime(&utc);
    w.Line("========================================================================");
    w.Line("DX12Diagnostics Report");
    w.Line("========================================================================");
    w.Printf("Trigger: %s\r\n", trigger);
    if (where && *where) w.Printf("Where: %s\r\n", where);
    if (hr != S_OK) w.Printf("HRESULT: 0x%08X (%s)\r\n", unsigned(hr), HResultName(hr));
    w.Printf("Time (local): %04u-%02u-%02u %02u:%02u:%02u.%03u\r\n",
             local.wYear, local.wMonth, local.wDay, local.wHour, local.wMinute, local.wSecond, local.wMilliseconds);
    w.Printf("Time (UTC):   %04u-%02u-%02uT%02u:%02u:%02u.%03uZ\r\n",
             utc.wYear, utc.wMonth, utc.wDay, utc.wHour, utc.wMinute, utc.wSecond, utc.wMilliseconds);
    w.Printf("PID: %lu  TID: %lu  Uptime: %llu ms\r\n",
             GetCurrentProcessId(), GetCurrentThreadId(), GetTickCount64() - g_state.startTick);
    w.Printf("Executable: %s\r\n", Narrow(g_state.exePath).c_str());
    w.Printf("DX12Diagnostics %s / RendererDX12 %s, session=%s\r\n", g_state.host->PluginVersion(kName),
             g_state.host->PluginVersion("RendererDX12"), Narrow(g_state.reportDir).c_str());
    w.Printf("Watchdog=%d timeout=%us trackResources=%d contexts=%d liveObjects=%d\r\n",
             g_state.settings.watchdog, g_state.settings.timeout, g_state.settings.track, g_state.settings.contexts, g_state.settings.live);
    w.Printf("DX12Diagnostics settings: EnableDred=%d DebugLayer=%d WriteMiniDump=%d DisablePsoCache=%d "
             "DisableFastDrawing=%d DisableDirectSwapChain=%d DisableTableReuse=%d\r\n",
             g_state.settings.enableDred, g_state.settings.debugLayer, g_state.settings.writeMiniDump,
             g_state.settings.disablePsoCache, g_state.settings.disableFastDrawing,
             g_state.settings.disableDirectSwapChain, g_state.settings.disableTableReuse);
    const char* envs[] = {
        "RENDERERDX12_DRED", "RENDERERDX12_DEBUG", "RENDERERDX12_PSOCACHE", "RENDERERDX12_FAST",
        "RENDERERDX12_DIRECT", "RENDERERDX12_TABLES", "RENDERERDX12_STATS", "RENDERERDX12_GPUTIME",
        "RENDERERDX12_EARLYSUBMIT", "RENDERERDX12_GROUP", "RENDERERDX12_OFFSCREEN",
        "RENDERERDX12_GPUVALIDATION", "RENDERERDX12_SYNCVALIDATION",
    };
    w.Raw("Environment: ", 13);
    bool anyEnv = false;
    for (const char* env : envs) {
      char val[32] = {};
      if (GetEnvironmentVariableA(env, val, sizeof(val))) {
        w.Printf("%s%s=%s", anyEnv ? " " : "", env, val);
        anyEnv = true;
      }
    }
    w.Line(anyEnv ? "" : "(none)");
    w.Line();
  }

  void WriteSystemInfo(Writer& w) {
    w.Line("--- System & Runtime ---");
    using RtlGetVersionFn = LONG(WINAPI*)(PRTL_OSVERSIONINFOW);
    RTL_OSVERSIONINFOW os = {};
    os.dwOSVersionInfoSize = sizeof(os);
    if (HMODULE ntdll = GetModuleHandleW(L"ntdll.dll")) {
      if (auto fn = reinterpret_cast<RtlGetVersionFn>(GetProcAddress(ntdll, "RtlGetVersion"))) {
        fn(&os);
      }
    }
    char displayVersion[64] = {};
    char buildLab[128] = {};
    DWORD ubr = 0;
    DWORD ubrSize = sizeof(ubr);
    ReadRegistryString(HKEY_LOCAL_MACHINE, L"SOFTWARE\\Microsoft\\Windows NT\\CurrentVersion", L"DisplayVersion",
                       displayVersion, sizeof(displayVersion));
    ReadRegistryString(HKEY_LOCAL_MACHINE, L"SOFTWARE\\Microsoft\\Windows NT\\CurrentVersion", L"BuildLabEx",
                       buildLab, sizeof(buildLab));
    RegGetValueW(HKEY_LOCAL_MACHINE, L"SOFTWARE\\Microsoft\\Windows NT\\CurrentVersion", L"UBR", RRF_RT_REG_DWORD,
                 nullptr, &ubr, &ubrSize);
    SYSTEM_INFO si = {};
    GetNativeSystemInfo(&si);
    BOOL wow64 = FALSE;
    IsWow64Process(GetCurrentProcess(), &wow64);
    const char* nativeArch = si.wProcessorArchitecture == PROCESSOR_ARCHITECTURE_AMD64 ? "x64"
                           : si.wProcessorArchitecture == PROCESSOR_ARCHITECTURE_ARM64 ? "ARM64"
                           : si.wProcessorArchitecture == PROCESSOR_ARCHITECTURE_INTEL ? "x86"
                                                                                     : "other";
    w.Printf("Windows: %lu.%lu.%lu.%lu %s (%s)\r\n", os.dwMajorVersion, os.dwMinorVersion, os.dwBuildNumber, ubr,
             displayVersion[0] ? displayVersion : "", buildLab);
    w.Printf("Architecture: process=x86 native=%s wow64=%d cores=%lu\r\n",
             nativeArch, wow64 ? 1 : 0, si.dwNumberOfProcessors);

    char cpuBrand[64] = {};
    int regs[4] = {};
    __cpuid(regs, 0x80000000);
    if (static_cast<unsigned>(regs[0]) >= 0x80000004u) {
      __cpuid(reinterpret_cast<int*>(cpuBrand + 0), 0x80000002);
      __cpuid(reinterpret_cast<int*>(cpuBrand + 16), 0x80000003);
      __cpuid(reinterpret_cast<int*>(cpuBrand + 32), 0x80000004);
      cpuBrand[48] = '\0';
      const char* trimmed = cpuBrand;
      while (*trimmed == ' ') ++trimmed;
      w.Printf("CPU: %s\r\n", trimmed);
    }

    MEMORYSTATUSEX mem = {};
    mem.dwLength = sizeof(mem);
    if (GlobalMemoryStatusEx(&mem)) {
      w.Printf("Memory: total=%llu MB avail=%llu MB pagefile_total=%llu MB pagefile_avail=%llu MB load=%lu%%\r\n",
               mem.ullTotalPhys >> 20, mem.ullAvailPhys >> 20, mem.ullTotalPageFile >> 20, mem.ullAvailPageFile >> 20,
               mem.dwMemoryLoad);
    }

    const wchar_t* runtimeDlls[] = {
        L"d3d12.dll", L"d3d12core.dll", L"dxgi.dll", L"d3dcompiler_47.dll", L"dwmapi.dll", L"kernel32.dll", L"ntdll.dll",
    };
    for (const wchar_t* dll : runtimeDlls) {
      if (HMODULE mod = GetModuleHandleW(dll)) {
        wchar_t path[MAX_PATH] = {};
        GetModuleFileNameW(mod, path, MAX_PATH);
        char ver[64];
        FormatFileVersion(path, ver, sizeof(ver));
        w.Printf("Runtime %-18s %s  (%s)\r\n", Narrow(dll).c_str(), ver, Narrow(path).c_str());
      } else {
        w.Printf("Runtime %-18s (not loaded)\r\n", Narrow(dll).c_str());
      }
    }
    w.Line();
  }

  void WriteAdapters(Writer& w, IDXGIFactory4* existingFactory) {
    w.Line("--- DXGI Adapters & Outputs ---");
    Microsoft::WRL::ComPtr<IDXGIFactory4> factory;
    if (existingFactory) {
      factory = existingFactory;
    } else if (FAILED(CreateDXGIFactory1(IID_PPV_ARGS(&factory)))) {
      w.Line("(CreateDXGIFactory1 failed)");
      w.Line();
      return;
    }
    Microsoft::WRL::ComPtr<IDXGIAdapter1> adapter;
    for (UINT i = 0; SUCCEEDED(factory->EnumAdapters1(i, &adapter)); ++i) {
      DXGI_ADAPTER_DESC1 desc = {};
      if (FAILED(adapter->GetDesc1(&desc))) continue;
      LARGE_INTEGER driver = {};
      char drvText[64] = "unknown";
      if (SUCCEEDED(adapter->CheckInterfaceSupport(__uuidof(IDXGIDevice), &driver))) {
        const unsigned long long v = static_cast<unsigned long long>(driver.QuadPart);
        std::snprintf(drvText, sizeof(drvText), "%u.%u.%u.%u",
                      unsigned((v >> 48) & 0xFFFF), unsigned((v >> 32) & 0xFFFF),
                      unsigned((v >> 16) & 0xFFFF), unsigned(v & 0xFFFF));
      }
      w.Printf("[%u] %s\r\n", i, Narrow(desc.Description).c_str());
      w.Printf("    VEN_%04X DEV_%04X SUBSYS_%08X REV_%02X LUID=%08lX:%08lX flags=0x%X%s\r\n",
               desc.VendorId, desc.DeviceId, desc.SubSysId, desc.Revision,
               desc.AdapterLuid.HighPart, desc.AdapterLuid.LowPart, desc.Flags,
               (desc.Flags & DXGI_ADAPTER_FLAG_SOFTWARE) ? " (SOFTWARE)" : "");
      w.Printf("    VRAM=%llu MB dedicatedSys=%llu MB sharedSys=%llu MB driver=%s\r\n",
               static_cast<unsigned long long>(desc.DedicatedVideoMemory) >> 20,
               static_cast<unsigned long long>(desc.DedicatedSystemMemory) >> 20,
               static_cast<unsigned long long>(desc.SharedSystemMemory) >> 20, drvText);
      Microsoft::WRL::ComPtr<IDXGIOutput> output;
      for (UINT o = 0; SUCCEEDED(adapter->EnumOutputs(o, &output)); ++o) {
        DXGI_OUTPUT_DESC od = {};
        if (SUCCEEDED(output->GetDesc(&od))) {
          w.Printf("    Output %u: %s rect=(%ld,%ld)-(%ld,%ld) %ldx%ld attached=%d rot=%d\r\n",
                   o, Narrow(od.DeviceName).c_str(), od.DesktopCoordinates.left, od.DesktopCoordinates.top,
                   od.DesktopCoordinates.right, od.DesktopCoordinates.bottom,
                   od.DesktopCoordinates.right - od.DesktopCoordinates.left,
                   od.DesktopCoordinates.bottom - od.DesktopCoordinates.top,
                   od.AttachedToDesktop ? 1 : 0, int(od.Rotation));
        }
        output.Reset();
      }
      adapter.Reset();
    }
    w.Line();
  }

  void WriteDeviceDetails(Writer& w, ID3D12Device* device, IDXGIFactory4* factory) {
    w.Line("--- Active DirectX 12 Device ---");
    if (!device) {
      w.Line("(no active device)");
      w.Line();
      return;
    }
    const HRESULT removedReason = device->GetDeviceRemovedReason();
    w.Printf("GetDeviceRemovedReason: 0x%08X (%s)\r\n", unsigned(removedReason), HResultName(removedReason));
    const LUID luid = device->GetAdapterLuid();
    w.Printf("Adapter LUID: %08lX:%08lX\r\n", luid.HighPart, luid.LowPart);
    if (factory) {
      Microsoft::WRL::ComPtr<IDXGIAdapter1> used;
      if (SUCCEEDED(factory->EnumAdapterByLuid(luid, IID_PPV_ARGS(&used)))) {
        DXGI_ADAPTER_DESC1 desc = {};
        if (SUCCEEDED(used->GetDesc1(&desc))) {
          w.Printf("Adapter: %s (VEN_%04X DEV_%04X)\r\n", Narrow(desc.Description).c_str(), desc.VendorId, desc.DeviceId);
        }
      }
    }
    const D3D_FEATURE_LEVEL levels[] = {
        D3D_FEATURE_LEVEL_11_0, D3D_FEATURE_LEVEL_11_1, D3D_FEATURE_LEVEL_12_0, D3D_FEATURE_LEVEL_12_1,
    };
    D3D12_FEATURE_DATA_FEATURE_LEVELS flData = {UINT(std::size(levels)), levels, D3D_FEATURE_LEVEL_11_0};
    if (SUCCEEDED(device->CheckFeatureSupport(D3D12_FEATURE_FEATURE_LEVELS, &flData, sizeof(flData)))) {
      w.Printf("MaxFeatureLevel: %s\r\n", FeatureLevelName(flData.MaxSupportedFeatureLevel));
    }
    D3D12_FEATURE_DATA_D3D12_OPTIONS opts = {};
    if (SUCCEEDED(device->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS, &opts, sizeof(opts)))) {
      w.Printf("ResourceBindingTier: %d  TiledResourcesTier: %d  ConservativeRasterTier: %d  ROVs: %d  DoubleOps: %d\r\n",
               int(opts.ResourceBindingTier), int(opts.TiledResourcesTier), int(opts.ConservativeRasterizationTier),
               opts.ROVsSupported ? 1 : 0, opts.DoublePrecisionFloatShaderOps ? 1 : 0);
    }
    D3D12_FEATURE_DATA_SHADER_MODEL sm = {D3D_SHADER_MODEL_6_0};
    if (SUCCEEDED(device->CheckFeatureSupport(D3D12_FEATURE_SHADER_MODEL, &sm, sizeof(sm)))) {
      w.Printf("HighestShaderModel: 0x%X\r\n", unsigned(sm.HighestShaderModel));
    }
    if (factory) {
      Microsoft::WRL::ComPtr<IDXGIFactory5> factory5;
      BOOL tearing = FALSE;
      if (SUCCEEDED(factory->QueryInterface(IID_PPV_ARGS(&factory5))) &&
          SUCCEEDED(factory5->CheckFeatureSupport(DXGI_FEATURE_PRESENT_ALLOW_TEARING, &tearing, sizeof(tearing)))) {
        w.Printf("AllowTearing: %d\r\n", tearing ? 1 : 0);
      }
    }
    if (g_state.hasDeviceInfo) {
      const auto& info = g_state.deviceInfo;
      w.Printf("Size: %ux%u  Display: %s  SwapChainFlags: 0x%X  GroupLimit: %u  PresentationRate: %u\r\n",
               info.width, info.height, g_state.displayDevice[0] ? g_state.displayDevice : "(default)",
               info.swapChainFlags, info.groupLimit, info.presentationRate);
      w.Printf("Flags: fastCapable=%d fastReady=%d directEnabled=%d tableReuse=%d renderThread=%d "
               "uncapped=%d earlySubmit=%d psoCache=%d offscreen=%d\r\n",
               (info.flags & RendererDX12InfoFastCapable) ? 1 : 0,
               (info.flags & RendererDX12InfoFastReady) ? 1 : 0,
               (info.flags & RendererDX12InfoDirectEnabled) ? 1 : 0,
               (info.flags & RendererDX12InfoTableReuse) ? 1 : 0,
               (info.flags & RendererDX12InfoRenderThread) ? 1 : 0,
               (info.flags & RendererDX12InfoUncapped) ? 1 : 0,
               (info.flags & RendererDX12InfoEarlySubmit) ? 1 : 0,
               (info.flags & RendererDX12InfoPsoCache) ? 1 : 0,
               (info.flags & RendererDX12InfoOffscreen) ? 1 : 0);
    }
    RendererDX12Telemetry tel = {};
    tel.size = sizeof(tel);
    if (RendererDX12_GetTelemetry(&tel)) {
      w.Printf("Telemetry: submitted=%.1f fps completed=%.1f fps presented=%.1f fps presentCpu=%.3f ms "
               "fenceWait=%.3f ms submittedFence=%llu completedFence=%llu inFlight=%u flags=0x%X\r\n",
               tel.submittedFps, tel.completedFps, tel.presentedFps, tel.presentCpuMs, tel.fenceWaitMs,
               tel.submittedFence, tel.completedFence, tel.framesInFlight, tel.flags);
    }
    w.Line();
  }

  void WriteDred(Writer& w, ID3D12Device* device) {
    if (!device) return;
    w.Line("--- DRED (Device Removed Extended Data) ---");
    Microsoft::WRL::ComPtr<ID3D12DeviceRemovedExtendedData> dred;
    if (FAILED(device->QueryInterface(IID_PPV_ARGS(&dred)))) {
      w.Line("(ID3D12DeviceRemovedExtendedData unavailable on this OS/driver)");
      w.Line();
      return;
    }
#ifdef __ID3D12DeviceRemovedExtendedData1_INTERFACE_DEFINED__
    ComPtr<ID3D12DeviceRemovedExtendedData1> extended;
    D3D12_DRED_AUTO_BREADCRUMBS_OUTPUT1 details{};
    if (SUCCEEDED(dred.As(&extended)) && SUCCEEDED(extended->GetAutoBreadcrumbsOutput1(&details))) {
      for (auto* node = details.pHeadAutoBreadcrumbNode; node; node = node->pNext) {
        for (UINT i = 0; i < node->BreadcrumbContextsCount; ++i) {
          const auto& ctx = node->pBreadcrumbContexts[i];
          w.Printf("List=%p command=%u context=%s\r\n", node->pCommandList, ctx.BreadcrumbIndex, Narrow(ctx.pContextString).c_str());
        }
      }
    }
#endif
    D3D12_DRED_AUTO_BREADCRUMBS_OUTPUT bc = {};
    if (SUCCEEDED(dred->GetAutoBreadcrumbsOutput(&bc))) {
      bool any = false;
      for (const D3D12_AUTO_BREADCRUMB_NODE* node = bc.pHeadAutoBreadcrumbNode; node; node = node->pNext) {
        any = true;
        const UINT done = node->pLastBreadcrumbValue ? *node->pLastBreadcrumbValue : 0;
        const std::string listName = node->pCommandListDebugNameA ? node->pCommandListDebugNameA : Narrow(node->pCommandListDebugNameW);
        const std::string queueName = node->pCommandQueueDebugNameA ? node->pCommandQueueDebugNameA : Narrow(node->pCommandQueueDebugNameW);
        w.Printf("CommandList=%s Queue=%s completed=%u/%u\r\n",
                 listName.empty() ? "(unnamed)" : listName.c_str(),
                 queueName.empty() ? "(unnamed)" : queueName.c_str(), done, node->BreadcrumbCount);
        if (done < node->BreadcrumbCount && node->pCommandHistory) {
          const UINT first = done > 12 ? done - 12 : 0;
          for (UINT idx = first; idx < node->BreadcrumbCount && idx < done + 8; ++idx) {
            w.Printf("  %s%4u %s\r\n", idx == done ? "-> " : "   ", idx, DredOperation(node->pCommandHistory[idx]));
          }
        }
      }
      if (!any) w.Line("(no auto-breadcrumb nodes; enable EnableDred=true or GPU did not hang)");
    } else {
      w.Line("(GetAutoBreadcrumbsOutput failed or disabled)");
    }
    D3D12_DRED_PAGE_FAULT_OUTPUT pf = {};
    if (SUCCEEDED(dred->GetPageFaultAllocationOutput(&pf))) {
      w.Printf("PageFaultVA: 0x%llX\r\n", static_cast<unsigned long long>(pf.PageFaultVA));
      for (const D3D12_DRED_ALLOCATION_NODE* n = pf.pHeadExistingAllocationNode; n; n = n->pNext) {
        const std::string name = n->ObjectNameA ? n->ObjectNameA : Narrow(n->ObjectNameW);
        w.Printf("  Existing: %-16s %s\r\n", AllocationTypeName(n->AllocationType), name.empty() ? "(unnamed)" : name.c_str());
      }
      for (const D3D12_DRED_ALLOCATION_NODE* n = pf.pHeadRecentFreedAllocationNode; n; n = n->pNext) {
        const std::string name = n->ObjectNameA ? n->ObjectNameA : Narrow(n->ObjectNameW);
        w.Printf("  RecentFreed: %-13s %s\r\n", AllocationTypeName(n->AllocationType), name.empty() ? "(unnamed)" : name.c_str());
      }
    }
    w.Line();
  }

#include "Validation.h"
  thread_local bool overlayDetected;
  thread_local char detectedOverlays[512];

  bool IsSystemFolder(const std::string& lowerPath) {
    return lowerPath.find("\\windows\\system32\\") != std::string::npos ||
           lowerPath.find("\\windows\\syswow64\\") != std::string::npos ||
           lowerPath.find("\\windows\\winsxs\\") != std::string::npos;
  }

  bool IsOverlayName(const std::string& lowerName, const std::string& lowerPath) {
    if ((lowerName == "d3d12.dll" || lowerName == "dxgi.dll" || lowerName == "d3d12core.dll") && !IsSystemFolder(lowerPath))
      return true;
    const char* patterns[] = {
        "rtsshooks", "rivatuner", "gameoverlayrenderer", "discordhook", "reshade", "nvspcap", "nvcamera",
        "graphics-hook", "nahimic", "sonicstudio", "fraps", "bdcam", "owexplorer", "overwolf", "bandicam",
        "dxvk", "vkd3d", "dgvoodoo", "specialk", "action_x86", "dxtory", "msi_afterburner", "k_fps", "playclaw",
    };
    for (const char* p : patterns) {
      if (lowerName.find(p) != std::string::npos) return true;
    }
    return false;
  }

  void WriteModules(Writer& w) {
    overlayDetected = false;
    detectedOverlays[0] = 0;
    std::vector<std::string> overlays;
    w.Line("--- Loaded Modules ---");
    HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPMODULE, GetCurrentProcessId());
    if (snap == INVALID_HANDLE_VALUE) {
      w.Line("(CreateToolhelp32Snapshot failed)");
      w.Line();
      return;
    }
    MODULEENTRY32W me = {};
    me.dwSize = sizeof(me);
    if (Module32FirstW(snap, &me)) {
      do {
        const std::string name = Narrow(me.szModule);
        const std::string path = Narrow(me.szExePath);
        const std::string lowerName = LowerAscii(name);
        const std::string lowerPath = LowerAscii(path);
        char ver[64];
        FormatFileVersion(me.szExePath, ver, sizeof(ver));
        const bool suspect = IsOverlayName(lowerName, lowerPath);
        if (suspect) overlays.push_back(name + " (" + path + ")");
        w.Printf("  %p  size=0x%07lX  ver=%-18s %s%s\r\n", me.modBaseAddr, me.modBaseSize, ver, path.c_str(),
                 suspect ? "  [HOOK/OVERLAY]" : "");
      } while (Module32NextW(snap, &me));
    }
    CloseHandle(snap);
    w.Line();
    if (!overlays.empty()) {
      overlayDetected = true;
      w.Line("--- Detected Hook / Overlay / Wrapper DLLs ---");
      std::size_t pos = 0;
      for (const auto& item : overlays) {
        w.Printf("  - %s\r\n", item.c_str());
        if (pos + item.size() + 3 < sizeof(detectedOverlays)) {
          if (pos) {
            detectedOverlays[pos++] = ',';
            detectedOverlays[pos++] = ' ';
          }
          std::memcpy(detectedOverlays + pos, item.c_str(), item.size());
          pos += item.size();
          detectedOverlays[pos] = '\0';
        }
      }
      w.Line();
    }
  }

  void WritePluginStatus(Writer& w) {
    w.Line("--- Plugin Status ---");
    wchar_t path[MAX_PATH] = {};
    _snwprintf_s(path, _TRUNCATE, L"%splugins\\status.txt", g_state.exeDir);
    HANDLE file = CreateFileW(path, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING,
                              FILE_ATTRIBUTE_NORMAL, nullptr);
    if (file == INVALID_HANDLE_VALUE) {
      if (g_state.host && g_state.host->PluginStatus) {
        if (const char* status = g_state.host->PluginStatus()) w.Raw(status, std::strlen(status));
      } else {
        w.Line("(plugins\\status.txt unavailable)");
      }
      w.Line();
      return;
    }
    char buffer[4096];
    DWORD read = 0;
    while (ReadFile(file, buffer, sizeof(buffer), &read, nullptr) && read > 0) {
      w.Raw(buffer, read);
    }
    CloseHandle(file);
    w.Line();
  }

  void WriteHints(Writer& w, const char* trigger, HRESULT hr) {
    w.Line("--- Suggested Next Steps ---");
    if (overlayDetected) {
      w.Printf("- Disable detected overlay/hook/wrapper DLL(s) and retest: %s\r\n", detectedOverlays);
    }
    if (g_state.infoQueueHadError) {
      w.Line("- The Direct3D 12 debug layer reported ERROR/CORRUPTION messages above; attach this report to the bug.");
    } else if (!g_state.settings.debugLayer) {
      w.Line("- Try enabling DebugLayer in DX12Diagnostics (requires Windows Graphics Tools) to catch invalid API calls.");
    }
    if (std::strcmp(trigger, "InitFailed") == 0) {
      w.Printf("- Initialization failed with 0x%08X (%s); check the exact stage in Where/Breadcrumbs.\r\n",
               unsigned(hr), HResultName(hr));
      if (hr == DXGI_ERROR_SDK_COMPONENT_MISSING) {
        w.Line("- DebugLayer requires Windows optional feature 'Graphics Tools'. Disable DebugLayer and retry.");
      }
    }
    if (std::strcmp(trigger, "DeviceLost") == 0 && !g_state.settings.enableDred) {
      w.Line("- Enable EnableDred=true in DX12Diagnostics to capture the exact faulting GPU command and resource.");
    }
    if (TryAcquireSRWLockShared(&historyLock)) {
      const char* last = lifecycle.count ? lifecycle.entries[(lifecycle.count - 1) % std::size(lifecycle.entries)].name : nullptr;
      ReleaseSRWLockShared(&historyLock);
      if (last && std::strstr(last, "BuildPipeline")) {
        w.Line("- Last DX12 step was pipeline creation: try DisablePsoCache=true and/or DisableFastDrawing=true.");
      } else if (last && std::strstr(last, "SwapChain")) {
        w.Line("- Last DX12 step was swap chain creation/resize: try DisableDirectSwapChain=true.");
      }
    }
    w.Line("- Try toggling DisableFastDrawing, DisablePsoCache, DisableDirectSwapChain, or DisableTableReuse one by one.");
    w.Line("- Send this report (and any matching .dmp file) along with RoPluginHost.log.");
    w.Line();
  }

  DWORD faultThread;
  void WriteStackTrace(Writer& w, CONTEXT* context, HANDLE thread) {
    if (!context) return;
    w.Line("--- Registers (x86) ---");
    w.Printf("EAX=%08lX EBX=%08lX ECX=%08lX EDX=%08lX\r\n", context->Eax, context->Ebx, context->Ecx, context->Edx);
    w.Printf("ESI=%08lX EDI=%08lX EBP=%08lX ESP=%08lX\r\n", context->Esi, context->Edi, context->Ebp, context->Esp);
    w.Printf("EIP=%08lX EFLAGS=%08lX\r\n\r\n", context->Eip, context->EFlags);

    w.Line("--- Call Stack ---");
    g_state.dbgHelp.Load();
    HANDLE process = GetCurrentProcess();

    bool symInit = false;
    if (g_state.dbgHelp.symInitialize && g_state.dbgHelp.stackWalk64) {
      symInit = g_state.dbgHelp.symInitialize(process, nullptr, TRUE) != FALSE;
      CONTEXT copy = *context;
      STACKFRAME64 frame = {};
      frame.AddrPC.Offset = copy.Eip;
      frame.AddrPC.Mode = AddrModeFlat;
      frame.AddrFrame.Offset = copy.Ebp;
      frame.AddrFrame.Mode = AddrModeFlat;
      frame.AddrStack.Offset = copy.Esp;
      frame.AddrStack.Mode = AddrModeFlat;
      for (int i = 0; i < 64; ++i) {
        if (!g_state.dbgHelp.stackWalk64(IMAGE_FILE_MACHINE_I386, process, thread, &frame, &copy, nullptr,
                                         g_state.dbgHelp.symFunctionTableAccess64,
                                         g_state.dbgHelp.symGetModuleBase64, nullptr)) {
          break;
        }
        if (frame.AddrPC.Offset == 0) break;
        const DWORD64 addr = frame.AddrPC.Offset;
        HMODULE mod = nullptr;
        char modName[MAX_PATH] = "?";
        DWORD64 offset = addr;
        if (GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                               reinterpret_cast<LPCWSTR>(uintptr_t(addr)), &mod) &&
            mod) {
          wchar_t modPath[MAX_PATH] = {};
          if (GetModuleFileNameW(mod, modPath, MAX_PATH)) {
            const wchar_t* base = std::wcsrchr(modPath, L'\\');
            std::snprintf(modName, sizeof(modName), "%s", Narrow(base ? base + 1 : modPath).c_str());
          }
          offset = addr - reinterpret_cast<uintptr_t>(mod);
        }
        char symBuf[sizeof(SYMBOL_INFO) + 256] = {};
        auto* sym = reinterpret_cast<SYMBOL_INFO*>(symBuf);
        sym->SizeOfStruct = sizeof(SYMBOL_INFO);
        sym->MaxNameLen = 255;
        DWORD64 disp = 0;
        if (symInit && g_state.dbgHelp.symFromAddr && g_state.dbgHelp.symFromAddr(process, addr, &disp, sym)) {
          IMAGEHLP_LINE64 line = {};
          line.SizeOfStruct = sizeof(line);
          DWORD lineDisp = 0;
          if (g_state.dbgHelp.symGetLineFromAddr64 &&
              g_state.dbgHelp.symGetLineFromAddr64(process, addr, &lineDisp, &line)) {
            w.Printf("  #%02d 0x%08llX %s+0x%llX  %s+0x%llX  (%s:%lu)\r\n",
                     i, addr, modName, offset, sym->Name, disp, line.FileName, line.LineNumber);
          } else {
            w.Printf("  #%02d 0x%08llX %s+0x%llX  %s+0x%llX\r\n", i, addr, modName, offset, sym->Name, disp);
          }
        } else {
          w.Printf("  #%02d 0x%08llX %s+0x%llX\r\n", i, addr, modName, offset);
        }
      }
      if (symInit && g_state.dbgHelp.symCleanup) g_state.dbgHelp.symCleanup(process);
    } else {
      w.Line("  (dbghelp.dll unavailable)");
    }
    w.Line();
  }

  void WriteThreads(Writer& w, EXCEPTION_POINTERS* ep) {
    HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPTHREAD, 0);
    if (snap == INVALID_HANDLE_VALUE) { w.Line("Thread snapshot unavailable"); return; }
    THREADENTRY32 item = {};
    item.dwSize = sizeof(item);
    for (BOOL more = Thread32First(snap, &item); more; more = Thread32Next(snap, &item)) {
      if (item.th32OwnerProcessID != GetCurrentProcessId() || item.th32ThreadID == GetCurrentThreadId()) continue;
      const bool fault = ep && item.th32ThreadID == faultThread;
      w.Printf("Thread %lu%s\r\n", item.th32ThreadID, fault ? " (fault)" : "");
      HANDLE thread = OpenThread(THREAD_GET_CONTEXT | THREAD_SUSPEND_RESUME | THREAD_QUERY_INFORMATION, FALSE, item.th32ThreadID);
      if (!thread) { w.Line("Thread unavailable"); continue; }
      CONTEXT ctx = {};
      ctx.ContextFlags = CONTEXT_FULL;
      bool valid = fault;
      if (fault) ctx = *ep->ContextRecord;
      else if (SuspendThread(thread) != DWORD(-1)) {
        valid = GetThreadContext(thread, &ctx) != FALSE;
        ResumeThread(thread);  // Never run DbgHelp or allocate with a suspended thread.
      }
      if (valid) WriteStackTrace(w, &ctx, thread);
      else w.Line("Context unavailable");
      CloseHandle(thread);
    }
    CloseHandle(snap);
  }

  void ReportError(const wchar_t* path, DWORD error) {
    g_state.host->Log("%s: write failed (%lu): %s", kName, error, Narrow(path).c_str());
  }
  void LogPath(const char*, const wchar_t*);

  void WriteFullReport(const wchar_t* path, const char* trigger, HRESULT hr, const char* where,
                       EXCEPTION_POINTERS* ep, bool tryLockDevice) {
    HANDLE file = CreateFileW(path, GENERIC_WRITE, FILE_SHARE_READ, nullptr, CREATE_NEW, FILE_ATTRIBUTE_NORMAL,
                              nullptr);
    if (file == INVALID_HANDLE_VALUE) { ReportError(path, GetLastError()); return; }
    Writer w(file);
    WriteHeader(w, trigger, hr, where);
    if (ep && ep->ExceptionRecord && ep->ExceptionRecord->ExceptionCode != 0) {
      const EXCEPTION_RECORD* rec = ep->ExceptionRecord;
      w.Line("--- Exception ---");
      w.Printf("Code: 0x%08lX (%s)  Flags: 0x%08lX  Address: %p\r\n",
               rec->ExceptionCode, ExceptionName(rec->ExceptionCode), rec->ExceptionFlags, rec->ExceptionAddress);
      if ((rec->ExceptionCode == EXCEPTION_ACCESS_VIOLATION || rec->ExceptionCode == EXCEPTION_IN_PAGE_ERROR) &&
          rec->NumberParameters >= 2) {
        const char* op = rec->ExceptionInformation[0] == 0 ? "READ"
                       : rec->ExceptionInformation[0] == 1 ? "WRITE"
                       : rec->ExceptionInformation[0] == 8 ? "EXEC"
                                                           : "ACCESS";
        w.Printf("Operation: %s at 0x%08lX\r\n", op, static_cast<unsigned long>(rec->ExceptionInformation[1]));
      }
      w.Line();
    }
    WriteBreadcrumbs(w);
    if (tryLockDevice) {
      // A hung or faulting thread may own driver locks. Use the cached messages and the session inventory.
      WriteValidation(w);
      WriteThreads(w, ep);
    } else {
      AcquireSRWLockShared(&g_state.deviceLock);
      auto* dev = g_state.device;
      auto* fac = g_state.factory;
      WriteSystemInfo(w);
      WriteAdapters(w, fac);
      WriteDeviceDetails(w, dev, fac);
      if (dev) {
        WriteInfoQueue(w, dev, true);
        if (g_state.deviceLostSeen || FAILED(hr)) WriteDred(w, dev);
      }
      ReleaseSRWLockShared(&g_state.deviceLock);
    }

    WriteModules(w);
    WritePluginStatus(w);
    WriteHints(w, trigger, hr);
    if (!CloseHandle(file) && !w.error) w.error = GetLastError();
    if (w.error) ReportError(path, w.error);
    else LogPath(trigger, path);
  }

  void LogPath(const char* label, const wchar_t* path) {
    if (g_state.host && g_state.host->Log) {
      g_state.host->Log("%s: %s written to %s", kName, label, Narrow(path).c_str());
    }
  }

#include "Capture.h"

  void OnInitializing(ID3D12Device* device, IDXGIFactory4* factory, void*) {
    AcquireSRWLockExclusive(&g_state.deviceLock);
    g_state.factory = factory;
    g_state.device = device;
    g_state.deviceLostSeen = false;
    if (device) StartValidation(device);
    ReleaseSRWLockExclusive(&g_state.deviceLock);
  }

  void OnStage(const char* name, unsigned code, unsigned long long value, void*) {
    RecordBreadcrumb(name, code, value);
  }

  void OnInitFailed(const char* stage, long hr, void*) {
    RecordBreadcrumb(stage ? stage : "InitFailed", unsigned(hr), 0);
    wchar_t path[MAX_PATH] = {};
    MakeReportPath(path, MAX_PATH, L"init-failed", L"txt");
    WriteFullReport(path, "InitFailed", HRESULT(hr), stage, nullptr, false);

  }

  void OnDeviceReady(ID3D12Device* device, IDXGIFactory4* factory, IDXGISwapChain3* swapChain,
                     const RendererDX12DeviceInfo* info, void*) {
    AcquireSRWLockExclusive(&g_state.deviceLock);
    g_state.device = device;
    g_state.factory = factory;
    g_state.swapChain = swapChain;
    g_state.deviceLostSeen = false;
    if (info) {
      g_state.deviceInfo = *info;
      std::snprintf(g_state.displayDevice, sizeof(g_state.displayDevice), "%s",
                    info->displayDevice ? info->displayDevice : "");
      g_state.hasDeviceInfo = true;
    }
    ReleaseSRWLockExclusive(&g_state.deviceLock);
    RecordBreadcrumb("DeviceReady", info ? info->flags : 0, info ? ((UINT64(info->width) << 32) | info->height) : 0);

    wchar_t path[MAX_PATH] = {};
    MakeReportPath(path, MAX_PATH, L"session", L"txt");
    WriteFullReport(path, "DeviceReady", S_OK, "Initialize", nullptr, false);

  }

  void OnDeviceLost(ID3D12Device* device, const char* where, long hr, void*) {
    AcquireSRWLockExclusive(&g_state.deviceLock);
    g_state.device = device;
    g_state.deviceLostSeen = true;
    ReleaseSRWLockExclusive(&g_state.deviceLock);
    RecordBreadcrumb(where ? where : "DeviceLost", unsigned(hr), 0);

    wchar_t path[MAX_PATH] = {};
    MakeReportPath(path, MAX_PATH, L"device-lost", L"txt");
    WriteFullReport(path, "DeviceLost", HRESULT(hr), where, nullptr, false);

  }

  void OnDeviceClosing(ID3D12Device* device, void*) {
    if (device && g_state.settings.live) {
      ComPtr<ID3D12DebugDevice> debug;
      if (SUCCEEDED(device->QueryInterface(IID_PPV_ARGS(&debug)))) {
        const HRESULT result = debug->ReportLiveDeviceObjects(D3D12_RLDO_FLAGS(D3D12_RLDO_DETAIL | D3D12_RLDO_IGNORE_INTERNAL));
        RecordBreadcrumb("LiveObjects", unsigned(result), 0);
      } else RecordBreadcrumb("LiveObjects:unavailable", 0, 0);
    }
    if (device && g_state.settings.debugLayer) {
      wchar_t path[MAX_PATH] = {};
      MakeReportPath(path, MAX_PATH, L"closing", L"txt");
      WriteFullReport(path, "DeviceClosing", S_OK, "Close", nullptr, false);
    }
    AcquireSRWLockExclusive(&g_state.deviceLock);
    if (g_state.device == device) {
      StopValidation();
      g_state.device = nullptr;
      g_state.factory = nullptr;
      g_state.swapChain = nullptr;
      g_state.hasDeviceInfo = false;
    }
    ReleaseSRWLockExclusive(&g_state.deviceLock);
  }


  void ApplyEnvToggle(bool enabled, const char* name, const char* value, const char* label) {
    if (!enabled) return;
    if (!SetEnvironmentVariableA(name, value)) {
      g_state.host->Log("%s: cannot set %s (%lu)", kName, name, GetLastError());
      return;
    }
    g_state.host->Log("%s: %s (%s=%s)", kName, label, name, value);
  }
}

RO_PLUGIN_EXPORT bool RoPlugin_Init(const RoHostApi* host) {
  g_state.host = host;
  g_state.startTick = GetTickCount64();


  if (host->version >= 6 && host->SettingBool) {
    g_state.settings.enableDred = host->SettingBool(kName, "EnableDred");
    g_state.settings.debugLayer = host->SettingBool(kName, "DebugLayer");
    g_state.settings.writeMiniDump = host->SettingBool(kName, "WriteMiniDump");
    g_state.settings.disablePsoCache = host->SettingBool(kName, "DisablePsoCache");
    g_state.settings.disableFastDrawing = host->SettingBool(kName, "DisableFastDrawing");
    g_state.settings.disableDirectSwapChain = host->SettingBool(kName, "DisableDirectSwapChain");
    g_state.settings.disableTableReuse = host->SettingBool(kName, "DisableTableReuse");
    auto& s = g_state.settings;
    s.gpuValidation = host->SettingBool(kName, "GpuBasedValidation");
    s.syncValidation = host->SettingBool(kName, "SynchronizedQueueValidation");
    s.contexts = host->SettingBool(kName, "EnableDredContexts");
    s.live = host->SettingBool(kName, "ReportLiveObjects");
    s.track = host->SettingBool(kName, "TrackResourceLifetime");
    s.watchdog = host->SettingBool(kName, "HangWatchdog");
    s.timeout = unsigned(host->SettingInt(kName, "HangTimeoutSeconds"));
    s.keep = unsigned(host->SettingInt(kName, "KeepSessions"));
    s.debugLayer |= s.gpuValidation || s.syncValidation || s.live;
    ApplyEnvToggle(s.gpuValidation, "RENDERERDX12_GPUVALIDATION", "1", "GPU validation requested");
    ApplyEnvToggle(s.syncValidation, "RENDERERDX12_SYNCVALIDATION", "1", "queue validation requested");
    ApplyEnvToggle(host->SettingBool(kName, "DisableEarlySubmit"), "RENDERERDX12_EARLYSUBMIT", "0", "early submit disabled");
    ApplyEnvToggle(host->SettingBool(kName, "EnableGpuTiming"), "RENDERERDX12_GPUTIME", "1", "GPU timing requested");
    ApplyEnvToggle(host->SettingBool(kName, "EnableRendererStats"), "RENDERERDX12_STATS", "1", "renderer statistics requested");
    ApplyEnvToggle(host->SettingBool(kName, "Offscreen"), "RENDERERDX12_OFFSCREEN", "1", "presentation disabled");
    const int group = int(host->SettingInt(kName, "SubmissionGroup"));
    const char value[] = {char('0' + group), 0};
    ApplyEnvToggle(group != 0, "RENDERERDX12_GROUP", value, "submission group requested");
  }
  if (!InitPaths()) {
    host->Log("%s: unable to create report session (%lu)", kName, GetLastError());
    return false;
  }

  ApplyEnvToggle(g_state.settings.enableDred, "RENDERERDX12_DRED", "1", "DRED enabled");
  ApplyEnvToggle(g_state.settings.debugLayer, "RENDERERDX12_DEBUG", "1", "D3D12 debug layer enabled");
  ApplyEnvToggle(g_state.settings.disablePsoCache, "RENDERERDX12_PSOCACHE", "0", "pipeline cache disabled");
  ApplyEnvToggle(g_state.settings.disableFastDrawing, "RENDERERDX12_FAST", "0", "fast sprite drawing disabled");
  ApplyEnvToggle(g_state.settings.disableDirectSwapChain, "RENDERERDX12_DIRECT", "0", "direct swap chain disabled");
  ApplyEnvToggle(g_state.settings.disableTableReuse, "RENDERERDX12_TABLES", "0", "descriptor table reuse disabled");

  static const RendererDX12DiagnosticSink sink = {
      sizeof(RendererDX12DiagnosticSink),
      2,
      &OnStage,
      &OnInitFailed,
      &OnDeviceReady,
      &OnDeviceLost,
      &OnDeviceClosing,
      &OnInitializing,
      g_state.settings.track,
      g_state.settings.enableDred && g_state.settings.contexts,
  };
  if (!RendererDX12_SetDiagnosticSink(&sink, nullptr)) {
    host->Log("%s: RendererDX12 rejected diagnostic sink", kName);
    return false;
  }

  if (!StartReporting(host)) {
    RendererDX12_SetDiagnosticSink(nullptr, nullptr);
    host->Log("%s: unable to start crash reporting", kName);
    return false;
  }

  host->Log("%s: ready; reports will be written to %s", kName, Narrow(g_state.reportDir).c_str());
  return true;
}
