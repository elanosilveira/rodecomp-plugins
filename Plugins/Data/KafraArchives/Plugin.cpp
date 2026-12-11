// Every archive the game loads (PakRegistry::Add: data.grf, event.grf, GrfsEmbedded's list, /grf) becomes a
// CMemMapPakFile plus a CGPak, and every lookup goes through CGPak::Find and CGPak::Extract. A .kafra
// (github.com/giandotmp3/kafra) is handled one level below the registry, so it is one more archive to every other
// plugin and the usual rule holds: the archive added last wins.
// - CMemMapPakFile::Open: records the archive's path (the CGPak only gets the file). When a "<name>.grf" does not
//   exist and "<name>.kafra" does, opens that instead, so the game's own data.grf can be shipped as data.kafra.
// - CGPak::Open: a file starting with "KAFRA" is opened with the kafra crate (ffi/, a Rust static library) and
//   remembered against this CGPak (m_version 0). m_scratch is sized for its largest sealed entry.
// - CGPak::Find: looks the name up in the kafra index. The game's names are CP949 (lowercased, ASCII only), kafra's
//   UTF-8. The entry gets the rebuilt size, which ReadArchive allocates; a sealed entry also its GRF flags and stored
//   size, as the GRF's table would give them.
// - CGPak::Extract: rebuilds the file (pictures from JPEG XL, sounds from Opus, ...) into the game's buffer. A sealed
//   entry (GRF flags 0x80: encrypted with keys from the login server's reply) is kept by kafra as the GRF held it, and
//   goes to the game's own PakAuxiliary::Extract, as CGPak::Extract does for a GRF.
// - CGPak::ReadAuxiliary: gives PakRegistry::ApplyAuxiliary (called with the login server's reply) the GRF's
//   auxiliary block that kafra kept, so the archive's PakAuxiliary gets the sealed entries' keys.
// - CBitmapRes::DecodeJpeg: kafra gives a JPG back as a BMP, and the game picks its decoder by extension, so a
//   ".jpg" would go to ijl, which fails on a BMP and then reads pixels from the resource object itself. Data that
//   starts with "BM" goes to CBitmapRes::DecodeBitmap instead.
// - CBitmapRes::DecodeTga: kafra gives a TGA back top-down (descriptor bit 5) and run-length encoded. The game's
//   decoder ignores the origin and ends every row at a packet boundary, so it reads such a file past its end. The
//   game's own TGAs are never top-down; one that is gets decoded here, into the same BitmapImage.
// - CGPakUpdate::Open: at startup WinMain opens "data.grf " for its patch updater with OPEN_ALWAYS, which creates an
//   empty data.grf when only data.kafra exists; the empty GRF then crashes CGPak::Open. When the GRF is missing and
//   its .kafra exists, the detour skips the updater (a .kafra is not patched in place).
// Rebuilt pictures and sounds are not byte for byte Gravity's, so RagHash would reject them and close the game:
// AllowModifiedGrfs, a dependency, accepts them. Archives stay open until the game exits, as GRFs do.
#include "RoPlugin.h"

#include "Archive/GPak.h"
#include "Archive/PakAuxiliary.h"
#include "Archive/GPakUpdate.h"
#include "Archive/MemMapPakFile.h"
#include "Utility/Threading/NSyncObject.h"
#include "Resource/Bitmap/BitmapResource.h"

#include <windows.h>

#include <cstdint>
#include <cstring>
#include <string>
#include <algorithm>
#include <memory>
#include <unordered_map>
#include <vector>

extern "C" {
  struct Kafra;
  struct KafraEntry {
    std::uint32_t size;
    std::uint32_t storedSize;
    std::uint8_t sealedFlags;
  };
  Kafra* kafra_open(const char* path, std::size_t length, char* error, std::size_t capacity);
  std::uint32_t kafra_count(const Kafra* archive);
  bool kafra_find(const Kafra* archive, const char* path, std::size_t length, KafraEntry* entry);
  bool kafra_read(const Kafra* archive, const char* path, std::size_t length, void* buffer, std::size_t capacity,
                  std::uint32_t* size, char* error, std::size_t errorCapacity);
  bool kafra_read_sealed(const Kafra* archive, const char* path, std::size_t length, void* buffer, std::size_t capacity,
                         std::uint32_t* size, char* error, std::size_t errorCapacity);
  std::uint32_t kafra_auxiliary(const Kafra* archive, void* buffer, std::size_t capacity);
  std::uint32_t kafra_largest_sealed(const Kafra* archive);
}

