#ifndef RAGEXE_PLUGIN_RENDERERDX12_PSOCACHEDX12_H
#define RAGEXE_PLUGIN_RENDERERDX12_PSOCACHEDX12_H

#include <d3d12.h>
#include <dxgi1_4.h>
#include <wrl/client.h>

#include <cstdint>
#include <memory>
#include <string>
#include <unordered_map>
#include <vector>

// Persistent pipeline cache: the driver's own compiled pipelines (ID3D12PipelineState::GetCachedBlob), saved next to
// the plugin as RendererDX12.psocache and handed back through D3D12_GRAPHICS_PIPELINE_STATE_DESC::CachedPSO.
// The file is keyed by adapter (vendor, device, subsystem, revision), user-mode driver version and a hash of the
// shaders and root signature layout; any mismatch discards it whole. A blob the driver refuses is dropped alone.
// Only Close writes the file; the draw path only looks up memory. RENDERERDX12_PSOCACHE=0 turns it off.
class PsoCacheDX12 {
public:
  // Saved in the cache file (Id): the values stay fixed.
  enum class Kind : std::uint8_t { Classic = 0, Sprite = 2, Billboard = 3 };

  // Reads the file when its identity matches the device, driver and shaders.
  void Open(ID3D12Device* device, IDXGIFactory4* factory, std::uint64_t shaderHash);
  bool Enabled() const { return m_enabled; }

  // The driver blob saved for the pipeline, or an empty one.
  D3D12_CACHED_PIPELINE_STATE Blob(Kind kind, std::uint32_t key) const;
  // The pipeline was built: keeps its driver blob (when not loaded from the file) and marks it used this session.
  void Built(Kind kind, std::uint32_t key, ID3D12PipelineState* pipeline, bool fromBlob);
  // The driver refused the saved blob (another driver or GPU state): it is dropped and rewritten on Close.
  void Reject(Kind kind, std::uint32_t key);

  struct Observed {
    Kind kind;
    std::uint32_t key;
  };
  // The keys of earlier sessions, most often used first, at most `limit`.
  std::vector<Observed> PrewarmKeys(std::size_t limit) const;
  // A pipeline built ahead of use (prewarming). Take hands it out once and marks it used this session.
  void Warm(Kind kind, std::uint32_t key, Microsoft::WRL::ComPtr<ID3D12PipelineState> pipeline);
  Microsoft::WRL::ComPtr<ID3D12PipelineState> Take(Kind kind, std::uint32_t key);

  // Writes the file when anything changed, then forgets everything (warm pipelines included).
  void Close();

private:
  struct Entry {
    const void* data = nullptr;  // into m_file, or m_owned
    std::size_t size = 0;
    Microsoft::WRL::ComPtr<ID3DBlob> owned;
    Microsoft::WRL::ComPtr<ID3D12PipelineState> warm;
    std::uint32_t sessions = 0;  // sessions that used it
    std::uint32_t last = 0;      // the last such session
  };
  static std::uint64_t Id(Kind kind, std::uint32_t key) { return std::uint64_t(kind) << 32 | key; }
  bool Load();
  void MarkUsed(Entry& entry);

  bool m_enabled = false;
  bool m_dirty = false;
  std::wstring m_path;
  struct Identity {
    std::uint32_t vendor, device, subsystem, revision;
    std::uint64_t driver, shaders;
  } m_identity = {};
  std::uint32_t m_session = 0;  // this session's number, one past the file's
  std::unique_ptr<std::uint8_t[]> m_file;
  std::unordered_map<std::uint64_t, Entry> m_entries;
};

#endif
