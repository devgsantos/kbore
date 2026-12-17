#pragma once

#include "nstv/config.hpp"
#include "nstv/home_rows.hpp"
#include "nstv/models.hpp"
#include "nstv/parser_api_client.hpp"
#include "nstv/platform.hpp"
#include "nstv/storage.hpp"
#include "nstv/graphics.hpp"
#include "nstv/image_cache.hpp"
#include "nstv/player_backend.hpp"
#include "nstv/player_backend_factory.hpp"
#include "nstv/video_player.hpp"
#include <atomic>
#include <condition_variable>
#include <array>
#include <deque>
#include <map>
#include <mutex>
#include <cstddef>
#include <set>
#include <string>
#include <unordered_map>
#include <thread>
#include <memory>
#include <utility>
#include <vector>
#include <mutex>
#include <thread>

namespace nstv {

enum class ScreenId { Dashboard, Playlists, AddPlaylist, Player, Settings, Parental };
enum class FocusColumn { Playlist, Types, Categories, Channels, Home };

struct AppState {
  ScreenId screen = ScreenId::Dashboard;
  FocusColumn focus = FocusColumn::Types;

  Config config;
  Manifest manifest;
  bool hasManifest = false;
  std::vector<Channel> loadedChannels;
  int loadedPage = 1;
  int loadedTotal = 0;
  int loadedTotalPages = 1;
  std::string loadedCategoryKey;
  bool channelListLoading = false;
  std::string channelListLoadingKey;
  bool channelGridView = false;

  std::map<std::string, EpgPage> epgByChannel;
  std::map<std::string, long long> epgRefreshAttemptMsByKey;
  std::string currentEpgKey;
  bool currentEpgAvailable = false;
  std::map<std::string, VodDetails> vodDetailsByKey;
  std::set<std::string> vodDetailsAttemptedKeys;
  std::string currentVodDetailsKey;

  // Dynamic tree navigation. When manifest.nodes is available, the dashboard
  // behaves as a three-column tree browser:
  //   roots -> current folder children -> selected child preview/items.
  std::vector<int> nodePath;

  int selectedType = 0;
  int selectedCategory = 0;
  int selectedChannel = 0;
  int selectedAddOption = 0;
  int settingsScroll = 0;
  int selectedSettingsOption = 0;
  int settingsSection = 0;          // section shown in the settings content panel
  bool settingsInSections = true;   // focus on the section list (true) or on its options
  int pendingDeletePlaylist = -1;   // X pressed once on this playlist; a second X deletes it
  long long pendingDeleteAtMs = 0;
  int selectedParentalType = 0;
  int selectedParentalCategory = 0;
  bool parentalUnlocked = false;
  std::string parentalDeniedKey;

  std::set<std::string> favoriteIds;
  std::vector<Channel> favoriteChannels;
  MediaNode favoritesRootNode;
  TypeGroup favoritesTypeGroup;

  // The provider's newest titles, newest first, for the Home (Xtream lists only).
  std::vector<MediaNode> recentMovies;
  std::vector<MediaNode> recentSeries;

  // Search (node-tree playlists): a virtual root like Favorites, rail index 1.
  std::string searchQuery;           // last submitted query
  MediaNode searchRootNode;          // "All results" + one folder per content type
  TypeGroup searchTypeGroup;
  bool searchLoading = false;
  std::string message;
  bool loading = false;
  std::string loadingMessage;
  bool running = true;

  long long playerOverlayUntilMs = 0;
  bool playerStarted = false;
  bool playerFrameSeen = false;
  bool playerLoading = false;
  bool playerLoadFailed = false;
  std::string playerErrorMessage;
  bool hasPlaybackChannel = false;
  Channel playbackChannel;
  long long playbackStartedAtMs = 0;
  long long lastPlaybackInputMs = 0;
  long long lastSleepKeepAliveMs = 0;
};

class App {
public:
  App();
  ~App();
  int run();

private:
  struct EpgJob {
    Config config;
    Channel channel;
    std::string key;
    std::string manifestId;
    std::string source;
    Provider provider = Provider::M3u;
    std::string manualEpgUrl;
    int pageSize = 48;
    int epgOffsetMinutes = 0;
  };

