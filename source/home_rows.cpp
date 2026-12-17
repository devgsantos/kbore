#include "nstv/home_rows.hpp"
#include "nstv/xtream_direct_client.hpp"

#include <array>
#include <set>
#include <utility>

namespace nstv {

bool isRecentRow(HomeRowKind kind) {
  return kind == HomeRowKind::RecentMovies || kind == HomeRowKind::RecentSeries;
}

std::vector<HomeRow> buildHomeRows(
  const std::vector<MediaNode> &favorites,
  const std::vector<MediaNode> &recentMovies,
  const std::vector<MediaNode> &recentSeries
) {
  std::array<HomeRow, kHomeRowKinds> rows;
  for (std::size_t i = 0; i < rows.size(); ++i) {
    rows[i].kind = static_cast<HomeRowKind>(i);
  }

  for (const MediaNode &node : favorites) {
    HomeRowKind kind = HomeRowKind::FavoriteMovies;
    switch (streamTypeFromString(node.type)) {
      case StreamType::Live:
      case StreamType::Radio: kind = HomeRowKind::FavoriteChannels; break;
      case StreamType::Series: kind = HomeRowKind::FavoriteSeries; break;
      default: break;
    }
    HomeRow &row = rows[static_cast<std::size_t>(kind)];
    const std::size_t limit = kind == HomeRowKind::FavoriteChannels ? kHomeChannelRowLimit : kHomeRowLimit;
    if (row.tiles.size() < limit) row.tiles.push_back(node);
    ++row.total;
  }

  auto fillRecent = [&rows](HomeRowKind kind, const std::vector<MediaNode> &nodes) {
    HomeRow &row = rows[static_cast<std::size_t>(kind)];
    std::set<std::string> titles;
    for (const MediaNode &node : nodes) {
      if (row.tiles.size() >= kHomeRowLimit) break;
      if (titles.insert(foldText(node.title)).second) row.tiles.push_back(node);
    }
    row.total = static_cast<int>(row.tiles.size());
  };
  fillRecent(HomeRowKind::RecentMovies, recentMovies);
  fillRecent(HomeRowKind::RecentSeries, recentSeries);

  std::vector<HomeRow> out;
  for (HomeRow &row : rows) {
    if (!row.tiles.empty()) out.push_back(std::move(row));
  }
  return out;
}

const char *homeRowTitle(HomeRowKind kind) {
  switch (kind) {
    case HomeRowKind::FavoriteChannels: return "Favorite channels";
    case HomeRowKind::FavoriteMovies: return "Favorite movies";
    case HomeRowKind::FavoriteSeries: return "Favorite series";
    case HomeRowKind::RecentMovies: return "Recently added movies";
    case HomeRowKind::RecentSeries: return "Recently added series";
  }
  return "";
}

} // namespace nstv