namespace {
  constexpr const char* kName = "KafraArchives";
  // A GRF entry decrypted by PakAuxiliary (CGPak::Extract's flags test).
  constexpr std::uint8_t kSealed = 0x80;

  bool (CMemMapPakFile::*g_fileOpen)(const char*);
  bool (CGPak::*g_open)(CPakFile*);
  bool (CGPak::*g_find)(const myGPack::PakName&, myGPack::PakEntry*) const;
  bool (CGPak::*g_extract)(const myGPack::PakEntry*, void*);
  bool (myGPack::CGPakUpdate::*g_updateOpen)(const char*);
  void (CGPak::*g_readAuxiliary)(std::vector<std::uint8_t>&, std::int64_t*);
  bool (CBitmapRes::*g_decodeJpeg)(const void*, int);
  bool (CBitmapRes::*g_decodeTga)(const void*, int);

  // "<name>.kafra" when `filename` (trailing spaces ignored) is a .grf that does not exist and that .kafra does;
  // empty otherwise.
  std::string KafraInstead(const char* filename) {
    std::string path(filename);
    path.erase(path.find_last_not_of(' ') + 1);
    const std::size_t length = path.size();
    if (length <= 4 || _stricmp(path.c_str() + length - 4, ".grf") != 0 ||
        GetFileAttributesA(path.c_str()) != INVALID_FILE_ATTRIBUTES) {
      return {};
    }
    std::string kafra = path.substr(0, length - 4) + ".kafra";
    return GetFileAttributesA(kafra.c_str()) == INVALID_FILE_ATTRIBUTES ? std::string() : kafra;
  }

  // Written on the main thread when an archive is added, read by every thread that loads resources.
  SRWLOCK g_lock = SRWLOCK_INIT;
  std::unordered_map<const CPakFile*, std::string> g_paths;  // ANSI, as the game opened them
  std::unordered_map<const CGPak*, Kafra*> g_archives;

  Kafra* Lookup(const CGPak* pak) {
    AcquireSRWLockShared(&g_lock);
    const auto found = g_archives.find(pak);
    Kafra* archive = found == g_archives.end() ? nullptr : found->second;
    ReleaseSRWLockShared(&g_lock);
    return archive;
  }

  // From one code page to UTF-8; empty when it does not convert.
  std::string ToUtf8(const char* text, UINT codePage) {
    const int wide = MultiByteToWideChar(codePage, MB_ERR_INVALID_CHARS, text, -1, nullptr, 0);
    if (wide <= 0) {
      return {};
    }
    std::wstring buffer(static_cast<std::size_t>(wide), L'\0');
    MultiByteToWideChar(codePage, MB_ERR_INVALID_CHARS, text, -1, buffer.data(), wide);
    const int narrow = WideCharToMultiByte(CP_UTF8, 0, buffer.c_str(), -1, nullptr, 0, nullptr, nullptr);
    std::string result(static_cast<std::size_t>(narrow), '\0');
    WideCharToMultiByte(CP_UTF8, 0, buffer.c_str(), -1, result.data(), narrow, nullptr, nullptr);
    result.pop_back();
    return result;
  }

  // A game path in kafra's form; names without any byte above 0x7F skip the conversion.
  bool KafraPath(const char* name, std::string& path) {
    for (const char* c = name; *c; ++c) {
      if (static_cast<unsigned char>(*c) >= 0x80) {
        path = ToUtf8(name, 949);
        return !path.empty();
      }
    }
    path.assign(name);
    return true;
  }