  // Background folder (node children) loading; see ensureNodeChildrenLoaded().
  struct NodeLoadJob {
    Config config;
    std::string playlistId;
    std::string manifestId;
    std::string nodeId;
    std::string sourceUrl;
    Provider provider = Provider::M3u;
    StreamType type = StreamType::Live;
    int nextPage = 1;
  };

  struct NodeLoadPage {
    std::string manifestId;
    std::string nodeId;
    int pageNumber = 1;
    std::vector<MediaNode> items;
    int totalItems = 0;
    bool fromCache = false;
    bool last = false;
    bool failed = false;
    std::string error;
  };

  // Where the user was when a folder load started; the pending action is replayed only if they
  // are still there when the first page arrives.
  struct NavigationSnapshot {
    ScreenId screen = ScreenId::Dashboard;
    int selectedType = 0;
    std::vector<int> nodePath;
    int selectedCategory = 0;
    int selectedChannel = 0;
    FocusColumn focus = FocusColumn::Categories;
    bool operator==(const NavigationSnapshot &other) const {
      return screen == other.screen && selectedType == other.selectedType && nodePath == other.nodePath &&
        selectedCategory == other.selectedCategory && selectedChannel == other.selectedChannel && focus == other.focus;
    }
  };

  struct EpgResult {
    std::string manifestId;
    std::string key;
    Channel channel;
    EpgPage page;
    bool failed = false;  // request failed: no page, retry soon instead of after kEpgRetryIntervalMs
  };

  struct ChannelLoadJob {
    Config config;
    std::string manifestId;
    std::string source;
    Provider provider = Provider::M3u;
    StreamType type = StreamType::Live;
    std::string categoryId;
    std::string categoryKey;
    int page = 1;
    bool append = false;
  };

  struct ChannelLoadResult {
    std::string manifestId;
    std::string categoryKey;
    StreamType type = StreamType::Live;
    std::string categoryId;
    int page = 1;
    bool append = false;
    bool ok = false;
    ChannelPage pageData;
    std::string error;
  };

  struct VodDetailsJob {
    Config config;
    std::string manifestId;
    std::string source;
    Provider provider = Provider::M3u;
    Channel channel;
    std::string key;
    std::string language = "pt-BR";
  };

  struct VodDetailsResult {
    std::string manifestId;
    std::string key;
    Channel channel;
    bool ok = false;
    VodDetails details;
    std::string error;
  };

  struct NodeSelection {
    int selectedType = 0;
    std::vector<int> nodePath;
    int selectedCategory = 0;
    int selectedChannel = 0;
    FocusColumn focus = FocusColumn::Channels;
  };

  // The Home (home_screen.cpp): rows of favorites and recently added titles, shown when the rail's first entry is selected.
  static constexpr int kHomeDragNone = -2;
  struct HomeView {
    std::vector<HomeRow> rows;
    bool dirty = true;  // rebuild rows before the next use
    int row = 0;
    std::array<int, kHomeRowKinds> tile{};  // selected tile per HomeRowKind; tiles.size() = "See all"
    int targetY = 0;
    float scrollY = 0.0f;
    std::array<float, kHomeRowKinds> scrollX{};
    int dragRow = kHomeDragNone;  // row a touch drag started on; -1 = between rows
    bool dragHorizontal = false;
    int returnType = -1;     // rail entry opened by "See all": B there goes back to the Home
    bool browsing = false;   // a series opened from the Home is shown in the columns, under root
    MediaNode root;
    std::unordered_map<std::string, std::string> captions;  // titles shortened to the tile width
  };
  HomeView home_;

