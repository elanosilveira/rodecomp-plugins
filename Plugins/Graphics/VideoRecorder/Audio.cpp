#include "Audio.h"

#include <audioclientactivationparams.h>
#include <mmdeviceapi.h>
#include <mfapi.h>
#include <mfidl.h>
#include <mfreadwrite.h>
#include <wrl/implements.h>

#include <algorithm>
#include <cstring>

namespace recorder {
  namespace {
    using namespace Microsoft::WRL;

    // Windows holds a reference until activation completes, including if the encoder times out. The callback
    // owns the event and refers to no recording state, so a late completion cannot reach a subsequent clip.
    struct Activation : RuntimeClass<RuntimeClassFlags<ClassicCom>, IActivateAudioInterfaceCompletionHandler, FtmBase> {
      HANDLE done = CreateEventW(nullptr, FALSE, FALSE, nullptr);
      ~Activation() { if (done) CloseHandle(done); }
      HRESULT STDMETHODCALLTYPE ActivateCompleted(IActivateAudioInterfaceAsyncOperation*) override {
        SetEvent(done);
        return S_OK;
      }
    };

    HRESULT ActivateGameAudio(IAudioClient** client) {
      auto completion = Make<Activation>();
      if (!completion) return E_OUTOFMEMORY;
      if (!completion->done) return HRESULT_FROM_WIN32(GetLastError());
      AUDIOCLIENT_ACTIVATION_PARAMS request{};
      request.ActivationType = AUDIOCLIENT_ACTIVATION_TYPE_PROCESS_LOOPBACK;
      request.ProcessLoopbackParams.TargetProcessId = GetCurrentProcessId();
      request.ProcessLoopbackParams.ProcessLoopbackMode = PROCESS_LOOPBACK_MODE_INCLUDE_TARGET_PROCESS_TREE;
      PROPVARIANT params{};
      params.vt = VT_BLOB;
      params.blob = {sizeof(request), reinterpret_cast<BYTE*>(&request)};
      ComPtr<IActivateAudioInterfaceAsyncOperation> op;
      HRESULT hr = ActivateAudioInterfaceAsync(VIRTUAL_AUDIO_DEVICE_PROCESS_LOOPBACK, __uuidof(IAudioClient),
                                               &params, completion.Get(), &op);
      if (FAILED(hr)) return hr;  // never substitute an endpoint loopback (all desktop audio)
      const DWORD wait = WaitForSingleObject(completion->done, 5000);
      if (wait != WAIT_OBJECT_0) return HRESULT_FROM_WIN32(wait == WAIT_TIMEOUT ? ERROR_TIMEOUT : GetLastError());
      ComPtr<IUnknown> unknown;
      HRESULT activated;
      hr = op->GetActivateResult(&activated, &unknown);
      if (FAILED(hr)) return hr;
      return FAILED(activated) ? activated : unknown.CopyTo(client);
    }

    // Reduce 48000 / 10000000 before multiplying an absolute QPC timestamp (potentially months of uptime).
    LONGLONG Frames(LONGLONG time) { return (time * 3 + 312) / 625; }
    LONGLONG Time(LONGLONG frames) { return frames * 625 / 3; }
  }

