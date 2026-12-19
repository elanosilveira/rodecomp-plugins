#include "Encoder.h"
#include "Audio.h"

#include <mfapi.h>
#include <mfidl.h>
#include <mfreadwrite.h>
#include <mferror.h>
#include <codecapi.h>

#include <algorithm>
#include <cwchar>
#include <memory>
#include <vector>

namespace recorder {
  namespace {
    // Frames waiting for the encoder thread. Four 1080p frames are 32 MB; a slower encoder drops frames rather than
    // holding the game back.
    constexpr unsigned kSlots = 4;

    struct Slot {
      std::vector<std::uint8_t> pixels;  // BGRA, width * 4 bytes per row
      long long presented = 0;
      long long skipped = 0, resumedAt = 0;
      bool filled = false;
    };

    struct Shared {
      SRWLOCK lock = SRWLOCK_INIT;
      CONDITION_VARIABLE wake = CONDITION_VARIABLE_INIT;
      HANDLE thread = nullptr;
      Config config;
      Status status;
      Slot slots[kSlots];
      unsigned next = 0;      // the slot Submit fills next
      unsigned oldest = 0;    // the slot the encoder takes next
      unsigned width = 0, height = 0;  // the frame size of this recording, set by its first frame
      bool ready = false;              // the writer is open: until then only the first frame (its size) is kept
      bool stopping = false;
      bool discard = false;
      long long pausedAt = 0, skipped = 0, resumedAt = 0;
      long long interval = 0;          // QueryPerformanceCounter ticks between recorded frames
      long long due = 0;               // the capture side's next allowed frame time
      long long first = 0;             // the first frame's time
      long long stopped = 0;           // last instant of game audio, before draining queued frames
    } g;

    // Read without the lock by Accepting, the capture side's per-frame test.
    volatile LONG g_accepting = 0;
    volatile LONG g_paused = 0;

    template <class T>
    struct Com {
      T* p = nullptr;
      ~Com() { if (p) p->Release(); }
      T** operator&() { return &p; }
      T* operator->() const { return p; }
      explicit operator bool() const { return p != nullptr; }
    };

    // `format` takes the plugin name, `text` in UTF-8 and, when it has a third conversion, the result code.
    void Log(const char* format, const std::wstring& text, HRESULT result) {
      char utf8[MAX_PATH * 3] = {};
      WideCharToMultiByte(CP_UTF8, 0, text.c_str(), -1, utf8, sizeof(utf8) - 1, nullptr, nullptr);
      g_host->Log(format, kName, utf8, static_cast<unsigned>(result));
    }

    bool HasEncoder(const GUID& subtype, bool hardwareOnly) {
      MFT_REGISTER_TYPE_INFO input = {MFMediaType_Video, MFVideoFormat_NV12};
      MFT_REGISTER_TYPE_INFO output = {MFMediaType_Video, subtype};
      const UINT32 flags = hardwareOnly ? MFT_ENUM_FLAG_HARDWARE | MFT_ENUM_FLAG_SORTANDFILTER
                                        : MFT_ENUM_FLAG_SYNCMFT | MFT_ENUM_FLAG_ASYNCMFT | MFT_ENUM_FLAG_HARDWARE | MFT_ENUM_FLAG_SORTANDFILTER;
      IMFActivate** found = nullptr;
      UINT32 count = 0;
      if (FAILED(MFTEnumEx(MFT_CATEGORY_VIDEO_ENCODER, flags, &input, &output, &found, &count))) return false;
      for (UINT32 i = 0; i < count; ++i) found[i]->Release();
      CoTaskMemFree(found);
      return count != 0;
    }

    // Bits per pixel per frame that a quality level is expected to reach, as the average bit rate the encoder is told
    // (required by the H.264 media type, and the target of encoders without a quality mode).
    double BitsPerPixel(Quality quality, bool hevc) {
      const double h264 = quality == Quality::Best ? 0.20 : quality == Quality::High ? 0.11 : 0.06;
      return hevc ? h264 * 0.6 : h264;
    }

