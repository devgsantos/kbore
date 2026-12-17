#pragma once

#include <cstddef>
#include <functional>
#include <map>
#include <string>

namespace nstv {

struct HttpResponse {
  long status = 0;
  std::string body;
  std::string error;
  double totalTimeSeconds = 0.0;
  double downloadedBytes = 0.0;
  std::string contentEncoding;
  bool decodedByCurl = true;
};

using HttpProgressCallback = std::function<void(std::size_t downloadedBytes)>;

struct HttpGetOptions {
  std::string userAgent;
  long connectTimeoutSeconds = 20;
  long timeoutSeconds = 300;
  long stallSeconds = 30;  // give up after this long with almost no data
  HttpProgressCallback progress;
};

// Receives the (decompressed) body as it arrives; return false to stop the transfer.
using HttpBodySink = std::function<bool(const char *data, std::size_t size)>;

class HttpClient {
public:
  // The body goes to the sink only; HttpResponse::body stays empty. The query string is not logged:
  // Xtream URLs carry the account's password there.
  HttpResponse get(const std::string &url, const HttpGetOptions &options, const HttpBodySink &sink) const;

  HttpResponse postJson(
    const std::string &url,
    const std::string &jsonBody,
    const std::map<std::string, std::string> &headers,
    HttpProgressCallback progress = {},
    bool decodeResponse = true
  ) const;
};

} // namespace nstv