  bool selectedTypeIsHome() const;
  void goHome();
  void selectStartSection();
  void refreshHomeRows();
  bool isParentalBlockedOnHome(const MediaNode &node) const;
  const HomeRow *selectedHomeRow() const;
  const MediaNode *selectedHomeNode() const;
  void loadHomeEpg();
  void moveHomeTile(int delta);
  void moveHomeRow(int delta);
  bool handleHome(Button button);
  void openHomeTile();
  bool returnToHomeOnBack();
  int homeRowAt(int y) const;
  void handleHomeTouchTap(int x, int y);
  void handleHomeTouchDrag(int x, int y);
  const std::string &homeCaption(const std::string &value, int maxW);
  void renderHome();
  std::vector<std::pair<std::string, std::string>> homeHints() const;

  bool drawImageUrl(const std::string &url, int x, int y, int w, int h);
  void drawLogoOrFallback(const Channel &channel, int x, int y, int w, int h, bool folder = false, const std::string &fallbackLogo = std::string());
  void drawCard(int x, int y, int w, int h, int radius, bool selected, bool focused);
  void drawProgress(const Channel &ch, int x, int y, int w);
  void renderInfoStrip(const Channel *selectedChannel, const Channel *detailsChannel, const std::string &inheritedLogo, const std::string &position);

  void render();
  void paceFrame();
  void renderSettingsShell(int activeSection, bool sectionListFocused);
  // footerY < 0 uses the settings footer position.
  void renderFooterHints(const std::vector<std::pair<std::string, std::string>> &hints, const std::string &leftNote = "", int footerY = -1);
  bool epgProgressForChannel(const Channel &channel, float &progress) const;
  void openSettingsScreen(int section = 0, bool focusOptions = false);
  std::vector<int> settingsSectionOptions(int section) const;
  void startNativePlayback(const Channel &channel);
  void finishNativePlayback(const Channel &channel, std::unique_ptr<IPlayerBackend> player);
  void finishNativePlaybackResult(const Channel &channel, bool opened);
  void startStreamProbe(const Channel &channel, int attempt);
  void cancelStreamProbe();
  void abortRunningStreamProbe();
  void updateStreamProbe();
  void streamProbeLoop(std::string url);
  void renderSplashGraphic();
  void renderDashboard();
  void renderDashboardGraphic();
  void renderPlayerGraphic();
  void renderSettingsGraphic();
  void renderParentalGraphic();
  void renderLoadingOverlay(const std::string &message);
  void renderAddPlaylist();
  void renderPlayer();
  void renderSettings();
  void handle(Button button);
  void handleInput(const InputEvent &event);
  void handleTouchTap(int x, int y);
  void handleDashboardTouchTap(int x, int y);
  void handleDashboardTouchDrag(int x, int y);
  void handleSettingsTouchTap(int x, int y);
  void handleParentalTouchTap(int x, int y);
  void handleSecondaryTouchDrag(int x, int y);
  void handlePlayerTouchTap(int x, int y);
  void handlePlayerTouchDrag(int x, int y);
  void handleDashboard(Button button);
  void handleParental(Button button);

  bool touchActive_ = false;
  bool touchDragging_ = false;
  int touchFingerId_ = -1;
  int touchStartX_ = 0;
  int touchStartY_ = 0;
  int touchLastX_ = 0;
  int touchLastY_ = 0;
  bool playerTouchOverlayWasVisible_ = false;
  long long playerTouchLastSeekMs_ = 0;

  const PlaylistConfig *activePlaylist() const;
  std::string activePlaylistName() const;
  bool loadCachedPlaylist(const PlaylistConfig &playlist);
  void activatePlaylist(int index);
  void importPlaylist(const PlaylistConfig &playlist);
  void startPlaylistLoad(const PlaylistConfig &playlist, bool forceRefresh = false);
  void updatePlaylistLoad();
  bool playlistLoadActive() const;