  HRESULT Audio::Configure(IMFSinkWriter* sink) {
    ComPtr<IMFMediaType> output;
    HRESULT hr = MFCreateMediaType(&output);
    if (SUCCEEDED(hr)) hr = output->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Audio);
    if (SUCCEEDED(hr)) hr = output->SetGUID(MF_MT_SUBTYPE, MFAudioFormat_AAC);
    if (SUCCEEDED(hr)) hr = output->SetUINT32(MF_MT_AUDIO_NUM_CHANNELS, 2);
    if (SUCCEEDED(hr)) hr = output->SetUINT32(MF_MT_AUDIO_SAMPLES_PER_SECOND, kRate);
    if (SUCCEEDED(hr)) hr = output->SetUINT32(MF_MT_AUDIO_BITS_PER_SAMPLE, 16);
    if (SUCCEEDED(hr)) hr = output->SetUINT32(MF_MT_AUDIO_AVG_BYTES_PER_SECOND, 24000);  // 192 kb/s
    if (SUCCEEDED(hr)) hr = sink->AddStream(output.Get(), &stream);
    ComPtr<IMFMediaType> input;
    if (SUCCEEDED(hr)) hr = MFCreateMediaType(&input);
    if (SUCCEEDED(hr)) hr = MFInitMediaTypeFromWaveFormatEx(input.Get(), &format, sizeof(format));
    if (SUCCEEDED(hr)) hr = sink->SetInputMediaType(stream, input.Get(), nullptr);
    return hr;
  }

  HRESULT Audio::Start() {
    HRESULT hr = ActivateGameAudio(&client);
    if (FAILED(hr)) return hr;
    stop = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    if (!stop) return HRESULT_FROM_WIN32(GetLastError());
    ready = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    if (!ready) return HRESULT_FROM_WIN32(GetLastError());
    const DWORD flags = AUDCLNT_STREAMFLAGS_LOOPBACK | AUDCLNT_STREAMFLAGS_EVENTCALLBACK | AUDCLNT_STREAMFLAGS_AUTOCONVERTPCM;
    hr = client->Initialize(AUDCLNT_SHAREMODE_SHARED, flags, 0, 0, &format, nullptr);
    if (SUCCEEDED(hr)) hr = client->SetEventHandle(ready);
    if (SUCCEEDED(hr)) hr = client->Start();
    if (FAILED(hr)) return hr;
    thread = CreateThread(nullptr, 0, Capture, this, 0, nullptr);
    return thread ? S_OK : HRESULT_FROM_WIN32(GetLastError());
  }

  void Audio::Stop() {
    if (thread) {
      SetEvent(stop);
      WaitForSingleObject(thread, INFINITE);
      CloseHandle(thread);
      thread = nullptr;
    }
    client.Reset();
    if (ready) CloseHandle(ready);
    if (stop) CloseHandle(stop);
    ready = stop = nullptr;
  }

  Audio::~Audio() { Stop(); }

  DWORD WINAPI Audio::Capture(void* context) {
    auto& audio = *static_cast<Audio*>(context);
    const HRESULT com = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    HRESULT hr = com;
    if (SUCCEEDED(com)) {
      // GetService, GetBuffer, ReleaseBuffer and the final Release must be on the same thread.
      Microsoft::WRL::ComPtr<IAudioCaptureClient> capture;
      hr = audio.client->GetService(IID_PPV_ARGS(&capture));
      const HANDLE events[] = {audio.stop, audio.ready};
      while (SUCCEEDED(hr)) {
        // Also check for a disconnected client if the audio service stops signalling the event.
        const DWORD wait = WaitForMultipleObjects(2, events, FALSE, 500);
        if (wait == WAIT_FAILED) {
          hr = HRESULT_FROM_WIN32(GetLastError());
          break;
        }
        hr = audio.ReadPackets(capture.Get());
        if (wait == WAIT_OBJECT_0) break;
      }
      audio.client->Stop();
      capture.Reset();
      CoUninitialize();
    }
    AcquireSRWLockExclusive(&audio.lock);
    audio.result = hr;
    ReleaseSRWLockExclusive(&audio.lock);
    return 0;
  }

  HRESULT Audio::ReadPackets(IAudioCaptureClient* capture) {
    for (;;) {
      UINT32 frames;
      HRESULT hr = capture->GetNextPacketSize(&frames);
      if (FAILED(hr) || !frames) return hr;
      BYTE* data;
      UINT64 qpc;
      DWORD flags;
      hr = capture->GetBuffer(&data, &frames, &flags, nullptr, &qpc);
      if (hr != S_OK) return hr;

      // GetBuffer returns QPC in 100 ns units. Close tiny timestamp jitter without splicing silence into every
      // packet. Larger jumps (including lost buffers) re-anchor the sound to the video clock, not the read time.
      AcquireSRWLockExclusive(&lock);
      LONGLONG at = Frames(qpc);
      if (flags & AUDCLNT_BUFFERFLAGS_TIMESTAMP_ERROR) at = end;
      if (!(flags & AUDCLNT_BUFFERFLAGS_DATA_DISCONTINUITY) && std::abs(at - end) < kRate / 500) at = end;
      if (end && at > end) {
        const DWORD gap = static_cast<DWORD>(std::min<LONGLONG>(at - end, kCapacity));
        const DWORD pos = static_cast<DWORD>(end % kCapacity);
        const DWORD first = std::min<DWORD>(gap, kCapacity - pos);
        std::fill_n(pcm + pos, first, 0);
        std::fill_n(pcm, gap - first, 0);
      }
      const auto* source = reinterpret_cast<const DWORD*>(data);
      for (DWORD i = 0; i < frames;) {
        const DWORD pos = static_cast<DWORD>((at + i) % kCapacity);
        const DWORD count = std::min<DWORD>(frames - i, kCapacity - pos);
        if (flags & AUDCLNT_BUFFERFLAGS_SILENT) std::fill_n(pcm + pos, count, 0);
        else std::memcpy(pcm + pos, source + i, count * sizeof(DWORD));
        i += count;
      }
      end = at + frames;
      ReleaseSRWLockExclusive(&lock);
      hr = capture->ReleaseBuffer(frames);
      if (FAILED(hr)) return hr;
    }
  }

  HRESULT Audio::Write(IMFSinkWriter* sink, LONGLONG origin, LONGLONG until, bool finish, LONGLONG resumedAt) {
    if (finish) Stop();
    const LONGLONG start = Frames(origin);
    AcquireSRWLockShared(&lock);
    const HRESULT status = result;
    // A process without a render stream may have no packets. Keep AAC moving with silence after allowing
    // 100 ms for packet delivery; starving the audio input would eventually block video in the MP4 sink.
    const LONGLONG requested = Frames(until);
    const LONGLONG target = finish ? requested : std::clamp(end - start, requested - kRate / 10, requested);
    ReleaseSRWLockShared(&lock);
    if (FAILED(status)) return status;

    // Send full AAC frames until stop. Retain the fraction for the next call; derive both endpoints from the
    // cumulative sample count so rounding 100 ns durations cannot drift over a long recording.
    while (written < target) {
      const DWORD count = static_cast<DWORD>(std::min<LONGLONG>(target - written, 1024));
      if (!finish && count < 1024) break;
      const DWORD bytes = count * sizeof(DWORD);
      Microsoft::WRL::ComPtr<IMFMediaBuffer> buffer;
      HRESULT hr = MFCreateMemoryBuffer(bytes, &buffer);
      BYTE* out = nullptr;
      if (SUCCEEDED(hr)) hr = buffer->Lock(&out, nullptr, nullptr);
      if (FAILED(hr)) return hr;
      AcquireSRWLockShared(&lock);
      const LONGLONG at = start + written;
      // A partial AAC packet can straddle a resume. Never backfill it from the paused interval.
      const LONGLONG from = std::clamp(std::max(end - kCapacity, Frames(resumedAt)), at, at + count);
      const LONGLONG to = std::clamp(end, from, at + count);
      auto* dest = reinterpret_cast<DWORD*>(out);
      std::fill_n(dest, from - at, 0);
      const unsigned pos = static_cast<unsigned>(from % kCapacity);
      const unsigned first = std::min(static_cast<unsigned>(to - from), kCapacity - pos);
      std::copy_n(pcm + pos, first, dest + (from - at));
      std::copy_n(pcm, to - from - first, dest + (from - at) + first);
      std::fill_n(dest + (to - at), at + count - to, 0);
      ReleaseSRWLockShared(&lock);
      buffer->Unlock();
      hr = buffer->SetCurrentLength(bytes);
      Microsoft::WRL::ComPtr<IMFSample> sample;
      if (SUCCEEDED(hr)) hr = MFCreateSample(&sample);
      if (SUCCEEDED(hr)) hr = sample->AddBuffer(buffer.Get());
      if (SUCCEEDED(hr)) hr = sample->SetSampleTime(Time(written));
      if (SUCCEEDED(hr)) hr = sample->SetSampleDuration(Time(written + count) - Time(written));
      if (SUCCEEDED(hr)) hr = sink->WriteSample(stream, sample.Get());
      if (FAILED(hr)) return hr;
      written += count;
    }
    return S_OK;
  }
}
