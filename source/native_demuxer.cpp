#include "nstv/native_demuxer.hpp"
#include "nstv/log.hpp"

#include <algorithm>
#include <atomic>
#include <condition_variable>
#include <deque>
#include <mutex>
#include <thread>
#include <chrono>
#include <cctype>
#include <cstdarg>
#include <cstring>
#include <cstdlib>
#include <sstream>
#include <string>
#include <vector>

#ifdef NSTV_USE_FFMPEG
extern "C" {
#include <libavcodec/avcodec.h>
#include <libavformat/avformat.h>
#include <libavutil/opt.h>
#include <libavutil/version.h>
}
#endif

namespace nstv {

#ifdef NSTV_USE_FFMPEG
struct NativeDemuxer::Impl {
  AVFormatContext *format = nullptr;
  long long ioDeadlineMs = 0;
  bool ioInterrupted = false;
  // Set from another thread (App cancelling a connection) to abort a blocking open at once.
  std::atomic<bool> abortRequested{false};

  // Background packet reader (see NativeDemuxer::startReader).
  std::thread reader;
  std::atomic<bool> readerStop{false};
  std::mutex queueMutex;
  std::condition_variable queueCv;
  std::deque<AVPacket *> queue;  // guarded by queueMutex
  size_t queuedBytes = 0;        // guarded by queueMutex
  int readerResult = 0;          // guarded by queueMutex: <0 once the reader has ended (EOF/error)
  std::atomic<int> packetWaitMs{0};
  int videoStreamIndex = -1;
  int64_t lastQueuedVideoMs = -1;  // guarded by queueMutex: pts of the newest queued video packet
  int64_t lastTakenVideoMs = -1;   // guarded by queueMutex: pts of the last video packet handed out
  long long lastEmptyLogMs = 0;    // guarded by queueMutex
  int64_t firstQueuedVideoMs = -1; // guarded by queueMutex: before anything was handed out
  std::atomic<int> emptyEvents{0};

  // Seek handed to the reader thread (NativeDemuxer::requestSeek). Latest request wins.
  std::atomic<bool> seekPending{false};   // a request the reader has not picked up yet
  std::atomic<unsigned> seekGeneration{0};
  std::atomic<long long> seekDeadlineMs{0};
  int64_t pendingSeekUs = 0;              // guarded by queueMutex
  int seekState = 0;                      // guarded by queueMutex: 1 running, 0 done, <0 failed
  std::string seekError;                  // guarded by queueMutex
};

int64_t packetPtsMs(AVFormatContext *format, const AVPacket *packet) {
  if (!format || !packet || packet->stream_index < 0 ||
      packet->stream_index >= static_cast<int>(format->nb_streams)) {
    return -1;
  }
  const int64_t ts = packet->pts != AV_NOPTS_VALUE ? packet->pts : packet->dts;
  if (ts == AV_NOPTS_VALUE) return -1;
  AVRational milliseconds{1, 1000};
  return av_rescale_q(ts, format->streams[packet->stream_index]->time_base, milliseconds);
}
#endif

namespace {

#ifdef NSTV_USE_FFMPEG

long long steadyNowMs() {
  using clock = std::chrono::steady_clock;

  return std::chrono::duration_cast<std::chrono::milliseconds>(
    clock::now().time_since_epoch()
  ).count();
}

#ifndef NSTV_PRODUCTION_BUILD
/*
  Stage trace for stream opening (development builds). The open is bounded by kOpenBudgetMs and
  failed with "connection timed out after 25 s" right after DNS had resolved in tens of ms, with
  nothing showing where the time went. While an OpenTrace is alive on a thread, FFmpeg's own log
  lines from that thread (TCP connect attempts and the address they target, each HTTP request
  including redirects, HTTP errors, segment opens) go to kbore.log with the time since the open
  started. Other threads keep FFmpeg's default logging, unchanged.
*/
thread_local bool tOpenTraceActive = false;
thread_local long long tOpenTraceStartMs = 0;
thread_local int tOpenTraceLines = 0;
constexpr int kOpenTraceMaxLines = 80;
constexpr size_t kOpenTraceMaxChars = 300;

std::mutex &openTraceMutex() {
  static std::mutex mutex;
  return mutex;
}
int g_openTraceUsers = 0;  // guarded by openTraceMutex

void openTraceLogCallback(void *avcl, int level, const char *fmt, va_list vl) {
  if (!tOpenTraceActive) {
    // Keep the default behaviour for everything else, as if the level were still AV_LOG_INFO.
    if (level <= AV_LOG_INFO) av_log_default_callback(avcl, level, fmt, vl);
    return;
  }
  const bool request = level == AV_LOG_DEBUG && fmt && std::strncmp(fmt, "request:", 8) == 0;
  if (level > AV_LOG_VERBOSE && !request) return;
  if (tOpenTraceLines >= kOpenTraceMaxLines) return;

  char line[1024] = {};
  int printPrefix = 1;
  va_list copy;
  va_copy(copy, vl);
  av_log_format_line2(avcl, level, fmt, copy, line, sizeof(line), &printPrefix);
  va_end(copy);

  std::string text(line);
  if (request) {
    // Only the request line ("GET /path HTTP/1.1") and the Host header matter here.
    std::string host;
    const size_t hostPos = text.find("\r\nHost: ");
    if (hostPos != std::string::npos) {
      const size_t end = text.find("\r\n", hostPos + 2);
      host = text.substr(hostPos + 2, end == std::string::npos ? std::string::npos : end - hostPos - 2);
    }
    const size_t cut = text.find_first_of("\r\n");
    if (cut != std::string::npos) text.resize(cut);
    if (!host.empty()) text += " | " + host;
  }
  while (!text.empty() && (text.back() == '\n' || text.back() == '\r')) text.pop_back();
  if (text.empty()) return;
  if (text.size() > kOpenTraceMaxChars) text = text.substr(0, kOpenTraceMaxChars) + "...";

  ++tOpenTraceLines;
  logLinef("[KBORE][NETWORK][FFMPEG] +%lld ms %s", steadyNowMs() - tOpenTraceStartMs, text.c_str());
}

class OpenTrace {
public:
  OpenTrace() {
    tOpenTraceActive = true;
    tOpenTraceStartMs = steadyNowMs();
    tOpenTraceLines = 0;
    std::lock_guard<std::mutex> lock(openTraceMutex());
    static bool installed = false;
    if (!installed) {
      av_log_set_callback(openTraceLogCallback);
      installed = true;
    }
    // av_log drops messages above the global level before calling back; raise it only while an
    // open is being traced so decoding threads don't pay for debug messages the rest of the time.
    if (g_openTraceUsers++ == 0) av_log_set_level(AV_LOG_DEBUG);
  }

  ~OpenTrace() {
    tOpenTraceActive = false;
    std::lock_guard<std::mutex> lock(openTraceMutex());
    if (--g_openTraceUsers == 0) av_log_set_level(AV_LOG_INFO);
  }