  struct FileHook : CMemMapPakFile {
    bool OpenDetour(const char* filename) {
      std::string path(filename);
      std::string kafra = KafraInstead(filename);
      if (!kafra.empty()) {
        g_host->Log("%s: %s does not exist, opening %s", kName, filename, kafra.c_str());
        path = std::move(kafra);
      }
      const bool opened = (this->*g_fileOpen)(path.c_str());
      if (opened) {
        AcquireSRWLockExclusive(&g_lock);
        g_paths[this] = std::move(path);
        ReleaseSRWLockExclusive(&g_lock);
      }
      return opened;
    }

    static inline const RoHostApi* g_host;
  };

  struct BitmapHook : CBitmapRes {
    bool DecodeJpegDetour(const void* data, int bytes) {
      if (bytes >= 2 && std::memcmp(data, "BM", 2) == 0) {
        return this->DecodeBitmap(data, bytes, false);
      }
      return (this->*g_decodeJpeg)(data, bytes);
    }

    bool DecodeTgaDetour(const void* input, int bytes) {
      const auto* data = static_cast<const std::uint8_t*>(input);
      if (bytes < 18 || !(data[17] & 0x20) || data[1] != 0 || (data[2] != 2 && data[2] != 10) || (data[16] != 24 && data[16] != 32)) {
        return (this->*g_decodeTga)(input, bytes);
      }
      const bool packets = data[2] == 10;
      const std::size_t depth = data[16] / 8;
      const int width = data[12] | data[13] << 8;
      const int height = data[14] | data[15] << 8;
      const std::size_t total = static_cast<std::size_t>(width) * height;
      const std::uint8_t* source = data + 18 + data[0];
      const std::uint8_t* const end = data + bytes;
      const auto color = [depth](const std::uint8_t* pixel) {
        return (depth == 4 ? pixel[3] : 255u) << 24 | pixel[2] << 16 | pixel[1] << 8 | pixel[0];
      };
      auto pixels = std::make_unique<std::uint32_t[]>(total);
      for (std::size_t index = 0; index < total;) {
        std::size_t count = total - index;
        bool run = false;
        if (packets) {
          if (source == end) {
            return false;
          }
          run = (*source & 128) != 0;
          count = (std::min)(count, static_cast<std::size_t>(*source++ & 127) + 1);
        }
        if (static_cast<std::size_t>(end - source) < (run ? 1 : count) * depth) {
          return false;
        }
        for (; count; --count, source += run ? 0 : depth) {
          pixels[index++] = color(source);
        }
        source += run ? depth : 0;
      }
      this->image.width = width;
      this->image.height = height;
      this->image.pixels = pixels.release();
      this->image.alpha = 1;
      return true;
    }
  };

  struct UpdateHook : myGPack::CGPakUpdate {
    bool OpenDetour(const char* filename) {
      if (!KafraInstead(filename).empty()) {
        FileHook::g_host->Log("%s: %s replaced by its .kafra, patch update skipped", kName, filename);
        return false;
      }
      return (this->*g_updateOpen)(filename);
    }
  };

  struct PakHook : CGPak {
    bool OpenDetour(CPakFile* file) {
      if (!file || file->GetSize() < 5 || std::memcmp(file->Read(0, 5), "KAFRA", 5) != 0) {
        return (this->*g_open)(file);
      }
      AcquireSRWLockShared(&g_lock);
      const auto found = g_paths.find(file);
      const std::string path = found == g_paths.end() ? std::string() : found->second;
      ReleaseSRWLockShared(&g_lock);
      const std::string utf8 = path.empty() ? std::string() : ToUtf8(path.c_str(), CP_ACP);
      if (utf8.empty()) {
        FileHook::g_host->Log("%s: a .kafra archive opened through an unknown file, ignored", kName);
        return false;
      }
      char error[256] = {};
      Kafra* archive = kafra_open(utf8.data(), utf8.size(), error, sizeof(error));
      if (!archive) {
        FileHook::g_host->Log("%s: %s: %s", kName, path.c_str(), error);
        return false;
      }
      this->m_file = file;
      this->m_version = 0;
      // Sealed entries are decrypted through m_scratch, which the GRF tables size for their largest entry.
      this->m_scratch.resize(kafra_largest_sealed(archive));
      AcquireSRWLockExclusive(&g_lock);
      g_archives[this] = archive;
      ReleaseSRWLockExclusive(&g_lock);
      FileHook::g_host->Log("%s: %s: %u files, %u bytes of sealed-entry keys", kName, path.c_str(), kafra_count(archive),
                            kafra_auxiliary(archive, nullptr, 0));
      return true;
    }

