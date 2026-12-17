#pragma once

#include "nstv/models.hpp"
#include <cstddef>
#include <vector>

namespace nstv {

// The Home's rows, top to bottom; the order here is the order on screen. Same rules as the Android
// app (kbore-android docs/HOME.md). Keep watching is not on the Switch yet.
enum class HomeRowKind { FavoriteChannels, FavoriteMovies, FavoriteSeries, RecentMovies, RecentSeries };
constexpr std::size_t kHomeRowKinds = 5;

constexpr std::size_t kHomeRowLimit = 20;
constexpr std::size_t kHomeChannelRowLimit = 30;

struct HomeRow {
  HomeRowKind kind = HomeRowKind::FavoriteChannels;
  std::vector<MediaNode> tiles;
  std::vector<bool> favorite;  // per tile, filled by the app
  int total = 0;  // how many the full list (behind "See all") holds; unknown for recent rows
};

// Splits the favorites into rows, in the order they were added. Live and radio are channels, series
// shows and episodes are series, the rest are movies. The recent lists come newest first; a title
// the provider lists twice (two qualities, two categories) shows once. Empty rows are left out.
std::vector<HomeRow> buildHomeRows(
  const std::vector<MediaNode> &favorites,
  const std::vector<MediaNode> &recentMovies,
  const std::vector<MediaNode> &recentSeries
);

bool isRecentRow(HomeRowKind kind);

const char *homeRowTitle(HomeRowKind kind);  // English source text, to pass to tr()

} // namespace nstv