  void updateCacheSave();
  bool cacheSaveActive() const;

  void addM3uPlaylist();
  void addXtreamPlaylist();
  void deletePlaylist(int index);

  void importM3u();
  void importXtream();
  void loadCategory(bool append = false);
  void playSelectedChannel();
  void openChannel(const Channel &channel);
  void resetLoadedChannels();
  void normalizeIndexes();
  void maybePreloadNextPage();
  void loadSelectedEpg(bool force = false, bool fetchRemote = true);
  void loadEpgForChannels(const std::vector<Channel> &channels);
  void loadVisibleEpgForChannelList();
  void startChannelWorker();
  void stopChannelWorker();
  void channelWorkerLoop();
  void drainFinishedChannelLoads();
  void startEpgWorker();
  void stopEpgWorker();
  void epgWorkerLoop();
  void startNodeLoadWorker();
  void stopNodeLoadWorker();
  void nodeLoadWorkerLoop();
  void drainFinishedNodeLoads();
  MediaNode *findNodeById(const std::string &nodeId);
  NavigationSnapshot navigationSnapshot() const;
  void drainFinishedEpg();
  std::string vodDetailsKeyForChannel(const Channel &channel) const;
  const VodDetails *cachedVodDetailsForChannel(const Channel &channel) const;
  void requestVodDetailsForChannel(const Channel &channel);
  bool vodDetailsBusy() const;
  void updateVodDetailsLoad();
  std::string channelEpgKey(const Channel &channel) const;
  std::vector<std::string> channelEpgKeys(const Channel &channel) const;
  const EpgPage *cachedEpgForChannel(const Channel &channel) const;
  std::string epgLineForChannel(const Channel &channel) const;
  std::string epgNowNextLine(const Channel &channel) const;
  void applyPlaybackSleepPolicy();
  void resetPlaybackSleepTimers();
  std::string playbackSleepWarningText(bool compact = false) const;

  std::vector<TypeGroup> visibleTypes() const;
  const TypeGroup *selectedTypeGroup() const;
  std::vector<Category> visibleCategoriesForSelectedType() const;
  const Category *selectedCategoryPtr() const;
  const Channel *selectedChannelPtr() const;

  bool usingNodeTree() const;
  const MediaNode *selectedRootNode() const;
  MediaNode *selectedRootNode();
  const MediaNode *nodeAtPath(const MediaNode *root, const std::vector<int> &path) const;
  MediaNode *nodeAtPath(MediaNode *root, const std::vector<int> &path);
  const MediaNode *currentNodeParent() const;
  MediaNode *currentNodeParent();
  const MediaNode *selectedCurrentNode() const;
  MediaNode *selectedCurrentNode();
  const MediaNode *selectedPreviewNode() const;
  MediaNode *selectedPreviewNode();
  std::vector<const MediaNode *> currentNodeChildren() const;
  std::vector<const MediaNode *> previewNodeChildren() const;
  std::string parentalKeyForCategory(StreamType type, const std::string &id, const std::string &name) const;
  std::string parentalKeyForCategory(const Category &category) const;
  std::string parentalKeyForNode(const MediaNode &node) const;
  ParentalRule parentalRuleForKey(const std::string &key) const;
  bool isParentalHidden(const std::string &key) const;
  bool isParentalLocked(const std::string &key) const;
  bool requestParentalUnlock(const std::string &key, const std::string &title);
  bool verifyParentalPin(const std::string &title, int maxAttempts = 3);
  void changeParentalPin();
  std::vector<const MediaNode *> filteredNodeChildren(const MediaNode *parent) const;
  std::vector<Category> parentalCategoriesForType(StreamType type) const;
  bool currentNodeChildrenAreItems() const;
  bool ensureNodeChildrenLoaded(MediaNode &node);
  const MediaNode *findLoadedCopy(const MediaNode &node) const;
  Channel channelFromNode(const MediaNode &node) const;
  bool resolveNodeSelectionForChannel(const Channel &channel, NodeSelection &selection) const;
  void applyNodeSelection(const NodeSelection &selection);
  void enterNode(const MediaNode &node, int childIndex);
  void playNode(const MediaNode &node);
  void loadFavoritesForActivePlaylist();
  MediaNode favoriteNodeForChannel(const Channel &channel) const;
  void rebuildFavoritesNode();
  std::string favoriteIdForChannel(const Channel &channel) const;
  bool isFavorite(const Channel &channel) const;
  bool toggleFavorite(const Channel &channel);
  bool selectedTypeIsFavorites() const;
  bool selectedTypeIsSearch() const;
  int favoritesTypeIndex() const;
  int firstContentTypeIndex() const;   // rail index of the playlist's first content type
  // Favorite identity for a tree node: playable items as channels, series shows as folders.
  bool canFavoriteNode(const MediaNode &node) const;
  Channel favoriteChannelForNode(const MediaNode &node) const;
  bool isFavoriteNode(const MediaNode &node) const;
  void promptSearch();
  void startSearch(const std::string &query);
  void updateSearchLoad();
  void rebuildSearchNode(const std::vector<MediaNode> &results);
  void clearSearch();
  bool favoritesRootSelected() const;
  std::string breadcrumbText() const;

