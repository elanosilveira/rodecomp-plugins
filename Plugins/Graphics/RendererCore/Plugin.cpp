// Plugin backends share DX9's output identities. The game file keeps DX9 for those backends
// so removing RendererCore leaves a usable configuration.
#include "RoPlugin.h"

#include "RendererCoreApi.h"
#include "RenderSystem.h"
#include "Renderer.h"
#include "FrameStats.h"
#include "Contents/Actors/RenderObject.h"
#include "UI/Window/UIWindowMgr.h"
#include <d3d9.h>

#include "Client/Session/Session.h"
#include "File/File.h"
#include "Render/DX7/RenderSystemDX7.h"
#include "Render/DX9/RenderSystemDX9.h"
#include "Render/DeviceContext/DCSurface.h"
#include "Render/Device/DisplayMode.h"
#include "Render/Device/DeviceSelection.h"
#include "Render/Device/RenderAdapter.h"
#include "Render/Device/RenderBackends.h"
#include "Script/LuaScript.h"
#include "UI/Buttons/UIRadioButton.h"
#include "UI/Events/UIRoulletteWnd.h"
#include "UI/GameSettings/GameSettingsUI.h"
#include "UI/Lists/UIVScrollBar.h"
#include "UI/Window/UIControl.h"

#include <cstdarg>
#include <cstdio>
#include <cstring>
#include <cstdlib>
#include <cwchar>
#include <new>

namespace {
  const RoHostApi* g_host;

  constexpr const char* kName = "RendererCore";
  constexpr const char* kBackendKey = "RENDERSYSTEM";

  struct Registration {
    const char* label;
    RenderDevice* (*create)();
  };
  Registration g_backends[BackendVulkan + 1]{};

  bool Registered(int backend) {
    return IsPluginBackend(backend) && g_backends[backend].create;
  }

  bool IsDX9Family(int backend) {
    return backend == 2 || IsPluginBackend(backend);
  }

  int ResolveBackend(int backend) {
    if (backend == 0) return g_session.DefaultRenderBackend() == 1 ? 1 : 2;
    return IsPluginBackend(backend) && !Registered(backend) ? 2 : backend;
  }