    bool FindDetour(const myGPack::PakName& name, myGPack::PakEntry* entry) const {
      Kafra* archive = Lookup(this);
      if (!archive) {
        return (this->*g_find)(name, entry);
      }
      std::string path;
      KafraEntry info{};
      if (!KafraPath(name.m_name, path) || !kafra_find(archive, path.data(), path.size(), &info)) {
        return false;
      }
      if (entry) {
        std::memset(entry, 0, sizeof(*entry));
        entry->originalSize = info.size;
        entry->compressedSize = info.sealedFlags ? info.storedSize : info.size;
        entry->alignedSize = info.sealedFlags ? info.storedSize : info.size;
        entry->flags = info.sealedFlags;
        entry->name = name;
      }
      return true;
    }

    bool ExtractDetour(const myGPack::PakEntry* entry, void* buffer) {
      Kafra* archive = Lookup(this);
      if (!archive) {
        return (this->*g_extract)(entry, buffer);
      }
      std::string path;
      std::uint32_t size = 0;
      char error[256] = {};
      if (!KafraPath(entry->name.m_name, path)) {
        FileHook::g_host->Log("%s: %s: not a CP949 name", kName, entry->name.m_name);
        return false;
      }
      if (entry->flags & kSealed) {
        std::vector<std::uint8_t> sealed(entry->alignedSize);
        if (!kafra_read_sealed(archive, path.data(), path.size(), sealed.data(), sealed.size(), &size, error, sizeof(error))) {
          FileHook::g_host->Log("%s: %s: %s", kName, entry->name.m_name, error);
          return false;
        }
        NSyncObject lock(&this->m_criticalSection);
        return this->m_auxiliary.Extract(std::string_view(entry->name.m_name), sealed.data(), size, this->m_scratch, buffer,
                                         entry->originalSize, false);
      }
      if (kafra_read(archive, path.data(), path.size(), buffer, entry->originalSize, &size, error, sizeof(error))) {
        return true;
      }
      FileHook::g_host->Log("%s: %s: %s", kName, entry->name.m_name, error);
      return false;
    }

    void ReadAuxiliaryDetour(std::vector<std::uint8_t>& output, std::int64_t* identifier) {
      Kafra* archive = Lookup(this);
      if (!archive) {
        (this->*g_readAuxiliary)(output, identifier);
        return;
      }
      output.resize(kafra_auxiliary(archive, nullptr, 0));
      kafra_auxiliary(archive, output.data(), output.size());
      if (identifier) {
        *identifier = output.empty() ? -1 : ReadAuxiliaryIdentifier(output);
      }
    }
  };
}

RO_PLUGIN_EXPORT bool RoPlugin_Init(const RoHostApi* host) {
  FileHook::g_host = host;
  return ro::Hook(host, &CMemMapPakFile::Open, &FileHook::OpenDetour, g_fileOpen, kName) &&
         ro::Hook(host, &CGPak::Open, &PakHook::OpenDetour, g_open, kName) &&
         ro::Hook(host, &CGPak::Find, &PakHook::FindDetour, g_find, kName) &&
         ro::Hook(host, &CGPak::Extract, &PakHook::ExtractDetour, g_extract, kName) &&
         ro::Hook(host, &myGPack::CGPakUpdate::Open, &UpdateHook::OpenDetour, g_updateOpen, kName) &&
         ro::Hook(host, &CGPak::ReadAuxiliary, &PakHook::ReadAuxiliaryDetour, g_readAuxiliary, kName) &&
         ro::Hook(host, &CBitmapRes::DecodeJpeg, &BitmapHook::DecodeJpegDetour, g_decodeJpeg, kName) &&
         ro::Hook(host, &CBitmapRes::DecodeTga, &BitmapHook::DecodeTgaDetour, g_decodeTga, kName);
}
