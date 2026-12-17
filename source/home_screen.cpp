// The Home: rows of favorites and recently added titles shown beside the rail when its first entry is selected.
#include "nstv/app.hpp"
#include "nstv/dashboard_layout.hpp"
#include "nstv/i18n.hpp"

#include <algorithm>
#include <cmath>
#include <cstdlib>

namespace nstv {
namespace {

constexpr int kHomeX = kDashCatX;
constexpr int kHomeW = kDashChanX + kDashChanW - kDashCatX;
// Tiles are clipped to this area, inside the panel border.
constexpr int kViewX = kHomeX + 2;
constexpr int kViewY = kDashBodyY + 2;
constexpr int kViewW = kHomeW - 4;
constexpr int kViewH = kDashBodyH - 4;
constexpr int kPadX = 18;
constexpr int kPadY = 6;
constexpr int kRowTitleH = 35;
constexpr int kCaptionH = 24;
constexpr int kRowGap = 12;
constexpr int kTileGap = 14;
constexpr int kTileRadius = 10;

int tileWidth(HomeRowKind kind) { return kind == HomeRowKind::FavoriteChannels ? 150 : 108; }
int tileHeight(HomeRowKind kind) { return kind == HomeRowKind::FavoriteChannels ? 90 : 162; }
int tilePitch(HomeRowKind kind) { return tileWidth(kind) + kTileGap; }
int rowHeight(HomeRowKind kind) { return kRowTitleH + tileHeight(kind) + kCaptionH; }
// Every row ends with a "See all" tile.
int tileCount(const HomeRow &row) { return static_cast<int>(row.tiles.size()) + 1; }

int rowTop(const std::vector<HomeRow> &rows, int index) {
  int y = kPadY;
  for (int i = 0; i < index; ++i) y += rowHeight(rows[static_cast<std::size_t>(i)].kind) + kRowGap;
  return y;
}

void ease(float &value, float target) {
  value += (target - value) * 0.28f;
  if (std::fabs(target - value) < 0.75f) value = target;
}

bool isSeriesFolder(const MediaNode &node) { return node.hasChildren && node.url.empty(); }

} // namespace

bool App::selectedTypeIsHome() const {
  return state_.hasManifest && state_.selectedType == 0 && !home_.browsing;
}

void App::goHome() {
  home_.browsing = false;
  home_.returnType = -1;
  state_.selectedType = 0;
  state_.nodePath.clear();
  state_.selectedCategory = 0;
  resetLoadedChannels();
  refreshHomeRows();
  state_.focus = home_.rows.empty() ? FocusColumn::Types : FocusColumn::Home;
  normalizeIndexes();
  loadHomeEpg();
}

// A playlist was just opened: the Home when it has something to show, else the first content type.
void App::selectStartSection() {
  home_ = HomeView{};
  goHome();
  if (home_.rows.empty() && (!state_.manifest.nodes.empty() || !state_.manifest.types.empty())) {
    state_.selectedType = firstContentTypeIndex();
  }
}

// Rebuilds the rows when the favorites changed or another screen (parental rules, playback) was
// open, keeping the selection on the same row kind.
void App::refreshHomeRows() {
  if (!home_.dirty) return;
  home_.dirty = false;

  const bool hadRow = home_.row < static_cast<int>(home_.rows.size());
  const HomeRowKind previous = hadRow ? home_.rows[static_cast<std::size_t>(home_.row)].kind : HomeRowKind::FavoriteChannels;

  auto allowed = [this](std::vector<MediaNode> nodes) {
    nodes.erase(std::remove_if(nodes.begin(), nodes.end(), [this](const MediaNode &node) {
      return isParentalBlockedOnHome(node);
    }), nodes.end());
    return nodes;
  };
  std::vector<MediaNode> favorites;
  for (const Channel &channel : state_.favoriteChannels) favorites.push_back(favoriteNodeForChannel(channel));
  home_.rows = buildHomeRows(allowed(std::move(favorites)), allowed(state_.recentMovies), allowed(state_.recentSeries));
  for (HomeRow &row : home_.rows) {
    for (const MediaNode &node : row.tiles) row.favorite.push_back(!isRecentRow(row.kind) || isFavoriteNode(node));
  }
  home_.captions.clear();

  const int count = static_cast<int>(home_.rows.size());
  if (hadRow) {
    for (int i = 0; i < count; ++i) {
      if (home_.rows[static_cast<std::size_t>(i)].kind == previous) home_.row = i;
    }
  }
  home_.row = std::clamp(home_.row, 0, std::max(0, count - 1));
  for (const HomeRow &row : home_.rows) {
    int &tile = home_.tile[static_cast<std::size_t>(row.kind)];
    tile = std::clamp(tile, 0, static_cast<int>(row.tiles.size()) - 1);
  }
  if (home_.rows.empty() && state_.focus == FocusColumn::Home) state_.focus = FocusColumn::Types;
}

// Favorites lose their place in the playlist tree, so the category is recovered from what was saved
// with them. Locked categories count as blocked too: the Home is open to everyone.
bool App::isParentalBlockedOnHome(const MediaNode &node) const {
  if (state_.config.parentalRules.empty()) return false;

  const StreamType type = streamTypeFromString(node.type);
  bool hasRadioRoot = false;
  for (const MediaNode &root : state_.manifest.nodes) {
    hasRadioRoot = hasRadioRoot || streamTypeFromString(root.type) == StreamType::Radio;
  }
  const StreamType rootType = type == StreamType::Radio && !hasRadioRoot ? StreamType::Live : type;
  for (const MediaNode &root : state_.manifest.nodes) {
    if (streamTypeFromString(root.type) == rootType && parentalRuleForKey(parentalKeyForNode(root)) != ParentalRule::None) {
      return true;
    }
  }

  std::vector<std::string> categoryIds = {node.groupId};
  for (const std::string &id : {node.id, node.streamId}) {
    const std::string marker = "/category/";
    const std::size_t start = id.find(marker);
    if (start == std::string::npos) continue;
    const std::size_t from = start + marker.size();
    categoryIds.push_back(id.substr(from, id.find_first_of("/|", from) - from));
  }

  // Radio-like live channels are saved as radio while their category sits under live.
  std::vector<StreamType> types = {type};
  if (type == StreamType::Radio) types.push_back(StreamType::Live);
  if (type == StreamType::Live) types.push_back(StreamType::Radio);
  auto blocked = [&](StreamType ruleType, const std::string &id) {
    return !id.empty() && parentalRuleForKey(parentalKeyForCategory(ruleType, id, "")) != ParentalRule::None;
  };
  for (StreamType ruleType : types) {
    if (blocked(ruleType, node.group)) return true;
    for (const std::string &id : categoryIds) {
      if (id.empty()) continue;
      if (blocked(ruleType, id) || blocked(ruleType, toString(ruleType) + "/category/" + id)) return true;
    }
  }
  return false;
}

const HomeRow *App::selectedHomeRow() const {
  if (home_.row < 0 || home_.row >= static_cast<int>(home_.rows.size())) return nullptr;
  return &home_.rows[static_cast<std::size_t>(home_.row)];
}

// Null on the "See all" tile.
const MediaNode *App::selectedHomeNode() const {
  const HomeRow *row = selectedHomeRow();
  if (!row) return nullptr;
  const int tile = home_.tile[static_cast<std::size_t>(row->kind)];
  return tile >= 0 && tile < static_cast<int>(row->tiles.size()) ? &row->tiles[static_cast<std::size_t>(tile)] : nullptr;
}

void App::loadHomeEpg() {
  const MediaNode *node = selectedHomeNode();
  if (node && state_.focus == FocusColumn::Home) loadEpgForChannels({channelFromNode(*node)});
}

void App::moveHomeTile(int delta) {
  const HomeRow *row = selectedHomeRow();
  if (!row) return;
  int &tile = home_.tile[static_cast<std::size_t>(row->kind)];
  tile = std::clamp(tile + delta, 0, tileCount(*row) - 1);
  loadHomeEpg();
}

void App::moveHomeRow(int delta) {
  home_.row = std::clamp(home_.row + delta, 0, std::max(0, static_cast<int>(home_.rows.size()) - 1));
  loadHomeEpg();
}

// Returns false for buttons the dashboard handles the same way for every rail entry.
bool App::handleHome(Button button) {
  refreshHomeRows();

  if (state_.focus == FocusColumn::Types) {
    switch (button) {
      case Button::Right:
      case Button::Select:
        if (!home_.rows.empty()) {
          state_.focus = FocusColumn::Home;
          loadHomeEpg();
        }
        return true;
      case Button::Back: state_.focus = FocusColumn::Playlist; return true;
      case Button::Favorite:
      case Button::FavoriteToggle: return true;
      default: return false;
    }
  }
  if (state_.focus != FocusColumn::Home) return false;

  const HomeRow *row = selectedHomeRow();
  if (!row) return true;
  switch (button) {
    case Button::Up:
      if (home_.row == 0) state_.focus = FocusColumn::Playlist;
      else moveHomeRow(-1);
      break;
    case Button::Down: moveHomeRow(1); break;
    case Button::Left:
      if (home_.tile[static_cast<std::size_t>(row->kind)] == 0) state_.focus = FocusColumn::Types;
      else moveHomeTile(-1);
      break;
    case Button::Right: moveHomeTile(1); break;
    case Button::ShoulderLeft: moveHomeTile(-10); break;
    case Button::ShoulderRight: moveHomeTile(10); break;
    case Button::Back: state_.focus = FocusColumn::Types; break;
    case Button::FavoriteToggle:
      if (const MediaNode *node = selectedHomeNode()) {
        toggleFavorite(favoriteChannelForNode(*node));
        refreshHomeRows();
        loadHomeEpg();
      }
      break;
    case Button::Select: openHomeTile(); break;
    default: break;
  }
  return true;
}

void App::openHomeTile() {
  const HomeRow *row = selectedHomeRow();
  if (!row) return;
  const MediaNode *selected = selectedHomeNode();
  if (selected && !isSeriesFolder(*selected)) {
    const MediaNode node = *selected;
    playNode(node);
    return;
  }

  const HomeRowKind kind = row->kind;
  if (selected && usingNodeTree()) {
    // Shown in the columns under a tree of its own: a recent series may not be loaded in the
    // playlist's tree, and the rail stays on the Home.
    MediaNode folder;
    folder.id = "__home_row__";
    folder.title = homeRowTitle(kind);
    folder.name = folder.title;
    folder.type = toString(StreamType::Series);
    folder.kind = "folder";
    folder.hasChildren = true;
    for (const MediaNode &node : row->tiles) {
      if (!isSeriesFolder(node)) continue;
      if (node.id == selected->id) state_.selectedChannel = static_cast<int>(folder.children.size());
      folder.children.push_back(node);
    }
    folder.childCount = static_cast<int>(folder.children.size());
    folder.totalItems = folder.childCount;

    home_.root = MediaNode{};
    home_.root.id = "__home_root__";
    home_.root.title = "Home";
    home_.root.name = "Home";
    home_.root.type = toString(StreamType::Home);
    home_.root.kind = "folder";
    home_.root.hasChildren = true;
    home_.root.childCount = 1;
    home_.root.children.push_back(std::move(folder));
    home_.browsing = true;
    filteredChildrenCache_ = {};
    state_.nodePath.clear();
    state_.selectedCategory = 0;
    state_.focus = FocusColumn::Channels;
    handleDashboard(Button::Select);  // loads the episodes and enters
    return;
  }

  // "See all": the section that lists the row in full; B there returns to the Home.
  state_.nodePath.clear();
  state_.selectedCategory = 0;
  resetLoadedChannels();
  if (isRecentRow(kind)) {
    const StreamType type = kind == HomeRowKind::RecentMovies ? StreamType::Movies : StreamType::Series;
    const std::vector<TypeGroup> types = visibleTypes();
    for (int i = firstContentTypeIndex(); i < static_cast<int>(types.size()); ++i) {
      if (types[static_cast<std::size_t>(i)].id != type) continue;
      state_.selectedType = i;
      state_.focus = FocusColumn::Categories;
      home_.returnType = i;
      normalizeIndexes();
      return;
    }
    return;
  }

  state_.selectedType = favoritesTypeIndex();
  state_.focus = FocusColumn::Channels;
  home_.returnType = state_.selectedType;
  if (!usingNodeTree()) {
    loadCategory(false);
    return;
  }

  std::vector<std::string> folders;
  if (kind == HomeRowKind::FavoriteMovies) folders = {"__favorites_movies__"};
  if (kind == HomeRowKind::FavoriteSeries) folders = {"__favorites_series__"};
  if (kind == HomeRowKind::FavoriteChannels) folders = {"__favorites_live__", "__favorites_radio__"};
  const std::vector<const MediaNode *> groups = currentNodeChildren();
  int matches = 0;
  for (int i = 0; i < static_cast<int>(groups.size()); ++i) {
    if (std::find(folders.begin(), folders.end(), groups[static_cast<std::size_t>(i)]->id) == folders.end()) continue;
    state_.selectedCategory = i;
    ++matches;
  }
  if (matches > 1) state_.selectedCategory = 0;  // live and radio together: "All Favorites"
  normalizeIndexes();
  loadVisibleEpgForChannelList();
  loadSelectedEpg(false, false);
}

// B in what was opened from the Home (a "See all" list or a series) goes back to the Home.
bool App::returnToHomeOnBack() {
  const std::size_t depth = state_.nodePath.size();
  bool back = false;
  if (home_.browsing) {
    // The series' episodes are two levels in (row, series); less means it is still loading.
    back = depth < 2 || (depth == 2 && state_.focus == FocusColumn::Categories);
  } else if (home_.returnType >= 0 && home_.returnType == state_.selectedType) {
    back = depth == 0 && (selectedTypeIsFavorites() || state_.focus == FocusColumn::Categories);
  }
  if (back) goHome();
  return back;
}

// ---- Touch -------------------------------------------------------------------------------------

int App::homeRowAt(int y) const {
  if (y < kViewY || y >= kViewY + kViewH) return -1;
  const int contentY = y - kViewY + static_cast<int>(home_.scrollY);
  for (int i = 0; i < static_cast<int>(home_.rows.size()); ++i) {
    const int top = rowTop(home_.rows, i);
    if (contentY >= top && contentY < top + rowHeight(home_.rows[static_cast<std::size_t>(i)].kind)) return i;
  }
  return -1;
}

void App::handleHomeTouchTap(int x, int y) {
  refreshHomeRows();
  const int rowIndex = homeRowAt(y);
  if (rowIndex < 0 || x < kViewX || x >= kViewX + kViewW) return;
  const HomeRow &row = home_.rows[static_cast<std::size_t>(rowIndex)];
  const std::size_t kind = static_cast<std::size_t>(row.kind);
  const int rowY = y - kViewY + static_cast<int>(home_.scrollY) - rowTop(home_.rows, rowIndex);
  const int contentX = x - kViewX - kPadX + static_cast<int>(home_.scrollX[kind]);
  if (rowY < kRowTitleH || contentX < 0 || contentX % tilePitch(row.kind) >= tileWidth(row.kind)) return;
  const int tile = contentX / tilePitch(row.kind);
  if (tile >= tileCount(row)) return;

  home_.row = rowIndex;
  home_.tile[kind] = tile;
  state_.focus = FocusColumn::Home;
  loadHomeEpg();
  openHomeTile();
}

// As in the other lists, dragging moves the selection and the view follows it.
void App::handleHomeTouchDrag(int x, int y) {
  if (home_.rows.empty()) return;
  if (home_.dragRow == kHomeDragNone) {
    home_.dragHorizontal = std::abs(x - touchStartX_) > std::abs(y - touchStartY_);
    home_.dragRow = homeRowAt(touchStartY_);
    if (home_.dragHorizontal && home_.dragRow >= 0) home_.row = home_.dragRow;
    state_.focus = FocusColumn::Home;
  }

  if (home_.dragHorizontal) {
    const HomeRow *row = selectedHomeRow();
    if (home_.dragRow < 0 || !row) return;
    const int steps = (touchLastX_ - x) / (tilePitch(row->kind) * 2 / 3);
    if (steps == 0) return;
    touchLastX_ = x;
    moveHomeTile(steps);
  } else {
    const int steps = (touchLastY_ - y) / 90;
    if (steps == 0) return;
    touchLastY_ = y;
    moveHomeRow(steps);
  }
}

// ---- Drawing -----------------------------------------------------------------------------------

// Shortens text to a pixel width; kept per row rebuild, so measuring happens once per title.
const std::string &App::homeCaption(const std::string &value, int maxW) {
  const std::string key = std::to_string(maxW) + "|" + value;
  auto found = home_.captions.find(key);
  if (found != home_.captions.end()) return found->second;

  std::string fitted = Graphics::fitText(value, 60);
  if (gfx_.textWidthSize(fitted, 13) > maxW) {
    while (!fitted.empty() && gfx_.textWidthSize(fitted + "...", 13) > maxW) {
      while (!fitted.empty() && (static_cast<unsigned char>(fitted.back()) & 0xC0) == 0x80) fitted.pop_back();
      if (!fitted.empty()) fitted.pop_back();
    }
    while (!fitted.empty() && fitted.back() == ' ') fitted.pop_back();
    fitted += "...";
  }
  return home_.captions.emplace(key, std::move(fitted)).first->second;
}

void App::renderHome() {
  refreshHomeRows();
  gfx_.fillRoundRect(kHomeX, kDashBodyY, kHomeW, kDashBodyH, 20, kSetPanel);
  gfx_.strokeRoundRect(kHomeX, kDashBodyY, kHomeW, kDashBodyH, 20, kSetPanelBorder, 1);

  if (home_.rows.empty()) {
    const int y = kDashBodyY + 170;
    auto centered = [&](const std::string &value, int top, int size, Color color, bool bold) {
      gfx_.drawTextSize(value, kHomeX + (kHomeW - gfx_.textWidthSize(value, size, bold)) / 2, top, size, color, bold);
    };
    gfx_.fillRoundRect(kHomeX + kHomeW / 2 - 26, y, 52, 52, 16, kSetRowFocus);
    gfx_.drawIcon("heart", kHomeX + kHomeW / 2 - 12, y + 14, 24, kSetAccent);
    centered(tr("Your favorites show up here"), y + 70, 20, kSetText, true);
    centered(tr("Press Y on a channel, movie or series to add it."), y + 102, 15, kSetMuted, false);
    renderInfoStrip(nullptr, nullptr, "", "");
    return;
  }

  // The focused row is always whole in view; scrolling eases toward it.
  const int rowCount = static_cast<int>(home_.rows.size());
  const int focusTop = rowTop(home_.rows, home_.row);
  const int focusBottom = focusTop + rowHeight(home_.rows[static_cast<std::size_t>(home_.row)].kind);
  const int contentH = rowTop(home_.rows, rowCount) - kRowGap + kPadY;
  if (focusBottom + kPadY > home_.targetY + kViewH) home_.targetY = focusBottom + kPadY - kViewH;
  if (focusTop - kPadY < home_.targetY) home_.targetY = focusTop - kPadY;
  home_.targetY = std::clamp(home_.targetY, 0, std::max(0, contentH - kViewH));
  ease(home_.scrollY, static_cast<float>(home_.targetY));

  gfx_.setClip(kViewX, kViewY, kViewW, kViewH);
  for (int r = 0; r < rowCount; ++r) {
    const HomeRow &row = home_.rows[static_cast<std::size_t>(r)];
    const std::size_t kind = static_cast<std::size_t>(row.kind);
    const int w = tileWidth(row.kind);
    const int h = tileHeight(row.kind);
    const int pitch = tilePitch(row.kind);
    const int count = tileCount(row);
    const int selectedTile = home_.tile[kind];
    const int y = kViewY + rowTop(home_.rows, r) - static_cast<int>(home_.scrollY);

    // The selected tile is kept in the middle of its row.
    const int contentW = kPadX * 2 + count * pitch - kTileGap;
    const int targetX = std::clamp(kPadX + selectedTile * pitch + w / 2 - kViewW / 2, 0, std::max(0, contentW - kViewW));
    ease(home_.scrollX[kind], static_cast<float>(targetX));
    if (y >= kViewY + kViewH || y + rowHeight(row.kind) <= kViewY) continue;

    const std::string title = tr(homeRowTitle(row.kind));
    gfx_.drawTextSize(title, kViewX + kPadX, y + 5, 17, kSetText, true);
    if (row.total > static_cast<int>(row.tiles.size())) {
      gfx_.drawTextSize(std::to_string(row.total), kViewX + kPadX + gfx_.textWidthSize(title, 17, true) + 10, y + 9, 13, kSetMuted, false);
    }

    const int tileY = y + kRowTitleH;
    for (int i = 0; i < count; ++i) {
      const int x = kViewX + kPadX + i * pitch - static_cast<int>(home_.scrollX[kind]);
      if (x + w + 4 <= kViewX || x - 4 >= kViewX + kViewW) continue;
      const bool focused = r == home_.row && i == selectedTile && state_.focus == FocusColumn::Home;
      if (focused) gfx_.fillRoundRect(x - 5, tileY - 5, w + 10, h + 10, kTileRadius + 5, rgba(0, 191, 255, 60));

      if (i + 1 == count) {
        gfx_.fillRoundRect(x, tileY, w, h, kTileRadius, focused ? kSetRowFocus : kSetRow);
        const std::string label = tr("See all");
        const int labelW = gfx_.textWidthSize(label, 14, true);
        gfx_.drawTextSize(label, x + (w - labelW - 18) / 2, tileY + h / 2 - 10, 14, focused ? kSetText : kSetSoft, true);
        gfx_.drawIcon("chevron-right", x + (w + labelW - 18) / 2 + 2, tileY + h / 2 - 8, 18, focused ? kSetText : kSetSoft);
      } else {
        const MediaNode &node = row.tiles[static_cast<std::size_t>(i)];
        if (row.kind == HomeRowKind::FavoriteChannels) {
          gfx_.fillRoundRect(x, tileY, w, h, kTileRadius, rgb(17, 27, 49));
          drawLogoOrFallback(channelFromNode(node), x + 12, tileY + 10, w - 24, h - 20);
        } else {
          drawLogoOrFallback(channelFromNode(node), x, tileY, w, h);
        }
        if (isRecentRow(row.kind) && row.favorite[static_cast<std::size_t>(i)]) {
          gfx_.fillCircle(x + w - 17, tileY + 17, 12, rgba(6, 10, 20, 190));
          gfx_.drawIcon("heart-filled", x + w - 25, tileY + 9, 16, rgb(244, 114, 182));
        }
        gfx_.drawTextSize(homeCaption(node.title, w), x, tileY + h + 6, 13, focused ? kSetText : kSetSoft, false);
      }
      if (focused) gfx_.strokeRoundRect(x - 2, tileY - 2, w + 4, h + 4, kTileRadius + 2, kSetAccent, 3);
    }
  }
  gfx_.clearClip();

  const MediaNode *node = selectedHomeNode();
  const Channel channel = node ? channelFromNode(*node) : Channel{};
  renderInfoStrip(node ? &channel : nullptr, nullptr, "", "");
}

std::vector<std::pair<std::string, std::string>> App::homeHints() const {
  const MediaNode *node = selectedHomeNode();
  std::vector<std::pair<std::string, std::string>> hints = {
    {"A", node && !isSeriesFolder(*node) ? tr("Watch") : tr("Open")}
  };
  if (node) {
    const HomeRow *row = selectedHomeRow();
    const bool favorite = row->favorite[static_cast<std::size_t>(home_.tile[static_cast<std::size_t>(row->kind)])];
    hints.push_back({"Y", favorite ? tr("Remove favorite") : tr("Favorite")});
  }
  hints.push_back({"LRS", tr("Skip 10")});
  hints.push_back({"+", tr("Settings")});
  hints.push_back({"B", tr("Back")});
  return hints;
}

} // namespace nstv