  bool ConfigPath(wchar_t (&path)[MAX_PATH], const wchar_t* name) {
    HMODULE self = nullptr;
    if (!GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                            reinterpret_cast<LPCWSTR>(&ConfigPath), &self)) return false;
    const DWORD length = GetModuleFileNameW(self, path, MAX_PATH);
    if (!length || length >= MAX_PATH) return false;
    wchar_t* file = std::wcsrchr(path, L'\\');
    if (!file) return false;
    ++file;
    const size_t capacity = path + MAX_PATH - file;
    return std::wcslen(name) < capacity && wcscpy_s(file, capacity, name) == 0;
  }

  void SaveBackend(int backend) {
    wchar_t path[MAX_PATH];
    if (!ConfigPath(path, L"RendererCore.ini")) return;
    wchar_t value[12];
    _itow_s(backend, value, 10);
    WritePrivateProfileStringW(L"RendererCore", L"RENDERSYSTEM", value, path);
  }

  int LoadBackend(int stock) {
    wchar_t path[MAX_PATH];
    if (!ConfigPath(path, L"RendererCore.ini")) return stock;
    int saved = GetPrivateProfileIntW(L"RendererCore", L"RENDERSYSTEM", -1, path);
    // An explicit stock ID also marks migration complete. Never resurrect an old plugin choice.
    if (saved == -1) {
      saved = stock;
      if (stock == 2 && ConfigPath(path, L"RendererDX12.ini")) {
        const int legacy = GetPrivateProfileIntW(L"RendererDX12", L"RENDERSYSTEM", 0, path);
        if (IsPluginBackend(legacy)) saved = legacy;
      }
      SaveBackend(saved);
    }
    return stock == 2 && Registered(saved) ? saved : ResolveBackend(stock);
  }

  std::vector<RenderBackend> AvailableBackends() {
    std::vector<RenderBackend> backends;
    backends.reserve(BackendVulkan);
    backends.push_back({1, "DirectX 7"});
    backends.push_back({2, "DirectX 9"});
    for (int id = BackendDX12; id <= BackendVulkan; ++id) {
      if (Registered(id)) backends.push_back({id, g_backends[id].label});
    }
    return backends;
  }

  std::vector<RenderAdapter> AvailableAdapters(int backend) {
    if (backend == 1) return EnumerateAdaptersDX7();
    if (backend == 2) return EnumerateAdaptersDX9();
    if (!Registered(backend)) return {};
    auto adapters = EnumerateAdaptersDX9();
    for (RenderAdapter& adapter : adapters) adapter.backend = backend;
    return adapters;
  }

  std::vector<DisplayMode> AvailableModes(int backend, unsigned deviceIndex) {
    if (backend == 1) return EnumerateDisplayModesDX7(deviceIndex);
    if (backend == 2 || Registered(backend)) return EnumerateDisplayModesDX9(deviceIndex);
    return {};
  }

  RenderAdapter SelectedAdapter() {
    RenderAdapter selected{};
    selected.backend = ResolveBackend(g_configuredRenderBackend);
    if (selected.backend == 1) {
      std::memcpy(&selected.drawGuid, g_guidDriver, sizeof(GUID));
      std::memcpy(&selected.renderGuid, g_guidDevice, sizeof(GUID));
    } else if (IsDX9Family(selected.backend)) {
      selected.deviceGuid = g_configuredDeviceGuid;
      selected.deviceName = g_configuredDeviceName;
    }
    return selected;
  }

  struct AdapterHook : RenderAdapter {
    bool Matches(const RenderAdapter& selected) const {
      if (this->backend == 1 && selected.backend == 1) {
        return std::memcmp(&this->drawGuid, &selected.drawGuid, sizeof(GUID)) == 0 &&
               std::memcmp(&this->renderGuid, &selected.renderGuid, sizeof(GUID)) == 0;
      }
      return IsDX9Family(this->backend) && IsDX9Family(selected.backend) &&
             std::memcmp(&this->deviceGuid, &selected.deviceGuid, sizeof(GUID)) == 0 && this->deviceName == selected.deviceName;
    }
  };

  struct HolderHook : RenderSystemHolder {
    HRESULT Initialize(int backend, HWND window) {
      if (this->system != nullptr) {
        return 0x8000000e;
      }

      backend = ResolveBackend(backend);
      if (Registered(backend)) {
        const Registration& entry = g_backends[backend];
        HRESULT result = E_OUTOFMEMORY;
        if (RenderDevice* device = entry.create()) {
          device->fastEnabled = g_fastGeometry;
          auto* renderer = new (std::nothrow) PluginRenderSystem(backend, device);
          if (renderer) {
            result = renderer->Initialize(window);
            if (SUCCEEDED(result)) {
              g_host->Log("%s: using %s", kName, entry.label);
              this->system = renderer;
              return result;
            }
            delete renderer;
          } else {
            delete device;
          }
        }
        g_host->Log("%s: %s initialization failed (0x%08X), using DirectX 9", kName, entry.label, static_cast<unsigned>(result));
        backend = 2;
      }
      if (backend == 1) this->system = new CRenderSystemDX7();
      else if (backend == 2) this->system = new CRenderSystemDX9();
      else return E_INVALIDARG;
      return this->system->Initialize(window);
    }
  };

  struct SettingsHook : CUIGameSettingsUI {
    void UpdateApplyButton() {
      GameSettingsUI::CUIGraphicsPage* page = this->m_graphicsPage;
      // After ApplySettings, m_adapter is the applied adapter; store it as ApplySettings does for backend 2.
      if (IsPluginBackend(g_configuredRenderBackend) && page->m_graphicsApi->m_backend == g_configuredRenderBackend) {
        const RenderAdapter& adapter = page->m_graphics->m_adapter;
        g_configuredDeviceGuid = adapter.deviceGuid;
        strncpy_s(g_configuredDeviceName, sizeof(g_configuredDeviceName), adapter.deviceName.c_str(), _TRUNCATE);
      }

      const bool visible = this->m_tab->current && this->m_tab->current->geometry.id == 3 &&
                           (page->IsModified() || page->m_spriteDetailLevel->m_slider->position != g_effectDetailLevel ||
                            page->m_textureDetailLevel->m_slider->position != g_textureDetailLevel ||
                            page->m_trilinear->m_onButton->checked != static_cast<bool>(g_textureFiltering));
      this->m_applyButton->Show(visible);
    }
  };

  struct SessionHook : CSession {
    int GetOptionInteger(const char* key, int fallback) {
      int value = -1;
      this->m_hotkeyScript->Call("l_GetOptionValue", "s>d", key, &value);
      if (value == -1) value = fallback;
      return std::strcmp(key, kBackendKey) == 0 ? LoadBackend(value) : value;
    }

    void WriteOptionInteger(CFile& file, const char* key, int value) {
      if (std::strcmp(key, kBackendKey) == 0) {
        SaveBackend(value);
        if (IsPluginBackend(value)) value = 2;
      }
      char line[200];
      const int length = std::snprintf(line, sizeof(line), "OptionInfoList[\"%s\"] = %d\r\n", key, value);
      file.Write(line, static_cast<unsigned>(length));
    }
  };

  template <class Function>
  void* FunctionAddress(Function* function) {
    return reinterpret_cast<void*>(function);
  }
}

