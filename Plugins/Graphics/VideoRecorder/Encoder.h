#pragma once
// The encoder thread: frames handed over by the capture side are converted to NV12 (BT.709, limited range) and
// written to MP4 through a Media Foundation sink writer, timestamped from the QueryPerformanceCounter time each frame
// was presented, so a variable frame rate plays back at the game's real speed.
#include "RoPlugin.h"

#include <cstdint>
#include <string>

namespace recorder {
  inline constexpr const char* kName = "VideoRecorder";
  extern const RoHostApi* g_host;

  enum class Codec { H264, HEVC };
  enum class Quality { Best, High, Compact };
  enum class EncoderChoice { Auto, Hardware, Software };
  enum class State { Idle, Recording, Saving, Failed };

  struct Area {
    int x = 0, y = 0, width = 0, height = 0;

    bool Full() const { return !x && !y && !width && !height; }
    bool Fits(int w, int h) const {
      return x >= 0 && y >= 0 && width >= 64 && height >= 64 && !(width % 2 || height % 2) &&
             width <= w && height <= h && x <= w - width && y <= h - height;
    }
  };

  struct Config {
    Codec codec = Codec::H264;
    Quality quality = Quality::High;
    EncoderChoice encoder = EncoderChoice::Auto;
    int maxFps = 60;
    bool audio = false;  // WASAPI process loopback only
    Area area;
    std::wstring folder;  // absolute
  };

  struct Status {
    State state = State::Idle;
    Area area;  // source rectangle at the first frame, even when the window later changes size
    bool full = true;
    std::wstring path;   // the file being written, or the last one
    std::wstring error;  // why the last recording failed
    unsigned long long bytes = 0;
    unsigned frames = 0, dropped = 0;
    bool hardware = false, hevc = false;
    double seconds = 0;
  };

  // Game thread. Creates the folder, picks the file name and starts the encoder thread.
  bool CreateFolders(const std::wstring& folder);
  bool Start(const Config& config, std::wstring& error);
  // Game thread. No more frames are accepted; the thread writes the queued ones and finishes the file.
  void Stop(bool discard = false);
  void SetPaused(bool paused);
  bool Paused();
  // Waits for the encoder thread to finish the file (process exit).
  void Join(unsigned milliseconds);
  // Recording or still finishing a file.
  bool Busy();
  // Frames are accepted (cheap, any thread).
  bool Accepting();
  // The capturing thread: whether a frame presented at `now` (QueryPerformanceCounter) is recorded under MaxFps.
  // Called by one thread at a time (the capture side of the active renderer).
  bool Due(long long now);
  // Copies a frame of BGRA pixels (rows top-down, `pitch` bytes apart) for the encoder thread; counted as dropped
  // when the encoder is behind and no buffer is free.
  void Submit(const void* pixels, unsigned pitch, unsigned width, unsigned height, long long presented);
  // Frames that were due but could not be captured.
  void Drop(unsigned count);
  void Read(Status& status);
}