  template <typename T, typename LabelFn>
  std::vector<std::string> buildWindowRows(
    const std::vector<T> &items,
    int selected,
    int width,
    int maxRows,
    LabelFn labelFn
  ) const;

  template <typename T, typename LabelFn>
  void printWindow(const std::string &title, const std::vector<T> &items, int selected, int width, LabelFn labelFn) const;

  static std::string crop(const std::string &value, std::size_t max);
  static std::string typeIcon(StreamType type, bool unicodeIcons);
  static std::string categoryIcon(const Category &category, bool unicodeIcons);
  static std::string channelIcon(const Channel &channel, bool unicodeIcons);
  static std::string providerLabel(Provider provider);
  static std::string screenTitle(ScreenId screen);

  ParserApiClient api_;
  AppState state_;
  Graphics gfx_;
  ImageCache imageCache_;
  std::unique_ptr<IPlayerBackend> player_;
  std::thread channelWorker_;
  std::mutex channelMutex_;
  std::condition_variable channelCv_;
  std::vector<ChannelLoadJob> channelQueue_;
  std::set<std::string> channelQueuedKeys_;
  std::vector<ChannelLoadResult> channelFinished_;
  std::atomic<bool> channelStop_{false};
  std::thread epgWorker_;
  std::thread epgWorker2_;
  std::mutex epgMutex_;
  std::condition_variable epgCv_;
  std::vector<EpgJob> epgQueue_;
  std::set<std::string> epgQueuedKeys_;
  std::vector<EpgResult> epgFinished_;
  std::atomic<bool> epgStop_{false};
  // Stream connection check before native playback (see openChannel).
  enum class StreamProbeState { Idle, Running, Reachable, Failed };
  std::thread streamProbeThread_;
  std::atomic<bool> streamProbeCancel_{false};
  std::atomic<StreamProbeState> streamProbeState_{StreamProbeState::Idle};
  std::mutex streamProbeMutex_;
  std::string streamProbeError_;       // guarded by streamProbeMutex_ (short, shown to the user)
  std::string streamProbeDetail_;      // guarded by streamProbeMutex_ (full error, for the log)
  bool streamProbeRetryable_ = false;  // guarded by streamProbeMutex_
  std::unique_ptr<IPlayerBackend> pendingPlayer_;  // owned by the connect thread while Running
  bool streamProbeQueued_ = false;     // UI thread: a channel waits for a cancelled connect to end
  // UI thread only.
  Channel streamProbeChannel_;
  int streamProbeAttempt_ = 0;
  long long streamProbeRetryAtMs_ = 0;
  static constexpr int kStreamProbeMaxAttempts = 2;