void LogRenderer(const char* format, ...) {
  char message[1024];
  va_list args;
  va_start(args, format);
  std::vsnprintf(message, sizeof(message), format, args);
  va_end(args);
  g_host->Log("%s", message);
}

extern "C" RENDERERCORE_API bool RendererCore_Register(int id, const char* label, RenderDevice* (*create)()) {
  if (!IsPluginBackend(id) || Registered(id) || !label || !*label || !create) return false;
  g_backends[id] = {label, create};
  return true;
}

extern "C" RENDERERCORE_API long RendererCore_Resize(CRenderSystemBase* system, unsigned width, unsigned height, bool fullscreen) {
  if (!system || !Registered(system->Backend())) return E_INVALIDARG;
  return static_cast<PluginRenderSystem*>(system)->Resize(width, height, fullscreen);
}

namespace {
  void (CRenderObject::*drawSprite)(int, bool, float);
  void (UIWindowMgr::*drawWindows)();
  struct SpriteTimer : CRenderObject {
    void TimedSprite(int matrix, bool seasonal, float offset) {
      BuildTimer timer(RendererBuildSprite);
      (this->*drawSprite)(matrix, seasonal, offset);
    }
  };
  struct WindowTimer : UIWindowMgr {
    void TimedWindows() {
      BuildTimer timer(RendererBuildUi);
      (this->*drawWindows)();
    }
  };
}

RO_PLUGIN_EXPORT bool RoPlugin_Init(const RoHostApi* host) {
  g_host = host;
  if (host->version >= 2 && host->PluginVersion("PerfMonitor")) {
    if (!ro::Hook(host, &CRenderObject::DrawSprite, &SpriteTimer::TimedSprite, drawSprite, kName) ||
        !ro::Hook(host, &UIWindowMgr::DrawWindows, &WindowTimer::TimedWindows, drawWindows, kName)) return false;
  }
  g_fastGeometry = host->version >= 6 && host->SettingBool(kName, "FastGeometry");
  if (g_fastGeometry) {
    if (!InstallSpatialCache(host)) return false;
    host->Log("%s: sprite batching and view culling cache enabled", kName);
  }
  return host->Replace(FunctionAddress(&EnumerateRenderBackends), FunctionAddress(&AvailableBackends), kName) &&
         host->Replace(FunctionAddress(&EnumerateRenderAdapters), FunctionAddress(&AvailableAdapters), kName) &&
         host->Replace(FunctionAddress(&EnumerateDisplayModes), FunctionAddress(&AvailableModes), kName) &&
         host->Replace(FunctionAddress(&SelectedRenderAdapter), FunctionAddress(&SelectedAdapter), kName) &&
         host->Replace(ro::Address(&RenderAdapter::Matches), ro::Address(&AdapterHook::Matches), kName) &&
         host->Replace(ro::Address(&RenderSystemHolder::Initialize), ro::Address(&HolderHook::Initialize), kName) &&
         host->Replace(ro::Address(&CUIGameSettingsUI::UpdateApplyButton), ro::Address(&SettingsHook::UpdateApplyButton), kName) &&
         host->Replace(ro::Address(&CSession::GetOptionInteger), ro::Address(&SessionHook::GetOptionInteger), kName) &&
         host->Replace(ro::Address(&CSession::WriteOptionInteger), ro::Address(&SessionHook::WriteOptionInteger), kName);
}