    // AVEncCommonQuality, 0..100, of the quality-based rate control (eAVEncCommonRateControlMode_Quality).
    UINT32 QualityLevel(Quality quality) {
      return quality == Quality::Best ? 90 : quality == Quality::High ? 75 : 55;
    }

    struct Writer {
      Com<IMFSinkWriter> sink;
      std::unique_ptr<Audio> audio;
      const wchar_t* error = L"The video encoder could not start";
      DWORD stream = 0;
      bool hardware = false;
      LONGLONG duration = 0;  // 100 ns, one frame at MaxFps
      LONGLONG last = -1;
      UINT32 width = 0, height = 0;

      HRESULT Open(const std::wstring& path, const Config& config, bool hevc, bool useHardware, UINT32 frameWidth, UINT32 frameHeight) {
        width = frameWidth;
        height = frameHeight;
        duration = 10000000LL / config.maxFps;
        Com<IMFAttributes> attributes;
        HRESULT hr = MFCreateAttributes(&attributes, 3);
        if (SUCCEEDED(hr)) hr = attributes->SetUINT32(MF_READWRITE_ENABLE_HARDWARE_TRANSFORMS, useHardware ? TRUE : FALSE);
        if (SUCCEEDED(hr)) hr = attributes->SetGUID(MF_TRANSCODE_CONTAINERTYPE, MFTranscodeContainerType_MPEG4);
        if (SUCCEEDED(hr)) hr = MFCreateSinkWriterFromURL(path.c_str(), nullptr, attributes.p, &sink);
        if (FAILED(hr)) return hr;

        const double rate = BitsPerPixel(config.quality, hevc) * width * height * config.maxFps;
        Com<IMFMediaType> output;
        hr = MFCreateMediaType(&output);
        if (SUCCEEDED(hr)) hr = output->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video);
        if (SUCCEEDED(hr)) hr = output->SetGUID(MF_MT_SUBTYPE, hevc ? MFVideoFormat_HEVC : MFVideoFormat_H264);
        if (SUCCEEDED(hr)) hr = output->SetUINT32(MF_MT_AVG_BITRATE, static_cast<UINT32>(std::min(rate, 400e6)));
        if (SUCCEEDED(hr)) hr = output->SetUINT32(MF_MT_INTERLACE_MODE, MFVideoInterlace_Progressive);
        if (SUCCEEDED(hr)) {
          hr = output->SetUINT32(MF_MT_MPEG2_PROFILE, hevc ? static_cast<UINT32>(eAVEncH265VProfile_Main_420_8)
                                                           : static_cast<UINT32>(eAVEncH264VProfile_High));
        }
        if (SUCCEEDED(hr)) hr = MFSetAttributeSize(output.p, MF_MT_FRAME_SIZE, width, height);
        if (SUCCEEDED(hr)) hr = MFSetAttributeRatio(output.p, MF_MT_FRAME_RATE, static_cast<UINT32>(config.maxFps), 1);
        if (SUCCEEDED(hr)) hr = MFSetAttributeRatio(output.p, MF_MT_PIXEL_ASPECT_RATIO, 1, 1);
        if (SUCCEEDED(hr)) hr = output->SetUINT32(MF_MT_VIDEO_PRIMARIES, MFVideoPrimaries_BT709);
        if (SUCCEEDED(hr)) hr = output->SetUINT32(MF_MT_TRANSFER_FUNCTION, MFVideoTransFunc_709);
        if (SUCCEEDED(hr)) hr = output->SetUINT32(MF_MT_YUV_MATRIX, MFVideoTransferMatrix_BT709);
        if (SUCCEEDED(hr)) hr = output->SetUINT32(MF_MT_VIDEO_NOMINAL_RANGE, MFNominalRange_16_235);
        if (SUCCEEDED(hr)) hr = sink->AddStream(output.p, &stream);
        if (FAILED(hr)) return hr;

