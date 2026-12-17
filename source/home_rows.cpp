#include "nstv/home_rows.hpp"

#include <algorithm>
#include <array>

namespace nstv {

std::vector<HomeRow> buildHomeRows(const std::vector<MediaNode> &favorites) {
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
  }
  return "";
}

} // namespace nstv
