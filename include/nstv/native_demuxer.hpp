#pragma once

#include <cstdint>
#include <string>
#include <vector>

#ifdef NSTV_USE_FFMPEG
extern "C" {
#include <libavformat/avformat.h>
}
#endif

namespace nstv {

struct NativeStreamInfo {
  bool exists = false;
  int index = -1;

  std::string type;
  std::string codecName;

  int width = 0;
  int height = 0;

  int sampleRate = 0;
  int channels = 0;
};

// One rendition of an HLS master playlist (sorted by bandwidth, lowest first).
struct HlsVariant {
  int64_t bandwidth = 0;  // bits per second, from EXT-X-STREAM-INF
  int height = 0;         // 0 when the playlist does not say
  std::string url;
};

class NativeDemuxer {
public:
  struct Impl;

  NativeDemuxer();
  ~NativeDemuxer();

  bool open(const std::string &url);
  void close();

  int64_t durationMs() const;
  int64_t startTimeMs() const;
  bool canSeek() const;
  bool seekToMs(int64_t positionMs);
  // Non-blocking seek done by the reader thread. A newer request replaces the target and
  // interrupts the one in progress: only the latest seek runs, requests never pile up.
  void requestSeek(int64_t positionMs);
  // 1: requested seek still running; 0: done (or none); <0: the last seek failed (see error()).
  int seekStatus();

  // Guard FFmpeg network/demux operations so VOD seek/read cannot lock the UI.
  void beginIoGuard(int timeoutMs);
  void endIoGuard();
  bool wasIoInterrupted() const;

  // Thread-safe: aborts a connection in progress (open() returns false promptly). One-shot: the
  // demuxer is then only good for close(); a new connection uses a new player backend.
  void requestAbort();

  // Background packet reader, started by open() and stopped by close()/around seeks.
  void startReader();
  void stopReader();
  // How long readPacket() may wait for the reader when nothing is queued (0: never block).
  void setPacketWaitMs(int waitMs);
#ifdef NSTV_USE_FFMPEG
  // 1: packet moved into `packet`; 0: nothing buffered yet; <0: the stream ended or failed.
  int readPacket(AVPacket *packet);
#endif

  // HLS renditions of the stream that was opened (empty when it was not a multi-quality master).
  const std::vector<HlsVariant> &hlsVariants() const { return hlsVariants_; }
  int currentHlsVariant() const { return currentHlsVariant_; }
  // Opens one rendition directly, keeping the list (used to switch quality while playing).
  bool openHlsVariant(const std::vector<HlsVariant> &variants, int index);

  // Seconds of video queued by the background reader, and how often the queue ran dry.
  int64_t bufferedMs() const;
  int64_t lastTakenVideoPtsMs() const;
  int emptyEvents() const;
  // Drops queued packets before the first video keyframe after `afterPtsMs` (or the first
  // keyframe at all with acceptAny), so playback continues where the previous stream was.
  // False until such a keyframe and ~1 s of video after it are queued.
  bool prepareSwitchAfter(int64_t afterPtsMs, bool acceptAny);

  // Measured download speed shared by all streams (kbps, 0 = not measured yet).
  static int downloadEstimateKbps();
  // Best rendition (up to 1080p) whose bitrate fits the estimate; the lowest if none fits.
  static int pickHlsVariant(const std::vector<HlsVariant> &variants, int estimateKbps);

  // Upper bound for the whole connection step of open() (not counting stream-info probing).
  static constexpr int kOpenBudgetMs = 25000;

  bool isOpen() const { return open_; }

  const std::string &url() const { return url_; }
  const std::string &error() const { return error_; }
  const std::string &summary() const { return summary_; }

  const NativeStreamInfo &video() const { return video_; }
  const NativeStreamInfo &audio() const { return audio_; }

#ifdef NSTV_USE_FFMPEG
  AVFormatContext *formatContext() const;
#endif

private:
  Impl *impl_ = nullptr;

  bool open_ = false;

  std::string url_;
  std::string error_;
  std::string summary_;

  NativeStreamInfo video_;
  NativeStreamInfo audio_;

  std::vector<HlsVariant> hlsVariants_;
  int currentHlsVariant_ = -1;
  bool skipVariantSelection_ = false;

  void resetState();
};

} // namespace nstv