  OpenTrace(const OpenTrace &) = delete;
  OpenTrace &operator=(const OpenTrace &) = delete;
};
#else
class OpenTrace {};
#endif

int demuxInterruptCallback(void *opaque) {
  auto *impl = static_cast<NativeDemuxer::Impl *>(opaque);

  if (!impl) {
    return 0;
  }

  if (impl->abortRequested.load(std::memory_order_relaxed) ||
      impl->readerStop.load(std::memory_order_relaxed) ||
      impl->seekPending.load(std::memory_order_relaxed)) {
    impl->ioInterrupted = true;
    return 1;
  }

  const long long seekDeadline = impl->seekDeadlineMs.load(std::memory_order_relaxed);
  if (seekDeadline > 0 && steadyNowMs() >= seekDeadline) {
    impl->ioInterrupted = true;
    return 1;
  }

  if (impl->ioDeadlineMs <= 0) {
    return 0;
  }

  if (steadyNowMs() >= impl->ioDeadlineMs) {
    impl->ioInterrupted = true;
    return 1;
  }

  return 0;
}

void installInterruptCallback(NativeDemuxer::Impl *impl) {
  if (!impl || !impl->format) {
    return;
  }

  impl->format->interrupt_callback.callback = demuxInterruptCallback;
  impl->format->interrupt_callback.opaque = impl;
}

std::string ffmpegError(int code) {
  char buffer[AV_ERROR_MAX_STRING_SIZE] = {};
  av_strerror(code, buffer, sizeof(buffer));
  return buffer;
}

bool startsWithHttps(const std::string &url) {
  return url.rfind("https://", 0) == 0 || url.rfind("HTTPS://", 0) == 0;
}

std::string httpFallbackUrl(const std::string &url) {
  if (url.rfind("https://", 0) == 0) {
    return "http://" + url.substr(8);
  }

  if (url.rfind("HTTPS://", 0) == 0) {
    return "http://" + url.substr(8);
  }

  return url;
}

std::string httpFallbackUrlWithoutExplicitPort(const std::string &url) {
  if (!startsWithHttps(url)) {
    return url;
  }

  const std::string rest = url.substr(8);
  const std::size_t slash = rest.find('/');
  const std::string authority = slash == std::string::npos ? rest : rest.substr(0, slash);
  const std::string path = slash == std::string::npos ? std::string() : rest.substr(slash);

  std::string host = authority;

  if (!host.empty() && host.front() == '[') {
    const std::size_t close = host.find(']');
    if (close != std::string::npos && close + 1 < host.size() && host[close + 1] == ':') {
      host = host.substr(0, close + 1);
    }
  } else {
    const std::size_t colon = host.find(':');
    if (colon != std::string::npos) {
      host = host.substr(0, colon);
    }
  }

  if (host.empty()) {
    return httpFallbackUrl(url);
  }

  return "http://" + host + path;
}


char lowerAscii(char value) {
  return static_cast<char>(std::tolower(static_cast<unsigned char>(value)));
}

std::string toLowerAscii(std::string value) {
  std::transform(value.begin(), value.end(), value.begin(), lowerAscii);
  return value;
}

void replaceCaseInsensitiveFrom(
  std::string &value,
  std::size_t start,
  const std::string &needle,
  const std::string &replacement
) {
  if (needle.empty() || start >= value.size()) {
    return;
  }

  std::string lowerValue = toLowerAscii(value);
  const std::string lowerNeedle = toLowerAscii(needle);

  std::size_t pos = lowerValue.find(lowerNeedle, start);
  while (pos != std::string::npos) {
    value.replace(pos, needle.size(), replacement);
    lowerValue.replace(pos, needle.size(), toLowerAscii(replacement));
    pos = lowerValue.find(lowerNeedle, pos + replacement.size());
  }
}

std::string rewriteNestedHttpsToHttp(const std::string &url) {
  std::string rewritten = url;
  const std::size_t query = rewritten.find('?');

  if (query == std::string::npos || query + 1 >= rewritten.size()) {
    return rewritten;
  }

  // Some HLS provider URLs are HTTP-compatible after the main scheme fallback,
  // but still carry nested HTTPS upstreams inside query parameters, e.g.
  //   ...m3u8?yo.up=https://cdn.example/...
  // FFmpeg without TLS can still fail when the provider follows that nested URL.
  // Rewriting only the query keeps the real URL scheme untouched.
  replaceCaseInsensitiveFrom(rewritten, query + 1, "https://", "http://");
  replaceCaseInsensitiveFrom(rewritten, query + 1, "https%3A%2F%2F", "http%3A%2F%2F");
  return rewritten;
}

void addUniqueFallback(std::vector<std::string> &fallbacks, const std::string &url) {
  if (url.empty()) {
    return;
  }

  if (std::find(fallbacks.begin(), fallbacks.end(), url) == fallbacks.end()) {
    fallbacks.push_back(url);
  }
}

std::string urlOrigin(const std::string &url) {
  const std::size_t scheme = url.find("://");
  if (scheme == std::string::npos) {
    return std::string();
  }

  const std::size_t authorityStart = scheme + 3;
  const std::size_t slash = url.find('/', authorityStart);
  if (slash == std::string::npos) {
    return url + "/";
  }

  return url.substr(0, slash + 1);
}

std::string urlScheme(const std::string &url) {
  const std::size_t colon = url.find(':');
  if (colon == std::string::npos || colon == 0) {
    return std::string();
  }

  for (std::size_t i = 0; i < colon; ++i) {
    const unsigned char c = static_cast<unsigned char>(url[i]);
    if (!std::isalpha(c) && !std::isdigit(c) && url[i] != '+' && url[i] != '-' && url[i] != '.') {
      return std::string();
    }
  }

  return toLowerAscii(url.substr(0, colon));
}

bool isProtocolNotFound(int code) {
  return ffmpegError(code).find("Protocol not found") != std::string::npos;
}

bool isHttp4xxError(int code) {
  const std::string error = ffmpegError(code);
  return error.find("Server returned 4") != std::string::npos ||
    error.find("4XX Client Error") != std::string::npos;
}

bool isNetworkIoError(int code) {
  return ffmpegError(code).find("I/O error") != std::string::npos;
}

bool shouldRetryWithBrowserHeaders(int code) {
  return isHttp4xxError(code) || isNetworkIoError(code);
}

std::string unsupportedProtocolMessage(const std::string &url) {
  const std::string scheme = urlScheme(url);

  if (scheme.empty() || scheme == "http" || scheme == "https") {
    return std::string();
  }

  return " | Unsupported stream protocol '" + scheme +
    "' in this FFmpeg build. Kboré currently treats HTTP/HLS directly and HTTPS only through HTTP-compatible fallback.";
}

void setLiveInputOptions(
  AVDictionary **options,
  const std::string &url,
  const char *userAgent,
  bool browserHeaders
) {
  av_dict_set(options, "user_agent", userAgent, 0);

  if (browserHeaders) {
    const std::string origin = urlOrigin(url);
    av_dict_set(options, "headers", "Accept: */*\r\nConnection: keep-alive\r\n", 0);
    if (!origin.empty()) {
      av_dict_set(options, "referer", origin.c_str(), 0);
    }
  }

  av_dict_set(options, "reconnect", "1", 0);
  av_dict_set(options, "reconnect_streamed", "1", 0);
  av_dict_set(options, "reconnect_delay_max", "2", 0);
  /*
    IPTV ao vivo não pode deixar av_read_frame bloquear por muitos segundos.
    O log de travadas mostrou o clock acumulando dezenas de segundos enquanto
    o demuxer esperava dados. Timeouts menores fazem o player congelar menos
    e permitem o resync de live latency agir.
  */
  /*
    "timeout" is both the TCP connect timeout and the socket wait limit (libavformat/tcp.c). Reads
    during playback are bounded separately by the 900 ms IO guard around every av_read_frame (see
    NativeDecoder), which also aborts reconnects, so a longer value only affects opening. Opening
    runs on a background thread (App::streamProbeLoop) with the UI responsive, and the Switch's
    network stack plus some providers take several seconds to accept a connection: 3 s rejected
    connections that would have succeeded, and 10 s still cut off a provider measured taking
    7-9 s to accept TCP (plus a redirect to a second server). The whole open is bounded by
    kOpenBudgetMs through the interrupt callback, and B cancels it immediately.
  */
  av_dict_set(options, "timeout", "15000000", 0);
  av_dict_set(options, "rw_timeout", "2000000", 0);
  av_dict_set(options, "fflags", "nobuffer", 0);
  av_dict_set(options, "flags", "low_delay", 0);
  av_dict_set(options, "max_delay", "500000", 0);
  av_dict_set(options, "analyzeduration", "1000000", 0);
  av_dict_set(options, "probesize", "65536", 0);
}

int openLiveInput(
  NativeDemuxer::Impl *impl,
  const std::string &url,
  const char *userAgent,
  bool browserHeaders = false
) {
  AVFormatContext **format = &impl->format;
  AVDictionary *options = nullptr;
  setLiveInputOptions(&options, url, userAgent, browserHeaders);

  // Allocate the context first so the interrupt callback is active while connecting: without it
  // avformat_open_input could not be cancelled nor bounded (DNS + connect + redirects + headers).
  *format = avformat_alloc_context();
  if (!*format) {
    av_dict_free(&options);
    return AVERROR(ENOMEM);
  }
  installInterruptCallback(impl);

  int ret = avformat_open_input(
    format,
    url.c_str(),
    nullptr,
    &options
  );

  av_dict_free(&options);
  return ret;
}

int openLiveInputWithHttpCompatibilityRetries(
  NativeDemuxer::Impl *impl,
  const std::string &url,
  const char *normalUserAgent,
  const char *browserUserAgent
) {
  int ret = openLiveInput(impl, url, normalUserAgent, false);

  if (ret < 0 && shouldRetryWithBrowserHeaders(ret) && !impl->ioInterrupted) {
    logLinef(
      "[KBORE][NETWORK][HTTP] retrying stream with browser-compatible headers url=%s reason=%s",
      url.c_str(),
      ffmpegError(ret).c_str()
    );

    if (impl->format) {
      avformat_close_input(&impl->format);
      impl->format = nullptr;
    }

    const int browserRet = openLiveInput(impl, url, browserUserAgent, true);
    if (browserRet >= 0) {
      logLine("[KBORE][NETWORK][HTTP] browser-compatible headers opened stream successfully");
      return browserRet;
    }

    logLinef(
      "[KBORE][NETWORK][HTTP] browser-compatible headers failed error=%s",
      ffmpegError(browserRet).c_str()
    );
    ret = browserRet;
  }

  return ret;
}

/*
  HLS master playlists list several renditions. Opened as-is, FFmpeg's HLS demuxer downloads every
  variant playlist and probes segments of every variant (~16 HTTPS requests for a 4-variant
  stream), each a new TCP + TLS handshake on the Switch: a channel that opens instantly in a
  browser (which fetches one variant) ran past the 25 s connect budget. Read the master here, pick
  one variant like a browser player does, and open that media playlist directly. Masters with
  separate audio renditions (EXT-X-MEDIA ... URI=) keep the full path, since a single media
  playlist would lose their audio.
*/
std::string resolveRelativeUrl(const std::string &base, const std::string &ref) {
  if (ref.find("://") != std::string::npos) return ref;
  const size_t schemeEnd = base.find("://");
  if (schemeEnd == std::string::npos) return std::string();
  if (ref.rfind("//", 0) == 0) return base.substr(0, schemeEnd + 1) + ref;
  const size_t pathStart = base.find('/', schemeEnd + 3);
  const std::string origin = pathStart == std::string::npos ? base : base.substr(0, pathStart);
  if (!ref.empty() && ref[0] == '/') return origin + ref;
  std::string dir = base.substr(0, base.find_first_of("?#"));
  const size_t slash = dir.rfind('/');
  if (slash == std::string::npos || slash < schemeEnd + 3) return origin + "/" + ref;
  return dir.substr(0, slash + 1) + ref;
}

std::string hlsAttribute(const std::string &line, const char *name) {
  const std::string key = std::string(name) + "=";
  size_t pos = 0;
  while ((pos = line.find(key, pos)) != std::string::npos) {
    if (pos == 0 || line[pos - 1] == ':' || line[pos - 1] == ',') {
      pos += key.size();
      if (pos < line.size() && line[pos] == '"') {
        const size_t end = line.find('"', pos + 1);
        return line.substr(pos + 1, end == std::string::npos ? std::string::npos : end - pos - 1);
      }
      return line.substr(pos, line.find(',', pos) - pos);
    }
    pos += key.size();
  }
  return std::string();
}

std::vector<HlsVariant> readHlsVariants(NativeDemuxer::Impl *impl, const std::string &url, const char *userAgent) {
  const std::string path = toLowerAscii(url.substr(0, url.find_first_of("?#")));
  if (path.size() < 5 || path.compare(path.size() - 5, 5, ".m3u8") != 0) {
    return {};
  }

  AVDictionary *options = nullptr;
  av_dict_set(&options, "user_agent", userAgent, 0);
  av_dict_set(&options, "timeout", "15000000", 0);
  AVIOInterruptCB interrupt{demuxInterruptCallback, impl};
  AVIOContext *io = nullptr;
  const long long started = steadyNowMs();
  int ret = avio_open2(&io, url.c_str(), AVIO_FLAG_READ, &interrupt, &options);
  av_dict_free(&options);
  if (ret < 0 || !io) {
    return {};
  }

  std::string text;
  char buffer[4096];
  while (text.size() < 512 * 1024) {
    const int n = avio_read(io, reinterpret_cast<unsigned char *>(buffer), sizeof(buffer));
    if (n <= 0) break;
    text.append(buffer, static_cast<size_t>(n));
  }

  std::string base = url;
  uint8_t *location = nullptr;
  if (av_opt_get(io, "location", AV_OPT_SEARCH_CHILDREN, &location) >= 0 && location) {
    if (location[0] != '\0') base = reinterpret_cast<const char *>(location);
    av_free(location);
  }
  avio_closep(&io);

  if (text.find("#EXT-X-STREAM-INF") == std::string::npos) {
    return {};
  }

  std::vector<HlsVariant> variants;
  std::istringstream lines(text);
  std::string line;
  bool pending = false;
  HlsVariant current;
  while (std::getline(lines, line)) {
    if (!line.empty() && line.back() == '\r') line.pop_back();
    if (line.rfind("#EXT-X-MEDIA:", 0) == 0 && hlsAttribute(line, "TYPE") == "AUDIO" &&
        !hlsAttribute(line, "URI").empty()) {
      return {};  // separate audio renditions: let the HLS demuxer handle them
    }
    if (line.rfind("#EXT-X-STREAM-INF:", 0) == 0) {
      current = HlsVariant{};
      current.bandwidth = std::atoll(hlsAttribute(line, "BANDWIDTH").c_str());
      const std::string resolution = hlsAttribute(line, "RESOLUTION");
      const size_t x = resolution.find('x');
      if (x != std::string::npos) current.height = std::atoi(resolution.c_str() + x + 1);
      pending = true;
      continue;
    }
    if (pending && !line.empty() && line[0] != '#') {
      current.url = resolveRelativeUrl(base, line);
      if (!current.url.empty()) variants.push_back(current);
      pending = false;
    }
  }

  std::stable_sort(variants.begin(), variants.end(), [](const HlsVariant &a, const HlsVariant &b) {
    return a.bandwidth < b.bandwidth;
  });
  logLinef(
    "[KBORE][NETWORK][HLS] master with %d variant(s) read in %lld ms",
    static_cast<int>(variants.size()),
    steadyNowMs() - started
  );
  return variants;
}

// Process-wide estimate of the real download speed (kbps), fed by every reader, so the next
// channel opens at a quality the connection can carry.
std::atomic<int> gDownloadEstimateKbps{0};

void feedDownloadEstimate(int kbps) {
  if (kbps <= 0) return;
  const int previous = gDownloadEstimateKbps.load();
  gDownloadEstimateKbps = previous <= 0 ? kbps : static_cast<int>(previous * 0.6 + kbps * 0.4);
}




int64_t durationFromFormatMs(AVFormatContext *format) {
  if (!format) {
    return 0;
  }

  if (format->duration != AV_NOPTS_VALUE && format->duration > 0) {
    return av_rescale(format->duration, 1000, AV_TIME_BASE);
  }

  int64_t bestMs = 0;

  for (unsigned int i = 0; i < format->nb_streams; ++i) {
    AVStream *stream = format->streams[i];

    if (!stream || stream->duration == AV_NOPTS_VALUE || stream->duration <= 0) {
      continue;
    }

    AVRational milliseconds{1, 1000};
    const int64_t streamMs = av_rescale_q(stream->duration, stream->time_base, milliseconds);

    if (streamMs > bestMs) {
      bestMs = streamMs;
    }
  }

  return bestMs;
}

int64_t startTimeFromFormatMs(AVFormatContext *format) {
  if (!format) {
    return 0;
  }

  if (format->start_time != AV_NOPTS_VALUE && format->start_time > 0) {
    return av_rescale(format->start_time, 1000, AV_TIME_BASE);
  }

  int64_t bestMs = -1;

  for (unsigned int i = 0; i < format->nb_streams; ++i) {
    AVStream *stream = format->streams[i];

    if (!stream || stream->start_time == AV_NOPTS_VALUE || stream->start_time < 0) {
      continue;
    }

    AVRational milliseconds{1, 1000};
    const int64_t streamMs = av_rescale_q(stream->start_time, stream->time_base, milliseconds);

    if (bestMs < 0 || streamMs < bestMs) {
      bestMs = streamMs;
    }
  }

  return bestMs > 0 ? bestMs : 0;
}

bool formatCanSeek(AVFormatContext *format) {
  if (!format) {
    return false;
  }

  if (durationFromFormatMs(format) <= 0) {
    return false;
  }

  if (format->pb && (format->pb->seekable & AVIO_SEEKABLE_NORMAL)) {
    return true;
  }

  // HLS VOD and some HTTP sources do not always expose AVIO_SEEKABLE_NORMAL,
  // but av_seek_frame can still seek using the demuxer. Treat finite duration
  // as seekable and let seekToMs() report precise failure if unsupported.
  return true;
}

std::string codecName(AVCodecID codecId) {
  const char *name = avcodec_get_name(codecId);

  if (name && name[0] != '\0') {
    return name;
  }

  const AVCodecDescriptor *descriptor = avcodec_descriptor_get(codecId);

  if (descriptor && descriptor->name) {
    return descriptor->name;
  }

  return "unknown";
}

int audioChannels(const AVCodecParameters *params) {
#if LIBAVUTIL_VERSION_MAJOR >= 57
  return params->ch_layout.nb_channels;
#else
  return params->channels;
#endif
}

NativeStreamInfo buildVideoInfo(int index, const AVCodecParameters *params) {
  NativeStreamInfo info;

  info.exists = true;
  info.index = index;
  info.type = "video";
  info.codecName = codecName(params->codec_id);
  info.width = params->width;
  info.height = params->height;

  return info;
}

NativeStreamInfo buildAudioInfo(int index, const AVCodecParameters *params) {
  NativeStreamInfo info;

  info.exists = true;
  info.index = index;
  info.type = "audio";
  info.codecName = codecName(params->codec_id);
  info.sampleRate = params->sample_rate;
  info.channels = audioChannels(params);

  return info;
}

#endif

} // namespace

NativeDemuxer::NativeDemuxer() {
#ifdef NSTV_USE_FFMPEG
  impl_ = new Impl();
  avformat_network_init();
#endif
}

NativeDemuxer::~NativeDemuxer() {
  close();

#ifdef NSTV_USE_FFMPEG
  avformat_network_deinit();

  delete impl_;
  impl_ = nullptr;
#endif
}

void NativeDemuxer::resetState() {
  open_ = false;

  url_.clear();
  error_.clear();
  summary_.clear();

  video_ = NativeStreamInfo{};
  audio_ = NativeStreamInfo{};
}

bool NativeDemuxer::open(const std::string &url) {
  close();

  resetState();

  url_ = url;

#ifndef NSTV_USE_FFMPEG
  error_ = "NativeDemuxer requires NSTV_USE_FFMPEG.";
  return false;
#else
  if (!impl_) {
    error_ = "NativeDemuxer internal state is unavailable.";
    return false;
  }

  // One budget for the whole connection step (redirects, header retry, HTTPS fallbacks).
  beginIoGuard(kOpenBudgetMs);
  [[maybe_unused]] OpenTrace openTrace;  // logs FFmpeg's connect/request stages for this open (dev builds)

  int ret = AVERROR(EINVAL);
  bool openedVariant = false;
  std::string variantUrl;
  if (!skipVariantSelection_) {
    hlsVariants_ = readHlsVariants(impl_, url, "NSTV-NativeDemuxer/0.1");
    currentHlsVariant_ = -1;
    if (!hlsVariants_.empty()) {
      const int estimate = downloadEstimateKbps();
      currentHlsVariant_ = pickHlsVariant(hlsVariants_, estimate);
      const HlsVariant &chosen = hlsVariants_[static_cast<size_t>(currentHlsVariant_)];
      variantUrl = chosen.url;
      logLinef(
        "[KBORE][NETWORK][HLS] opening %dp %lld bps (estimate %d kbps)",
        chosen.height,
        static_cast<long long>(chosen.bandwidth),
        estimate
      );
    }
  }
  if (!variantUrl.empty() && !impl_->ioInterrupted) {
    ret = openLiveInputWithHttpCompatibilityRetries(
      impl_,
      variantUrl,
      "NSTV-NativeDemuxer/0.1",
      "Mozilla/5.0 (Nintendo Switch; Kbore/1.0) AppleWebKit/605.1.15"
    );
    openedVariant = ret >= 0;
    if (openedVariant) {
      url_ = variantUrl;
    }
    if (!openedVariant && !impl_->ioInterrupted) {
      logLinef("[KBORE][NETWORK][HLS] variant failed (%s); opening the master playlist", ffmpegError(ret).c_str());
      hlsVariants_.clear();
      currentHlsVariant_ = -1;
    }
  }

  if (!openedVariant && !impl_->ioInterrupted) {
    ret = openLiveInputWithHttpCompatibilityRetries(
      impl_,
      url,
      "NSTV-NativeDemuxer/0.1",
      "Mozilla/5.0 (Nintendo Switch; Kbore/1.0) AppleWebKit/605.1.15"
    );
  }

  const bool httpsProtocolMissing =
    ret < 0 && !impl_->ioInterrupted && startsWithHttps(url) && isProtocolNotFound(ret);

  if (httpsProtocolMissing) {
    std::vector<std::string> fallbacks;
    const std::string withPort = httpFallbackUrl(url);
    const std::string withoutPort = httpFallbackUrlWithoutExplicitPort(url);
    addUniqueFallback(fallbacks, withPort);
    addUniqueFallback(fallbacks, rewriteNestedHttpsToHttp(withPort));
    addUniqueFallback(fallbacks, withoutPort);
    addUniqueFallback(fallbacks, rewriteNestedHttpsToHttp(withoutPort));

    int lastFallbackRet = ret;
    std::string lastTriedFallback;

    for (const std::string &fallback : fallbacks) {
      if (impl_->ioInterrupted) {
        break;
      }

      if (fallback.empty() || fallback == url || fallback == lastTriedFallback) {
        continue;
      }

      lastTriedFallback = fallback;

      if (fallback != fallbacks.front()) {
        logLinef(
          "[KBORE][NETWORK][HTTPS] retrying HTTP fallback without explicit HTTPS port url=%s",
          fallback.c_str()
        );
      } else {
        logLinef(
          "[KBORE][NETWORK][HTTPS] FFmpeg HTTPS protocol unavailable; retrying HTTP fallback url=%s",
          fallback.c_str()
        );
      }

      if (impl_->format) {
        avformat_close_input(&impl_->format);
        impl_->format = nullptr;
      }

      const int fallbackRet = openLiveInputWithHttpCompatibilityRetries(
        impl_,
        fallback,
        "NSTV-NativeDemuxer/0.1",
        "Mozilla/5.0 (Nintendo Switch; Kbore/1.0) AppleWebKit/605.1.15"
      );
      lastFallbackRet = fallbackRet;

      if (fallbackRet >= 0) {
        url_ = fallback;
        ret = fallbackRet;
        logLine("[KBORE][NETWORK][HTTPS] HTTP fallback opened stream successfully");
        break;
      }

      logLinef(
        "[KBORE][NETWORK][HTTPS] HTTP fallback failed error=%s",
        ffmpegError(fallbackRet).c_str()
      );
    }

    if (ret < 0) {
      ret = lastFallbackRet;
    }
  }

  const bool openInterrupted = impl_->ioInterrupted;
  endIoGuard();

  if (ret < 0) {
    error_ = "NativeDemuxer could not open input: " + ffmpegError(ret);
    if (impl_->abortRequested.load()) {
      error_ += " | cancelled";
    } else if (openInterrupted) {
      // Keep "timed out" in the text: App classifies it as a retryable timeout.
      error_ += " | connection timed out after " + std::to_string(kOpenBudgetMs / 1000) + " s";
    }

    if (httpsProtocolMissing) {
      error_ +=
        " | The stream URL uses HTTPS, but this FFmpeg build does not expose the https/tls protocol. "
        "Rebuild FFmpeg for Switch with TLS/HTTPS support or use an HTTP-compatible playlist/URL.";
    }

    if (isProtocolNotFound(ret)) {
      error_ += unsupportedProtocolMessage(url);
    }

    close();
    return false;
  }

  installInterruptCallback(impl_);

  // Slower on the Switch's FFmpeg than on a PC; runs in the background connect step. HLS reads
  // the first segment(s) here, each a new request to a possibly slow server.
  beginIoGuard(8000);
  ret = avformat_find_stream_info(impl_->format, nullptr);
  const bool streamInfoInterrupted = wasIoInterrupted();
  endIoGuard();

  if (ret < 0) {
    error_ = "NativeDemuxer could not read stream info: " + ffmpegError(ret);
    if (streamInfoInterrupted) {
      error_ += " | interrupted by IO guard";
    }
    close();
    return false;
  }

  for (unsigned int i = 0; i < impl_->format->nb_streams; ++i) {
    AVStream *stream = impl_->format->streams[i];

    if (!stream || !stream->codecpar) {
      continue;
    }

    AVCodecParameters *params = stream->codecpar;

    if (params->codec_type == AVMEDIA_TYPE_VIDEO && !video_.exists) {
      video_ = buildVideoInfo(static_cast<int>(i), params);
      continue;
    }

    if (params->codec_type == AVMEDIA_TYPE_AUDIO && !audio_.exists) {
      audio_ = buildAudioInfo(static_cast<int>(i), params);
      continue;
    }
  }

  if (!video_.exists && !audio_.exists) {
    error_ = "NativeDemuxer did not find video or audio streams.";
    close();
    return false;
  }

  if (!video_.exists && audio_.exists) {
    logLinef(
      "[KBORE][PLAYBACK][AUDIO_ONLY] demuxer opened audio-only stream codec=%s stream=%d url=%s",
      audio_.codecName.c_str(),
      audio_.index,
      url_.c_str()
    );
  }

  std::ostringstream out;

  if (video_.exists) {
    out
      << "video="
      << video_.codecName
      << " "
      << video_.width
      << "x"
      << video_.height
      << " stream="
      << video_.index;
  } else {
    out << "video=none";
  }

  if (audio_.exists) {
    out
      << " | audio="
      << audio_.codecName
      << " "
      << audio_.channels
      << "ch "
      << audio_.sampleRate
      << "Hz"
      << " stream="
      << audio_.index;
  } else {
    out << " | audio=none";
  }

  out << " | streams=" << impl_->format->nb_streams;

  summary_ = out.str();
  open_ = true;
  startReader();

  return true;
#endif
}

void NativeDemuxer::close() {
#ifdef NSTV_USE_FFMPEG
  stopReader();
  endIoGuard();

  if (impl_ && impl_->format) {
    avformat_close_input(&impl_->format);
    impl_->format = nullptr;
  }
#endif

  open_ = false;
}

int64_t NativeDemuxer::durationMs() const {
#ifndef NSTV_USE_FFMPEG
  return 0;
#else
  return impl_ ? durationFromFormatMs(impl_->format) : 0;
#endif
}

int64_t NativeDemuxer::startTimeMs() const {
#ifndef NSTV_USE_FFMPEG
  return 0;
#else
  return impl_ ? startTimeFromFormatMs(impl_->format) : 0;
#endif
}

bool NativeDemuxer::canSeek() const {
#ifndef NSTV_USE_FFMPEG
  return false;
#else
  return impl_ ? formatCanSeek(impl_->format) : false;
#endif
}

void NativeDemuxer::beginIoGuard(int timeoutMs) {
#ifdef NSTV_USE_FFMPEG
  if (!impl_) {
    return;
  }

  impl_->ioInterrupted = false;

  if (timeoutMs <= 0) {
    impl_->ioDeadlineMs = 0;
    return;
  }

  impl_->ioDeadlineMs = steadyNowMs() + std::max(50, timeoutMs);

  if (impl_->format) {
    installInterruptCallback(impl_);
  }
#else
  (void)timeoutMs;
#endif
}

void NativeDemuxer::endIoGuard() {
#ifdef NSTV_USE_FFMPEG
  if (!impl_) {
    return;
  }

  impl_->ioDeadlineMs = 0;
#endif
}

void NativeDemuxer::requestAbort() {
#ifdef NSTV_USE_FFMPEG
  if (impl_) {
    impl_->abortRequested = true;
  }
#endif
}

bool NativeDemuxer::wasIoInterrupted() const {
#ifdef NSTV_USE_FFMPEG
  return impl_ && impl_->ioInterrupted;
#else
  return false;
#endif
}

bool NativeDemuxer::seekToMs(int64_t positionMs) {
#ifndef NSTV_USE_FFMPEG
  error_ = "NativeDemuxer seek requires NSTV_USE_FFMPEG.";
  return false;
#else
  if (!impl_ || !impl_->format || !open_) {
    error_ = "NativeDemuxer seek requires an open input.";
    return false;
  }

  if (positionMs < 0) {
    positionMs = 0;
  }

  const int64_t duration = durationMs();

  if (duration > 0 && positionMs > duration) {
    positionMs = duration;
  }

  const int64_t targetUs = av_rescale(positionMs + startTimeMs(), AV_TIME_BASE, 1000);

  // The reader owns the format context while it runs: stop it, seek, drop what it had queued.
  stopReader();

  beginIoGuard(1800);
  int ret = av_seek_frame(impl_->format, -1, targetUs, AVSEEK_FLAG_BACKWARD);

  if (ret < 0 && !wasIoInterrupted() && video_.exists) {
    AVStream *stream = impl_->format->streams[video_.index];

    if (stream) {
      AVRational microseconds{1, AV_TIME_BASE};
      const int64_t streamTs = av_rescale_q(targetUs, microseconds, stream->time_base);
      ret = av_seek_frame(impl_->format, video_.index, streamTs, AVSEEK_FLAG_BACKWARD);
    }
  }

  const bool interrupted = wasIoInterrupted();
  endIoGuard();

  startReader();

  if (ret < 0 || interrupted) {
    error_ = "NativeDemuxer could not seek: " + (interrupted ? std::string("interrupted by IO guard") : ffmpegError(ret));
    return false;
  }

  return true;
#endif
}

void NativeDemuxer::requestSeek(int64_t positionMs) {
#ifdef NSTV_USE_FFMPEG
  if (!impl_ || !impl_->format || !open_) {
    return;
  }
  positionMs = std::max<int64_t>(0, positionMs);
  const int64_t duration = durationMs();
  if (duration > 0 && positionMs > duration) {
    positionMs = duration;
  }

  {
    std::lock_guard<std::mutex> lock(impl_->queueMutex);
    for (AVPacket *packet : impl_->queue) {
      av_packet_free(&packet);
    }
    impl_->queue.clear();
    impl_->queuedBytes = 0;
    impl_->lastQueuedVideoMs = -1;
    impl_->lastTakenVideoMs = -1;
    impl_->firstQueuedVideoMs = -1;
    impl_->pendingSeekUs = av_rescale(positionMs + startTimeMs(), AV_TIME_BASE, 1000);
    impl_->seekState = 1;
    impl_->seekError.clear();
    ++impl_->seekGeneration;
    impl_->seekPending = true;  // also interrupts the read or seek the reader is blocked in
    impl_->queueCv.notify_all();
  }

  if (!impl_->reader.joinable()) {
    startReader();
  }
#else
  (void)positionMs;
#endif
}

int NativeDemuxer::seekStatus() {
#ifdef NSTV_USE_FFMPEG
  if (!impl_) {
    return 0;
  }
  std::lock_guard<std::mutex> lock(impl_->queueMutex);
  if (impl_->seekState < 0) {
    error_ = "NativeDemuxer could not seek: " + impl_->seekError;
  }
  return impl_->seekState;
#else
  return 0;
#endif
}

/*
  Network reads run on their own thread, like any streaming player (a browser's hls.js fetches
  segments in the background too). They used to run inside update() on the render thread, bounded
  by a 900 ms IO guard to keep the UI smooth; but fetching the next HLS segment means opening a
  connection and downloading ~1-2 MB, which on a slow or lossy network takes longer than that, so
  every attempt was aborted and live HLS froze after its first segment. The reader keeps a bounded
  queue filled; decoding takes packets from it without blocking.
*/
#ifdef NSTV_USE_FFMPEG
namespace {

// An interrupted read leaves AVERROR_EXIT on the AVIOContext as a sticky error; every later read
// fails with "Immediate exit requested" until it is cleared.
void clearStickyInterrupt(NativeDemuxer::Impl *impl) {
  if (impl->format && impl->format->pb && impl->format->pb->error == AVERROR_EXIT) {
    impl->format->pb->error = 0;
    impl->format->pb->eof_reached = 0;
  }
}

// Runs on the reader thread. If a newer seek arrives meanwhile the interrupt callback cuts this
// one short and the reader picks up the new target on its next turn.
void runPendingSeek(NativeDemuxer::Impl *impl) {
  int64_t targetUs = 0;
  {
    std::lock_guard<std::mutex> lock(impl->queueMutex);
    targetUs = impl->pendingSeekUs;
  }
  const long long started = steadyNowMs();
  clearStickyInterrupt(impl);
  impl->ioInterrupted = false;
  impl->seekDeadlineMs = started + 8000;

  int ret = av_seek_frame(impl->format, -1, targetUs, AVSEEK_FLAG_BACKWARD);
  if (ret < 0 && !impl->ioInterrupted && impl->videoStreamIndex >= 0 &&
      impl->videoStreamIndex < static_cast<int>(impl->format->nb_streams)) {
    AVStream *stream = impl->format->streams[impl->videoStreamIndex];
    AVRational microseconds{1, AV_TIME_BASE};
    ret = av_seek_frame(impl->format, impl->videoStreamIndex,
      av_rescale_q(targetUs, microseconds, stream->time_base), AVSEEK_FLAG_BACKWARD);
  }
  const bool timedOut = impl->ioInterrupted && !impl->seekPending.load() && !impl->readerStop.load();
  impl->seekDeadlineMs = 0;
  clearStickyInterrupt(impl);

  if (impl->seekPending.load() || impl->readerStop.load()) {
    logLinef("[KBORE][PLAYBACK][READER] seek superseded after %lld ms", steadyNowMs() - started);
    return;  // a newer target is waiting (or we are closing): its result is the one that counts
  }

  std::lock_guard<std::mutex> lock(impl->queueMutex);
  for (AVPacket *packet : impl->queue) {
    av_packet_free(&packet);
  }
  impl->queue.clear();
  impl->queuedBytes = 0;
  impl->lastQueuedVideoMs = -1;
  impl->lastTakenVideoMs = -1;
  impl->firstQueuedVideoMs = -1;
  if (ret < 0 || timedOut) {
    impl->seekState = ret < 0 ? ret : AVERROR(ETIMEDOUT);
    impl->seekError = timedOut ? std::string("seek timed out") : ffmpegError(ret);
  } else {
    impl->seekState = 0;
  }
  impl->queueCv.notify_all();
  logLinef("[KBORE][PLAYBACK][READER] seek done in %lld ms%s", steadyNowMs() - started,
    impl->seekState < 0 ? (" | failed: " + impl->seekError).c_str() : "");
}

}  // namespace
#endif

void NativeDemuxer::startReader() {
#ifdef NSTV_USE_FFMPEG
  if (!impl_ || !impl_->format || impl_->reader.joinable()) {
    return;
  }

  {
    std::lock_guard<std::mutex> lock(impl_->queueMutex);
    impl_->readerResult = 0;
    impl_->lastQueuedVideoMs = -1;
    impl_->lastTakenVideoMs = -1;
    impl_->firstQueuedVideoMs = -1;
  }
  impl_->videoStreamIndex = video_.exists ? video_.index : -1;
  impl_->readerStop = false;
  // Stopping the reader interrupts its read, and AVIOContext keeps that AVERROR_EXIT as a sticky
  // error: after a seek every read failed with "Immediate exit requested" until the reader gave
  // up. Clear it before reading again.
  clearStickyInterrupt(impl_);
  endIoGuard();

  Impl *impl = impl_;
  impl_->reader = std::thread([impl]() {
    constexpr size_t kMaxQueuedBytes = 16 * 1024 * 1024;
    constexpr size_t kMaxQueuedPackets = 4000;
    constexpr int kMaxConsecutiveErrors = 80;
    int consecutiveErrors = 0;
    int result = 0;
    long long statsStartMs = steadyNowMs();
    size_t statsBytes = 0;
    // Download speed is measured only while data keeps arriving (gaps under 600 ms), so the
    // idle wait for the next live segment does not count as a slow network.
    long long lastPacketMs = 0;
    long long activeMs = 0;
    size_t activeBytes = 0;

    // At the end of the stream (or after giving up on errors) stay parked instead of exiting,
    // so a seek requested later can still run. Returns false when the reader must stop.
    auto parkUntilSeek = [&](int code) {
      std::unique_lock<std::mutex> lock(impl->queueMutex);
      impl->readerResult = code;
      impl->queueCv.notify_all();
      // Timed wait: stopReader() sets readerStop without taking the lock.
      while (!impl->readerStop.load() && !impl->seekPending.load()) {
        impl->queueCv.wait_for(lock, std::chrono::milliseconds(200));
      }
      if (impl->readerStop.load()) return false;
      impl->readerResult = 0;
      consecutiveErrors = 0;
      return true;
    };

    while (!impl->readerStop.load()) {
      if (impl->seekPending.exchange(false)) {
        runPendingSeek(impl);
        consecutiveErrors = 0;
        lastPacketMs = 0;
        continue;
      }

      {
        std::unique_lock<std::mutex> lock(impl->queueMutex);
        impl->queueCv.wait_for(lock, std::chrono::milliseconds(100), [impl]() {
          return impl->readerStop.load() || impl->seekPending.load() ||
            (impl->queuedBytes < kMaxQueuedBytes && impl->queue.size() < kMaxQueuedPackets);
        });
        if (impl->readerStop.load()) break;
        if (impl->seekPending.load()) continue;
        if (impl->queuedBytes >= kMaxQueuedBytes || impl->queue.size() >= kMaxQueuedPackets) continue;
      }

      AVPacket *packet = av_packet_alloc();
      if (!packet) {
        result = AVERROR(ENOMEM);
        break;
      }

      const unsigned generation = impl->seekGeneration.load();
      const int ret = av_read_frame(impl->format, packet);
      if (ret >= 0 && (impl->seekPending.load() || impl->seekGeneration.load() != generation)) {
        av_packet_free(&packet);  // read from the position before a newer seek: drop it
        continue;
      }
      if (ret >= 0) {
        consecutiveErrors = 0;
        statsBytes += static_cast<size_t>(std::max(0, packet->size));
        {
          const long long arrivedMs = steadyNowMs();
          if (lastPacketMs > 0 && arrivedMs - lastPacketMs < 600) {
            activeMs += arrivedMs - lastPacketMs;
            activeBytes += static_cast<size_t>(std::max(0, packet->size));
          }
          lastPacketMs = arrivedMs;
          if (activeMs >= 3000) {
            feedDownloadEstimate(static_cast<int>(activeBytes * 8 / static_cast<size_t>(activeMs)));
            activeMs = 0;
            activeBytes = 0;
          }
        }
        const int64_t ptsMs = packet->stream_index == impl->videoStreamIndex
          ? packetPtsMs(impl->format, packet) : -1;
        size_t queuedBytes = 0;
        int64_t bufferedMs = -1;
        {
          std::lock_guard<std::mutex> lock(impl->queueMutex);
          impl->queuedBytes += static_cast<size_t>(std::max(0, packet->size));
          impl->queue.push_back(packet);
          if (ptsMs >= 0) {
            impl->lastQueuedVideoMs = ptsMs;
            if (impl->firstQueuedVideoMs < 0) impl->firstQueuedVideoMs = ptsMs;
          }
          queuedBytes = impl->queuedBytes;
          if (impl->lastQueuedVideoMs >= 0 && impl->lastTakenVideoMs >= 0) {
            bufferedMs = impl->lastQueuedVideoMs - impl->lastTakenVideoMs;
          }
          impl->queueCv.notify_all();
        }

        const long long now = steadyNowMs();
        if (now - statsStartMs >= 5000) {
          const double seconds = (now - statsStartMs) / 1000.0;
          logLinef(
            "[KBORE][PLAYBACK][READER] download %.0f kbps | estimate %d kbps | buffered %lld ms (%zu KB)",
            statsBytes * 8.0 / 1000.0 / seconds,
            gDownloadEstimateKbps.load(),
            static_cast<long long>(bufferedMs),
            queuedBytes / 1024
          );
          statsStartMs = now;
          statsBytes = 0;
        }
        continue;
      }

      av_packet_free(&packet);
      if (impl->readerStop.load()) break;
      if (impl->seekPending.load()) {
        clearStickyInterrupt(impl);  // the read was cut short for the seek, not a real error
        continue;
      }

      if (ret == AVERROR_EOF) {
        if (!parkUntilSeek(ret)) break;
        continue;
      }

      if (ret == AVERROR(EAGAIN)) {
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
        continue;
      }

      // An interrupt nobody asked for (a stale one left on the IO context): clear and retry.
      if (ret == AVERROR_EXIT && impl->format->pb && impl->format->pb->error == AVERROR_EXIT) {
        clearStickyInterrupt(impl);
        if (++consecutiveErrors < kMaxConsecutiveErrors) {
          std::this_thread::sleep_for(std::chrono::milliseconds(20));
          continue;
        }
      }

      // Live streams hit transient network errors; keep trying for a while before giving up.
      ++consecutiveErrors;
      if (consecutiveErrors == 1 || consecutiveErrors % 10 == 0) {
        logLinef("[KBORE][PLAYBACK][READER] read error #%d: %s", consecutiveErrors, ffmpegError(ret).c_str());
      }
      if (consecutiveErrors >= kMaxConsecutiveErrors) {
        if (!parkUntilSeek(ret)) break;
        continue;
      }
      std::this_thread::sleep_for(std::chrono::milliseconds(150));
    }

    std::lock_guard<std::mutex> lock(impl->queueMutex);
    impl->readerResult = result < 0 ? result : AVERROR_EXIT;
    impl->queueCv.notify_all();
  });
#endif
}

void NativeDemuxer::stopReader() {
#ifdef NSTV_USE_FFMPEG
  if (!impl_) {
    return;
  }

  if (impl_->reader.joinable()) {
    impl_->readerStop = true;  // also interrupts a blocking av_read_frame (interrupt callback)
    impl_->queueCv.notify_all();
    impl_->reader.join();
  }
  impl_->readerStop = false;

  std::lock_guard<std::mutex> lock(impl_->queueMutex);
  for (AVPacket *packet : impl_->queue) {
    av_packet_free(&packet);
  }
  impl_->queue.clear();
  impl_->queuedBytes = 0;
  impl_->readerResult = 0;
  // A seek the stopped reader never ran is dropped (the caller repositions on its own).
  impl_->seekPending = false;
  impl_->seekState = 0;
#endif
}

bool NativeDemuxer::openHlsVariant(const std::vector<HlsVariant> &variants, int index) {
  if (index < 0 || index >= static_cast<int>(variants.size())) {
    error_ = "NativeDemuxer: invalid HLS variant";
    return false;
  }
  const std::vector<HlsVariant> list = variants;  // open() resets state; keep our own copy
  skipVariantSelection_ = true;
  const bool ok = open(list[static_cast<size_t>(index)].url);
  skipVariantSelection_ = false;
  hlsVariants_ = list;
  currentHlsVariant_ = index;
  return ok;
}

int NativeDemuxer::downloadEstimateKbps() {
#ifdef NSTV_USE_FFMPEG
  return gDownloadEstimateKbps.load();
#else
  return 0;
#endif
}

int NativeDemuxer::pickHlsVariant(const std::vector<HlsVariant> &variants, int estimateKbps) {
  if (variants.empty()) return -1;
  // Before anything was measured assume a modest connection; then keep a 25% margin.
  const int64_t budgetBps = static_cast<int64_t>(estimateKbps > 0 ? estimateKbps : 2500) * 1000 * 3 / 4;
  int chosen = -1;
  for (int i = 0; i < static_cast<int>(variants.size()); ++i) {
    const HlsVariant &v = variants[static_cast<size_t>(i)];
    if (v.height > 1080) continue;
    if (v.bandwidth <= budgetBps) chosen = i;  // sorted ascending: keep the highest that fits
  }
  return chosen >= 0 ? chosen : 0;
}

int64_t NativeDemuxer::bufferedMs() const {
#ifdef NSTV_USE_FFMPEG
  if (!impl_) return 0;
  std::lock_guard<std::mutex> lock(impl_->queueMutex);
  if (impl_->lastQueuedVideoMs < 0) return 0;
  const int64_t from = impl_->lastTakenVideoMs >= 0 ? impl_->lastTakenVideoMs : impl_->firstQueuedVideoMs;
  return from >= 0 ? std::max<int64_t>(0, impl_->lastQueuedVideoMs - from) : 0;
#else
  return 0;
#endif
}

int64_t NativeDemuxer::lastTakenVideoPtsMs() const {
#ifdef NSTV_USE_FFMPEG
  if (!impl_) return -1;
  std::lock_guard<std::mutex> lock(impl_->queueMutex);
  return impl_->lastTakenVideoMs;
#else
  return -1;
#endif
}

int NativeDemuxer::emptyEvents() const {
#ifdef NSTV_USE_FFMPEG
  return impl_ ? impl_->emptyEvents.load() : 0;
#else
  return 0;
#endif
}

bool NativeDemuxer::prepareSwitchAfter(int64_t afterPtsMs, bool acceptAny) {
#ifdef NSTV_USE_FFMPEG
  if (!impl_ || !impl_->format || impl_->videoStreamIndex < 0) return false;
  std::lock_guard<std::mutex> lock(impl_->queueMutex);

  // Renditions of one live stream normally share timestamps. If these are far from the
  // previous stream's (different encoders), continuity is impossible: take the first keyframe.
  const bool misaligned = afterPtsMs >= 0 && impl_->lastQueuedVideoMs >= 0 &&
    std::llabs(impl_->lastQueuedVideoMs - afterPtsMs) > 120000;

  size_t index = 0;
  int64_t keyPts = -1;
  for (; index < impl_->queue.size(); ++index) {
    const AVPacket *packet = impl_->queue[index];
    if (packet->stream_index != impl_->videoStreamIndex || !(packet->flags & AV_PKT_FLAG_KEY)) continue;
    const int64_t pts = packetPtsMs(impl_->format, packet);
    if (pts < 0) continue;
    if (acceptAny || misaligned || afterPtsMs < 0 || pts > afterPtsMs) {
      keyPts = pts;
      break;
    }
  }
  if (keyPts < 0) return false;
  if (!acceptAny && impl_->lastQueuedVideoMs - keyPts < 1000) return false;

  for (size_t i = 0; i < index; ++i) {
    AVPacket *packet = impl_->queue.front();
    impl_->queue.pop_front();
    impl_->queuedBytes -= std::min(impl_->queuedBytes, static_cast<size_t>(std::max(0, packet->size)));
    av_packet_free(&packet);
  }
  impl_->lastTakenVideoMs = keyPts;
  impl_->queueCv.notify_all();
  return true;
#else
  (void)afterPtsMs;
  (void)acceptAny;
  return false;
#endif
}

void NativeDemuxer::setPacketWaitMs(int waitMs) {
#ifdef NSTV_USE_FFMPEG
  if (impl_) {
    impl_->packetWaitMs = std::max(0, waitMs);
  }
#else
  (void)waitMs;
#endif
}

#ifdef NSTV_USE_FFMPEG
int NativeDemuxer::readPacket(AVPacket *packet) {
  if (!impl_ || !packet) {
    return AVERROR(EINVAL);
  }

  std::unique_lock<std::mutex> lock(impl_->queueMutex);
  if (impl_->seekState == 1) {
    return 0;  // repositioning: whatever is read now belongs to the new position, not yet ready
  }
  const int waitMs = impl_->packetWaitMs.load();
  if (impl_->queue.empty() && impl_->readerResult == 0 && waitMs > 0) {
    impl_->queueCv.wait_for(lock, std::chrono::milliseconds(waitMs), [this]() {
      return !impl_->queue.empty() || impl_->readerResult != 0;
    });
  }

  if (impl_->queue.empty()) {
    return impl_->readerResult < 0 ? impl_->readerResult : 0;
  }

  AVPacket *queued = impl_->queue.front();
  impl_->queue.pop_front();
  if (queued->stream_index == impl_->videoStreamIndex) {
    const int64_t ptsMs = packetPtsMs(impl_->format, queued);
    if (ptsMs >= 0) impl_->lastTakenVideoMs = ptsMs;
  }
  if (impl_->queue.empty() && impl_->readerResult == 0) {
    ++impl_->emptyEvents;
  }
  if (impl_->queue.empty() && impl_->readerResult == 0 && steadyNowMs() - impl_->lastEmptyLogMs > 2000) {
    impl_->lastEmptyLogMs = steadyNowMs();
    logLine("[KBORE][PLAYBACK][READER] buffer ran empty (download slower than playback)");
  }
  impl_->queuedBytes -= std::min(impl_->queuedBytes, static_cast<size_t>(std::max(0, queued->size)));
  impl_->queueCv.notify_all();
  lock.unlock();

  av_packet_move_ref(packet, queued);
  av_packet_free(&queued);
  return 1;
}
#endif

#ifdef NSTV_USE_FFMPEG
AVFormatContext *NativeDemuxer::formatContext() const {
  return impl_ ? impl_->format : nullptr;
}
#endif

} // namespace nstv