#pragma once

#include "nstv/http_client.hpp"
#include "nstv/json.hpp"
#include "nstv/models.hpp"

#include <functional>
#include <memory>
#include <string>
#include <vector>

namespace nstv {

// Talks to the Xtream panel (player_api.php) straight from the console.
//
// Many providers answer requests from datacenter IPs (such as the parser's host) with a default
// nginx page, so the parser cannot read them. The console runs on the user's own network, which
// the provider accepts. Same approach as the Android app's XtreamDirectClient.
//
// Nodes have the ids and URLs the parser's /api/nodes endpoints give them, so favorites, parental
// rules and cached pages stay valid. streamId/tvgId are left empty for the same reason: favorite
// ids are built from them when present, and the parser never sent them for these nodes.
//
// The catalogs (tens of thousands of entries) are read item by item and stored on the SD card
// with one file per category, so opening a category reads only that file. Requests are made one at
// a time: parallel connections starve stream opening on the Switch.
class XtreamDirectClient {
public:
  using ProgressCallback = std::function<void(const std::string &message)>;

  // sourceUrl: PlaylistConfig::sourceUrl(), i.e. .../player_api.php?username=..&password=..
  explicit XtreamDirectClient(const std::string &sourceUrl, ProgressCallback progress = {});

  // Root nodes (live, movies, series) with their categories. Downloads and stores all catalogs.
  std::vector<MediaNode> loadRoots() const;

  // Items of a category (from the stored catalog, else from the provider) or a series' episodes.
  NodeChildrenPage loadNodeChildren(const std::string &nodeId, int page, int pageSize) const;

  // type: "live", "radio", "movies" or "series"; empty = all.
  NodeChildrenPage search(const std::string &query, const std::string &type, int page, int pageSize) const;

  // The newest movies or series by the provider's added date, newest first (at most 40). Reads the
  // short list stored with the catalog; never asks the provider. Empty when there is none.
  std::vector<MediaNode> recentlyAdded(const std::string &type) const;

  // False for a catalog stored before the newest lists were kept.
  bool hasRecentLists() const;
  // Stores empty lists where they are missing, so a failed upgrade is not tried on every launch.
  void markRecentLists() const;

  EpgPage loadShortEpg(const std::string &streamId, int limit) const;

  // The provider's own data; fields it does not have stay empty.
  VodDetails loadMovieInfo(const std::string &vodId) const;
  VodDetails loadSeriesInfo(const std::string &seriesId) const;

  const std::string &baseUrl() const { return baseUrl_; }

  // True for "type/category/id": a listing that comes from the stored catalog.
  static bool isCategoryNodeId(const std::string &nodeId);

  // The provider's numeric id in a live/movie channel built from a node or a favorite; may be empty.
  static std::string streamIdForChannel(const Channel &channel);

  // Deletes the stored catalogs of an account.
  static void removeStoredCatalog(const std::string &sourceUrl);

  struct Stream {
    std::string id;
    std::string name;
    std::string logo;
    std::string extension;
    bool radio = false;
    long long added = 0;  // epoch seconds, 0 = unknown; only used while a catalog is read
  };

  struct StoredCategory {
    std::string id;
    std::string name;
    int count = 0;
    bool listed = true;  // false: items point to it but the provider does not list it
  };

private:
  using StreamList = std::vector<Stream>;

  std::string apiUrl(const std::string &action, const std::string &extraKey = "", const std::string &extraValue = "") const;
  std::string typeDir(const std::string &type) const;
  std::string categoryPath(const std::string &type, const std::string &categoryId) const;
  std::string streamUrl(const std::string &type, const Stream &stream) const;

  Json requestJson(const std::string &url) const;
  void requestItems(const std::string &url, const std::function<void(const Json &item)> &onItem) const;
  std::vector<StoredCategory> requestCategories(const std::string &type) const;

  std::vector<StoredCategory> refreshCatalog(const std::string &type) const;
  bool readIndex(const std::string &type, std::vector<StoredCategory> &categories) const;
  std::shared_ptr<const StreamList> categoryStreams(const std::string &type, const std::string &categoryId) const;
  std::string categoryName(const std::string &type, const std::string &categoryId) const;

  MediaNode streamNode(
    const std::string &type,
    const std::string &categoryId,
    const std::string &categoryName,
    const Stream &stream
  ) const;
  std::vector<MediaNode> episodeNodes(const std::string &categoryId, const std::string &seriesId) const;

  void progress(const std::string &message) const;

  std::string baseUrl_;
  std::string username_;
  std::string password_;
  std::string catalogDir_;
  HttpClient http_;
  ProgressCallback progress_;
  mutable std::size_t downloadedBytes_ = 0;
};

// Lower-case text without accents, for sorting and search. Exposed for tests.
std::string foldText(const std::string &value);
// Titles come base64-encoded from most panels; text that is not base64 is returned as it is.
std::string decodeMaybeBase64(const std::string &value);

// Splits a JSON array that arrives in chunks into its object items. Exposed for tests.
class JsonItemStream {
public:
  explicit JsonItemStream(std::function<void(const Json &item)> onItem) : onItem_(std::move(onItem)) {}
  void feed(const char *data, std::size_t size);  // throws std::runtime_error on invalid data
  bool complete() const { return mode_ == Mode::Done; }

private:
  enum class Mode { Start, Array, Object, Done };
  std::function<void(const Json &item)> onItem_;
  Mode mode_ = Mode::Start;
  std::string buffer_;
  int depth_ = 0;
  bool inString_ = false;
  bool escaped_ = false;
};

} // namespace nstv
