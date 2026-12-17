#pragma once

#include "nstv/models.hpp"
#include <cstddef>
#include <vector>

namespace nstv {

// The Home's rows, top to bottom; the order here is the order on screen. Same rules as the Android
// app (kbore-android docs/HOME.md). Keep watching and recently added are not on the Switch yet.
enum class HomeRowKind { FavoriteChannels, FavoriteMovies, FavoriteSeries };
constexpr std::size_t kHomeRowKinds = 3;

constexpr std::size_t kHomeRowLimit = 20;
constexpr std::size_t kHomeChannelRowLimit = 30;

struct HomeRow {
  HomeRowKind kind = HomeRowKind::FavoriteChannels;
  std::vector<MediaNode> tiles;
  int total = 0;  // how many the full list (behind "See all") holds
};

// Splits the favorites into rows, in the order they were added. Live and radio are channels, series
// shows and episodes are series, the rest are movies. Empty rows are left out.
std::vector<HomeRow> buildHomeRows(const std::vector<MediaNode> &favorites);

const char *homeRowTitle(HomeRowKind kind);  // English source text, to pass to tr()

} // namespace nstv