  // Memo for filteredNodeChildren() when parental "hidden" rules exist (UI thread only).
  struct FilteredChildrenCache {
    const MediaNode *parent = nullptr;
    const MediaNode *firstChild = nullptr;  // detects the children vector being reallocated
    std::size_t size = 0;
    std::string signature;                  // hidden rule keys + manifest id
    std::vector<const MediaNode *> result;
  };
  mutable std::array<FilteredChildrenCache, 2> filteredChildrenCache_;
  mutable std::size_t filteredChildrenCacheNext_ = 0;

  std::thread nodeLoadWorker_;
  std::mutex nodeLoadMutex_;
  std::condition_variable nodeLoadCv_;
  // Folders being paged in. Newest request first; a folder with more pages goes back to the end,
  // so opening another folder takes priority without abandoning the previous one.
  std::deque<NodeLoadJob> nodeLoadQueue_;
  std::vector<NodeLoadPage> nodeLoadFinished_;
  std::atomic<bool> nodeLoadStop_{false};
  // UI thread only.
  std::set<std::string> nodeLoadInFlight_;   // manifestId + ":" + nodeId still paging
  std::string nodeLoadReplayKey_;            // folder whose first page should replay the A press
  NavigationSnapshot nodeLoadSnapshot_;      // context of that A press
  uint64_t nodeLoadReplayInputCount_ = 0;    // inputCount_ at that A press
  uint64_t inputCount_ = 0;                  // every handled button/touch-down
  std::set<std::string> nodeChildrenEmpty_;  // those of nodeChildrenLoaded_ that had no items
  std::set<std::string> nodeChildrenLoaded_; // manifestId + ":" + nodeId, including empty folders

  std::thread searchThread_;
  mutable std::mutex searchMutex_;
  bool searchDone_ = false;          // worker finished; result waits for the UI thread
  bool searchFailed_ = false;
  std::string searchError_;
  std::string searchJobQuery_;
  std::string searchJobManifestId_;
  std::vector<MediaNode> searchResults_;

  std::thread vodDetailsThread_;
  mutable std::mutex vodDetailsMutex_;
  bool vodDetailsActive_ = false;
  bool vodDetailsDone_ = false;
  VodDetailsJob vodDetailsJob_;
  VodDetailsResult vodDetailsResult_;

  std::thread playlistLoadThread_;
  mutable std::mutex playlistLoadMutex_;
  bool playlistLoadActive_ = false;
  bool playlistLoadDone_ = false;
  bool playlistLoadSuccess_ = false;
  bool playlistLoadForceRefresh_ = false;
  PlaylistConfig playlistLoadPlaylist_;
  Manifest playlistLoadManifest_;
  std::vector<MediaNode> playlistLoadRecentMovies_;
  std::vector<MediaNode> playlistLoadRecentSeries_;
  std::string playlistLoadMessage_;
  std::string playlistLoadError_;

  std::thread cacheSaveThread_;
  mutable std::mutex cacheSaveMutex_;
  bool cacheSaveActive_ = false;
  bool cacheSaveDone_ = false;
  bool cacheSaveSuccess_ = false;
  std::string cacheSavePlaylistId_;
  std::string cacheSaveError_;
  std::size_t cacheSaveWritten_ = 0;
  std::size_t cacheSaveTotal_ = 0;

  bool splashVisible_ = true;
  long long splashStartedAtMs_ = 0;
  long long frameStartMs_ = 0;
  // UI thread only: last time each EPG key was queued, to throttle retries (see loadEpgForChannels).
  std::map<std::string, long long> epgAttemptedAtMs_;
  static constexpr long long kEpgRetryIntervalMs = 5 * 60 * 1000;
  static constexpr long long kEpgFailureRetryMs = 20 * 1000;
  std::vector<int> frameWorkSamples_;
  long long splashDurationMs_ = 1800;
};

} // namespace nstv
