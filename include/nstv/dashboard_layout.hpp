#pragma once

// Colors and layout shared by the dashboard, the Home and Settings (drawing and touch).
#include "nstv/graphics.hpp"

namespace nstv {

const Color kSetText = rgb(248, 250, 252);
const Color kSetMuted = rgb(166, 178, 207);
const Color kSetSoft = rgb(195, 205, 227);
const Color kSetAccent = rgb(0, 191, 255);
const Color kSetPanel = rgb(11, 18, 34);
const Color kSetPanelBorder = rgb(24, 35, 59);
const Color kSetRow = rgb(14, 24, 48);
const Color kSetRowFocus = rgb(16, 40, 74);
const Color kSetSelected = rgb(15, 42, 77);
const Color kSetSelectedBorder = rgb(30, 95, 148);

// Dashboard columns
constexpr int kDashBodyY = 84;
constexpr int kDashBodyH = 476;
constexpr int kDashHomeBodyH = 616;  // the Home has no info strip or button hints below
constexpr int kDashRailX = 40;
constexpr int kDashRailW = 228;
constexpr int kDashCatX = 284;
constexpr int kDashCatW = 292;
constexpr int kDashChanX = 592;
constexpr int kDashChanW = 648;
constexpr int kDashRailRowsY = kDashBodyY + 12;
constexpr int kDashRailRowH = 56;
constexpr int kDashRailRowPitch = 62;
constexpr int kDashTypeRows = 7;
constexpr int kDashRowsY = kDashBodyY + 56;
constexpr int kDashCatRowH = 42;
constexpr int kDashCatRowPitch = 48;
constexpr int kDashCatRows = 8;
constexpr int kDashChanRowH = 62;
constexpr int kDashChanRowPitch = 68;
constexpr int kDashListRows = 6;
constexpr int kDashGridColumns = 2;
constexpr int kDashGridRows = 3;
constexpr int kDashGridGap = 12;
constexpr int kDashGridCardW = (kDashChanW - 28 - kDashGridGap) / 2;
constexpr int kDashGridCardH = 124;
constexpr int kDashInfoY = 572;
constexpr int kDashInfoH = 78;
constexpr int kDashFooterY = 652;
constexpr int kDashPlaylistX = 210;
constexpr int kDashPlaylistY = 20;
constexpr int kDashPlaylistW = 300;
constexpr int kDashPlaylistH = 44;
constexpr int kDashSettingsX = 1196;
constexpr int kDashSettingsY = 20;
constexpr int kDashSettingsSize = 44;

} // namespace nstv
