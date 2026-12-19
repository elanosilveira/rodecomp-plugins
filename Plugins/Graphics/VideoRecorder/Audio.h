#pragma once

#include <windows.h>
#include <audioclient.h>
#include <wrl/client.h>

struct IMFSinkWriter;

namespace recorder {
  // The encoder owns the sink writer. A separate event-driven reader keeps the short WASAPI buffer drained even
  // while a video frame is being converted or the sink writer is blocked. Neither thread waits on the game.
  class Audio {
  public:
    ~Audio();
    HRESULT Configure(IMFSinkWriter* sink);
    HRESULT Start();
    // QPC origin of video frame zero and the desired end time relative to it, both in 100 ns units.
    HRESULT Write(IMFSinkWriter* sink, LONGLONG origin, LONGLONG until, bool finish, LONGLONG resumedAt);

  private:
    static DWORD WINAPI Capture(void* context);
    HRESULT ReadPackets(IAudioCaptureClient* capture);
    void Stop();

    Microsoft::WRL::ComPtr<IAudioClient> client;
    HANDLE ready = nullptr, stop = nullptr, thread = nullptr;
    DWORD stream = 0;
    LONGLONG written = 0;

    // Stereo PCM16, one DWORD per frame. Indexed by absolute QPC sample number, not by the video frame rate.
    static constexpr unsigned kRate = 48000;
    static constexpr unsigned kCapacity = kRate * 2;
    static constexpr WAVEFORMATEX format{WAVE_FORMAT_PCM, 2, kRate, kRate * 4, 4, 16, 0};
    SRWLOCK lock = SRWLOCK_INIT;
    DWORD pcm[kCapacity] = {};
    LONGLONG end = 0;
    HRESULT result = S_OK;
  };
}