        Com<IMFMediaType> input;
        hr = MFCreateMediaType(&input);
        if (SUCCEEDED(hr)) hr = input->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video);
        if (SUCCEEDED(hr)) hr = input->SetGUID(MF_MT_SUBTYPE, MFVideoFormat_NV12);
        if (SUCCEEDED(hr)) hr = input->SetUINT32(MF_MT_INTERLACE_MODE, MFVideoInterlace_Progressive);
        if (SUCCEEDED(hr)) hr = input->SetUINT32(MF_MT_DEFAULT_STRIDE, width);
        if (SUCCEEDED(hr)) hr = MFSetAttributeSize(input.p, MF_MT_FRAME_SIZE, width, height);
        if (SUCCEEDED(hr)) hr = MFSetAttributeRatio(input.p, MF_MT_FRAME_RATE, static_cast<UINT32>(config.maxFps), 1);
        if (SUCCEEDED(hr)) hr = MFSetAttributeRatio(input.p, MF_MT_PIXEL_ASPECT_RATIO, 1, 1);
        if (SUCCEEDED(hr)) hr = input->SetUINT32(MF_MT_YUV_MATRIX, MFVideoTransferMatrix_BT709);
        if (SUCCEEDED(hr)) hr = input->SetUINT32(MF_MT_VIDEO_NOMINAL_RANGE, MFNominalRange_16_235);
        if (FAILED(hr)) return hr;

        // Quality-based variable bit rate: the encoder spends bits where the picture needs them (busy scenes) and
        // almost none on a still interface. Encoders without that mode keep the average bit rate above. A key frame
        // every two seconds keeps seeking quick. Avoid B-frame reordering with sound: the software encoder
        // otherwise offsets video presentation by a frame (up to 100 ms) relative to AAC.
        Com<IMFAttributes> encoding;
        hr = MFCreateAttributes(&encoding, 5);
        if (SUCCEEDED(hr)) hr = encoding->SetUINT32(CODECAPI_AVEncCommonRateControlMode, eAVEncCommonRateControlMode_Quality);
        if (SUCCEEDED(hr)) hr = encoding->SetUINT32(CODECAPI_AVEncCommonQuality, QualityLevel(config.quality));
        if (SUCCEEDED(hr)) hr = encoding->SetUINT32(CODECAPI_AVEncMPVGOPSize, static_cast<UINT32>(config.maxFps * 2));
        if (SUCCEEDED(hr)) hr = encoding->SetUINT32(CODECAPI_AVEncMPVDefaultBPictureCount, config.audio ? 0 : 2);
        if (SUCCEEDED(hr)) hr = encoding->SetUINT32(CODECAPI_AVEncCommonQualityVsSpeed, useHardware ? 100 : 50);
        if (SUCCEEDED(hr)) hr = sink->SetInputMediaType(stream, input.p, encoding.p);
        if (FAILED(hr)) return hr;
        if (config.audio) {
          audio = std::make_unique<Audio>();
          error = L"The AAC audio encoder could not start";
          hr = audio->Configure(sink.p);
          if (FAILED(hr)) return hr;
          error = L"The MP4 writer could not start with game audio";
        }
        hr = sink->BeginWriting();
        if (FAILED(hr)) return hr;
        if (audio) {
          error = L"Game audio unavailable (requires Windows build 20348 or later). Turn sound off to record video only";
          hr = audio->Start();
          if (FAILED(hr)) return hr;
        }

        // Which encoder the sink writer picked: a hardware MFT carries its device's URL.
        Com<IMFSinkWriterEx> ex;
        if (SUCCEEDED(sink->QueryInterface(IID_PPV_ARGS(&ex)))) {
          for (DWORD i = 0;; ++i) {
            GUID category;
            Com<IMFTransform> transform;
            if (FAILED(ex->GetTransformForStream(stream, i, &category, &transform))) break;
            if (category != MFT_CATEGORY_VIDEO_ENCODER) continue;
            Com<IMFAttributes> info;
            UINT32 length = 0;
            hardware = SUCCEEDED(transform->GetAttributes(&info)) && info &&
                       SUCCEEDED(info->GetStringLength(MFT_ENUM_HARDWARE_URL_Attribute, &length));
            break;
          }
        }
        return S_OK;
      }

      // BGRA (rows `pitch` bytes apart) to NV12, BT.709 limited range, chroma averaged over each 2x2 block.
      HRESULT Write(const std::uint8_t* pixels, unsigned pitch, LONGLONG time) {
        const DWORD lumaSize = width * height;
        const DWORD size = lumaSize + lumaSize / 2;
        Com<IMFMediaBuffer> buffer;
        HRESULT hr = MFCreateMemoryBuffer(size, &buffer);
        BYTE* out = nullptr;
        if (SUCCEEDED(hr)) hr = buffer->Lock(&out, nullptr, nullptr);
        if (FAILED(hr)) return hr;
        BYTE* chroma = out + lumaSize;
        for (UINT32 y = 0; y < height; y += 2) {
          const std::uint8_t* row0 = pixels + static_cast<std::size_t>(y) * pitch;
          const std::uint8_t* row1 = row0 + pitch;
          BYTE* luma0 = out + static_cast<std::size_t>(y) * width;
          BYTE* luma1 = luma0 + width;
          BYTE* uv = chroma + static_cast<std::size_t>(y / 2) * width;
          for (UINT32 x = 0; x < width; x += 2) {
            int sumB = 0, sumG = 0, sumR = 0;
            const std::uint8_t* quad[4] = {row0 + x * 4, row0 + x * 4 + 4, row1 + x * 4, row1 + x * 4 + 4};
            BYTE* target[4] = {luma0 + x, luma0 + x + 1, luma1 + x, luma1 + x + 1};
            for (int i = 0; i < 4; ++i) {
              const int b = quad[i][0], gr = quad[i][1], r = quad[i][2];
              *target[i] = static_cast<BYTE>(((47 * r + 157 * gr + 16 * b + 128) >> 8) + 16);
              sumB += b;
              sumG += gr;
              sumR += r;
            }
            uv[x] = static_cast<BYTE>(((-26 * sumR - 87 * sumG + 112 * sumB + 512) >> 10) + 128);
            uv[x + 1] = static_cast<BYTE>(((112 * sumR - 102 * sumG - 10 * sumB + 512) >> 10) + 128);
          }
        }
        buffer->Unlock();
        hr = buffer->SetCurrentLength(size);
        Com<IMFSample> sample;
        if (SUCCEEDED(hr)) hr = MFCreateSample(&sample);
        if (SUCCEEDED(hr)) hr = sample->AddBuffer(buffer.p);
        // Times only move forward: a frame presented within 100 ns of the previous one is placed right after it.
        if (time <= last) time = last + 1;
        last = time;
        if (SUCCEEDED(hr)) hr = sample->SetSampleTime(time);
        if (SUCCEEDED(hr)) hr = sample->SetSampleDuration(duration);
        if (SUCCEEDED(hr)) hr = sink->WriteSample(stream, sample.p);
        return hr;
      }
    };

    void SetFailed(const std::wstring& message, HRESULT hr) {
      AcquireSRWLockExclusive(&g.lock);
      g.status.state = State::Failed;
      g.status.error = message;
      g.stopping = true;
      InterlockedExchange(&g_accepting, 0);
      ReleaseSRWLockExclusive(&g.lock);
      Log("%s: %s (0x%08X)", message, hr);
    }

    unsigned long long FileSize(const std::wstring& path) {
      WIN32_FILE_ATTRIBUTE_DATA data;
      if (!GetFileAttributesExW(path.c_str(), GetFileExInfoStandard, &data)) return 0;
      return (static_cast<unsigned long long>(data.nFileSizeHigh) << 32) | data.nFileSizeLow;
    }

    void Encode() {
      const Config config = g.config;
      const std::wstring path = g.status.path;
      std::unique_ptr<Writer> writer;
      LARGE_INTEGER frequency;
      QueryPerformanceFrequency(&frequency);
      bool hevc = config.codec == Codec::HEVC;
      if (hevc && !HasEncoder(MFVideoFormat_HEVC, false)) {
        hevc = false;
        g_host->Log("%s: no HEVC encoder on this system, recording H.264", kName);
      }
      const GUID subtype = hevc ? MFVideoFormat_HEVC : MFVideoFormat_H264;
      if (config.encoder == EncoderChoice::Hardware && !HasEncoder(subtype, true)) {
        SetFailed(L"No graphics card video encoder for this format", MF_E_TOPO_CODEC_NOT_FOUND);
        return;
      }

      std::vector<std::uint8_t> frame;
      unsigned written = 0;
      LONGLONG origin = 0;
      bool failed = false;
      for (;;) {
        AcquireSRWLockExclusive(&g.lock);
        // The MP4 sink throttles a stream that gets too far ahead of the other. During a loading screen, keep
        // both moving by holding the last picture at 5 fps, well below even the lowest MaxFps setting.
        Slot& slot = g.slots[g.oldest];
        while (!slot.filled && !g.stopping) {
          const DWORD timeout = written && writer->audio && !g.pausedAt ? 200 : INFINITE;
          if (!SleepConditionVariableSRW(&g.wake, &g.lock, timeout, 0) && GetLastError() == ERROR_TIMEOUT) break;
        }
        if (g.discard) {
          ReleaseSRWLockExclusive(&g.lock);
          break;
        }
        long long presented;
        // Each queued frame keeps the pause offset in effect when it was captured.
        const long long skipped = slot.filled ? slot.skipped : g.skipped;
        const long long resumedAt = slot.filled ? slot.resumedAt : g.resumedAt;
        if (slot.filled) {
          frame.swap(slot.pixels);  // the slot gets the previous frame's buffer back, already the right size
          presented = slot.presented;
          slot.filled = false;
          g.oldest = (g.oldest + 1) % kSlots;
        } else if (g.stopping) {
          ReleaseSRWLockExclusive(&g.lock);
          break;
        } else {
          LARGE_INTEGER now;
          QueryPerformanceCounter(&now);
          presented = now.QuadPart - skipped;
        }
        const unsigned width = g.width, height = g.height;
        ReleaseSRWLockExclusive(&g.lock);

        // Encoders need even dimensions: an odd last column or row is left out.
        if (!writer) {
          writer = std::make_unique<Writer>();
          const bool tryHardware = config.encoder != EncoderChoice::Software;
          HRESULT hr = writer->Open(path, config, hevc, tryHardware, width & ~1u, height & ~1u);
          if (FAILED(hr) && config.encoder == EncoderChoice::Auto && !writer->audio) {
            Log("%s: hardware encoder unavailable for %s (0x%08X), encoding on the processor", path, hr);
            writer = std::make_unique<Writer>();
            DeleteFileW(path.c_str());
            hr = writer->Open(path, config, hevc, false, width & ~1u, height & ~1u);
          }
          if (FAILED(hr)) {
            SetFailed(writer->error, hr);
            writer.reset();
            DeleteFileW(path.c_str());
            return;
          }
          // Opening the writer takes a while (a quarter second on a graphics card encoder). The frame that gave the
          // size is older than that: it is left out, and the video starts with the next frame, at time 0.
          AcquireSRWLockExclusive(&g.lock);
          g.status.hardware = writer->hardware;
          g.status.hevc = hevc;
          g.ready = true;
          g.first = 0;
          ReleaseSRWLockExclusive(&g.lock);
          g_host->Log("%s: recording %ux%u %s on the %s, up to %d fps", kName, writer->width, writer->height,
                      hevc ? "HEVC" : "H.264", writer->hardware ? "graphics card" : "processor", config.maxFps);
          continue;
        }
        const LONGLONG time = static_cast<LONGLONG>((presented - g.first) * 10000000.0 / frequency.QuadPart);
        if (writer->audio) {
          origin = static_cast<LONGLONG>((g.first + skipped) * 10000000.0 / frequency.QuadPart);
          const LONGLONG resume = static_cast<LONGLONG>(resumedAt * 10000000.0 / frequency.QuadPart);
          const HRESULT hr = writer->audio->Write(writer->sink.p, origin, time, false, resume);
          if (FAILED(hr)) {
            SetFailed(L"Recording game audio failed", hr);
            failed = true;
            break;
          }
        }
        const HRESULT hr = writer->Write(frame.data(), width * 4, time);
        if (FAILED(hr)) {
          SetFailed(L"Writing the video failed", hr);
          failed = true;
          break;
        }
        ++written;
        const unsigned long long bytes = (written & 15) == 0 ? FileSize(path) : 0;
        AcquireSRWLockExclusive(&g.lock);
        ++g.status.frames;
        g.status.seconds = static_cast<double>(time + writer->duration) / 1e7;
        if (bytes) g.status.bytes = bytes;
        ReleaseSRWLockExclusive(&g.lock);
      }

      if (g.discard) {
        const bool opened = writer != nullptr;
        writer.reset();
        if (opened && !DeleteFileW(path.c_str()) && GetLastError() != ERROR_FILE_NOT_FOUND) {
          SetFailed(L"Cannot discard the recording", HRESULT_FROM_WIN32(GetLastError()));
        } else {
          AcquireSRWLockExclusive(&g.lock);
          g.status = Status{};
          ReleaseSRWLockExclusive(&g.lock);
        }
        return;
      }
      if (writer) {
        if (writer->audio && written && !failed) {
          const LONGLONG until = g.stopped ? static_cast<LONGLONG>((g.stopped - g.first) * 10000000.0 / frequency.QuadPart)
                                          : writer->last + writer->duration;
          origin = static_cast<LONGLONG>((g.first + g.skipped) * 10000000.0 / frequency.QuadPart);
          const LONGLONG resume = static_cast<LONGLONG>(g.resumedAt * 10000000.0 / frequency.QuadPart);
          const HRESULT hr = writer->audio->Write(writer->sink.p, origin, until, true, resume);
          if (FAILED(hr)) {
            SetFailed(L"Finishing game audio failed", hr);
            failed = true;
          } else if (until >= writer->last + 2 * writer->duration) {
            // Stop can fall between holds. Extend the picture to the final audible instant as well.
            const HRESULT held = writer->Write(frame.data(), g.width * 4, until - writer->duration);
            if (FAILED(held)) {
              SetFailed(L"Writing the last frame failed", held);
              failed = true;
            } else {
              AcquireSRWLockExclusive(&g.lock);
              ++g.status.frames;
              g.status.seconds = static_cast<double>(until) / 1e7;
              ReleaseSRWLockExclusive(&g.lock);
            }
          }
        }
        writer->audio.reset();
        const HRESULT hr = writer->sink->Finalize();
        writer.reset();
        if (FAILED(hr) && written && !failed) {
          SetFailed(L"Finishing the MP4 failed", hr);
          failed = true;
        }
      }
      const unsigned long long bytes = FileSize(path);
      AcquireSRWLockExclusive(&g.lock);
      g.status.bytes = bytes;
      ReleaseSRWLockExclusive(&g.lock);
      if (!written) DeleteFileW(path.c_str());
      else if (!failed) Log("%s: saved %s", path, S_OK);
    }

    DWORD WINAPI Run(void*) {
      const HRESULT com = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
      const HRESULT started = MFStartup(MF_VERSION, MFSTARTUP_LITE);
      if (FAILED(started)) {
        SetFailed(L"Media Foundation is not available", started);
      } else {
        Encode();
        MFShutdown();
      }
      if (SUCCEEDED(com)) CoUninitialize();
      AcquireSRWLockExclusive(&g.lock);
      if (g.status.state != State::Failed) g.status.state = State::Idle;
      for (Slot& slot : g.slots) {
        slot.filled = false;
        std::vector<std::uint8_t>().swap(slot.pixels);
      }
      ReleaseSRWLockExclusive(&g.lock);
      return 0;
    }

  }

  bool CreateFolders(const std::wstring& folder) {
    for (std::size_t at = folder.find_first_of(L"\\/", 3); ; at = folder.find_first_of(L"\\/", at + 1)) {
      const std::wstring part = folder.substr(0, at);
      if (!part.empty() && !CreateDirectoryW(part.c_str(), nullptr) && GetLastError() != ERROR_ALREADY_EXISTS) return false;
      if (at == std::wstring::npos) {
        const DWORD attributes = GetFileAttributesW(folder.c_str());
        return attributes != INVALID_FILE_ATTRIBUTES && (attributes & FILE_ATTRIBUTE_DIRECTORY);
      }
    }
  }

  bool Start(const Config& config, std::wstring& error) {
    if (Busy() || (g.thread && WaitForSingleObject(g.thread, 0) != WAIT_OBJECT_0)) {
      error = L"A recording is still being saved";
      return false;
    }
    if (g.thread) {
      CloseHandle(g.thread);
      g.thread = nullptr;
    }
    if (!CreateFolders(config.folder)) {
      error = L"The video folder cannot be created";
      return false;
    }
    SYSTEMTIME now;
    GetLocalTime(&now);
    wchar_t name[64];
    swprintf_s(name, L"\\RO_%04u%02u%02u_%02u%02u%02u.mp4", now.wYear, now.wMonth, now.wDay, now.wHour, now.wMinute, now.wSecond);
    std::wstring path = config.folder;
    while (!path.empty() && (path.back() == L'\\' || path.back() == L'/')) path.pop_back();
    path += name;
    // A quick restart within the same second must never overwrite or discard a previous clip.
    if (GetFileAttributesW(path.c_str()) != INVALID_FILE_ATTRIBUTES) {
      path.resize(path.size() - 4);
      const auto base = path.size();
      for (unsigned n = 2; ; ++n) {
        path.resize(base);
        path += L"_" + std::to_wstring(n) + L".mp4";
        if (GetFileAttributesW(path.c_str()) == INVALID_FILE_ATTRIBUTES) break;
      }
    }

    LARGE_INTEGER frequency;
    QueryPerformanceFrequency(&frequency);
    AcquireSRWLockExclusive(&g.lock);
    g.config = config;
    g.status = Status{};
    g.status.state = State::Recording;
    g.status.path = path;
    g.next = g.oldest = 0;
    g.width = g.height = 0;
    g.ready = false;
    g.stopping = false;
    g.discard = false;
    g.pausedAt = g.skipped = g.resumedAt = 0;
    InterlockedExchange(&g_paused, 0);
    g.interval = frequency.QuadPart / config.maxFps;
    g.due = 0;
    g.first = g.stopped = 0;
    g.thread = CreateThread(nullptr, 0, Run, nullptr, 0, nullptr);
    if (!g.thread) {
      g.status.state = State::Idle;
      ReleaseSRWLockExclusive(&g.lock);
      error = L"The recording thread could not start";
      return false;
    }
    // Publish before SetFailed can acquire the lock, even if the worker fails immediately.
    InterlockedExchange(&g_accepting, 1);
    ReleaseSRWLockExclusive(&g.lock);
    return true;
  }

  bool Paused() { return g_accepting && g_paused; }

  void SetPaused(bool paused) {
    AcquireSRWLockExclusive(&g.lock);
    if (!g.stopping && paused != (g.pausedAt != 0)) {
      LARGE_INTEGER now;
      QueryPerformanceCounter(&now);
      if (paused) g.pausedAt = now.QuadPart;
      else {
        if (g.first) g.skipped += now.QuadPart - g.pausedAt;
        g.pausedAt = 0;
        g.resumedAt = now.QuadPart;
      }
      InterlockedExchange(&g_paused, paused);
    }
    ReleaseSRWLockExclusive(&g.lock);
    WakeConditionVariable(&g.wake);
  }

  void Stop(bool discard) {
    InterlockedExchange(&g_accepting, 0);
    AcquireSRWLockExclusive(&g.lock);
    if (!g.stopping && g.config.audio) {
      LARGE_INTEGER now;
      QueryPerformanceCounter(&now);
      g.stopped = (g.pausedAt ? g.pausedAt : now.QuadPart) - g.skipped;
    }
    if (!g.stopping) g.discard = discard;
    g.stopping = true;
    if (g.status.state == State::Recording) g.status.state = State::Saving;
    ReleaseSRWLockExclusive(&g.lock);
    WakeConditionVariable(&g.wake);
  }

  void Join(unsigned milliseconds) {
    if (g.thread) WaitForSingleObject(g.thread, milliseconds);
  }

  bool Busy() {
    AcquireSRWLockShared(&g.lock);
    const bool busy = g.status.state == State::Recording || g.status.state == State::Saving;
    ReleaseSRWLockShared(&g.lock);
    return busy;
  }

  bool Accepting() {
    return g_accepting != 0;
  }

  bool Due(long long now) {
    if (!g_accepting || g_paused) return false;
    // A frame within an eighth of the interval of its due time counts as on time, so a game running at exactly
    // MaxFps is not halved by timer jitter. Falling behind does not build up a burst of catch-up frames.
    if (now + g.interval / 8 < g.due) return false;
    g.due = std::max(g.due, now - g.interval) + g.interval;
    return true;
  }

  void Submit(const void* pixels, unsigned pitch, unsigned width, unsigned height, long long presented) {
    if (width < 2 || height < 2) return;
    AcquireSRWLockExclusive(&g.lock);
    if (g.stopping || g.pausedAt) {
      ReleaseSRWLockExclusive(&g.lock);
      return;
    }
    // Validate against the actual surface too: it may have changed since Start.
    const Area& area = g.config.area;
    const auto* source = static_cast<const std::uint8_t*>(pixels);
    if (!area.Full()) {
      if (!area.Fits(width, height)) {
        g.stopping = true;
        g.status.state = State::Saving;
        g.status.error = L"Stopped: recording area outside the game window";
        InterlockedExchange(&g_accepting, 0);
        ReleaseSRWLockExclusive(&g.lock);
        WakeConditionVariable(&g.wake);
        return;
      }
      source += area.y * pitch + area.x * 4;
      width = area.width;
      height = area.height;
    }
    if (!g.width) {
      g.width = width;
      g.height = height;
      g.status.full = area.Full();
      g.status.area = {area.x, area.y, int(width & ~1u), int(height & ~1u)};
    } else if (!g.ready) {
      // The writer is still opening: the first frame is enough to open it, the rest are not part of the video.
      ReleaseSRWLockExclusive(&g.lock);
      return;
    } else if (g.width != width || g.height != height) {
      // A video has one size: the window was resized, so this video ends here.
      g.stopping = true;
      g.status.state = State::Saving;
      g.status.error = L"Stopped: the window size changed";
      InterlockedExchange(&g_accepting, 0);
      ReleaseSRWLockExclusive(&g.lock);
      WakeConditionVariable(&g.wake);
      return;
    }
    Slot& slot = g.slots[g.next];
    if (slot.filled) {
      ++g.status.dropped;
      ReleaseSRWLockExclusive(&g.lock);
      return;
    }
    // The copy is made under the lock: the encoder only holds it to swap buffers, never while converting.
    const std::size_t row = static_cast<std::size_t>(width) * 4;
    slot.pixels.resize(row * height);
    if (pitch == row) {
      std::memcpy(slot.pixels.data(), source, row * height);
    } else {
      for (unsigned y = 0; y < height; ++y) std::memcpy(&slot.pixels[y * row], source + static_cast<std::size_t>(y) * pitch, row);
    }
    slot.skipped = g.skipped;
    slot.resumedAt = g.resumedAt;
    slot.presented = presented - g.skipped;
    if (g.ready && !g.first) g.first = slot.presented;
    slot.filled = true;
    g.next = (g.next + 1) % kSlots;
    ReleaseSRWLockExclusive(&g.lock);
    WakeConditionVariable(&g.wake);
  }

  void Drop(unsigned count) {
    AcquireSRWLockExclusive(&g.lock);
    g.status.dropped += count;
    ReleaseSRWLockExclusive(&g.lock);
  }

  void Read(Status& status) {
    AcquireSRWLockShared(&g.lock);
    status = g.status;
    ReleaseSRWLockShared(&g.lock);
  }
}
