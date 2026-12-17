#include "nstv/app.hpp"
#include "nstv/controller_map.hpp"
#include "nstv/dashboard_layout.hpp"
#include "nstv/i18n.hpp"
#include "nstv/log.hpp"
#include "nstv/xtream_direct_client.hpp"
#include <algorithm>
#include <set>
#include <cctype>
#include <functional>
#include <iostream>
#include <iterator>
#include <sstream>
#include <stdexcept>
#include <chrono>
#include <cstdio>
#include <ctime>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <thread>
#include <limits>
#include <sys/stat.h>
#include <curl/curl.h>

namespace nstv {

namespace {
const char *ANSI_RESET = "\x1b[0m";
const char *ANSI_BOLD = "\x1b[1m";
const char *FG_WHITE = "\x1b[38;5;255m";
const char *FG_MUTED = "\x1b[38;5;146m";
const char *FG_BLUE = "\x1b[38;5;39m";
const char *FG_GREEN = "\x1b[38;5;46m";
const char *FG_YELLOW = "\x1b[38;5;220m";
const char *BG_APP = "\x1b[48;5;16m";
const char *BG_PANEL = "\x1b[48;5;17m";
const char *BG_PANEL_DARK = "\x1b[48;5;234m";
const char *BG_SELECTED = "\x1b[48;5;27m";
const char *BG_CARD = "\x1b[48;5;235m";

std::string repeat(char ch, int count) {
  if (count <= 0) return {};
  return std::string(static_cast<std::size_t>(count), ch);
}

long long nowMs() {
  using clock = std::chrono::steady_clock;
  return std::chrono::duration_cast<std::chrono::milliseconds>(
    clock::now().time_since_epoch()
  ).count();
}

std::string formatPlaybackTime(int64_t ms) {
  if (ms < 0) {
    ms = 0;
  }

  const int64_t totalSeconds = ms / 1000;
  const int64_t hours = totalSeconds / 3600;
  const int64_t minutes = (totalSeconds / 60) % 60;
  const int64_t seconds = totalSeconds % 60;

  char buffer[32] = {};

  if (hours > 0) {
    std::snprintf(buffer, sizeof(buffer), "%lld:%02lld:%02lld", hours, minutes, seconds);
  } else {
    std::snprintf(buffer, sizeof(buffer), "%lld:%02lld", minutes, seconds);
  }

  return buffer;
}

static int gEpgOffsetMinutes = 0;

void setRuntimeEpgOffsetMinutes(int minutes) {
  gEpgOffsetMinutes = minutes;
  std::printf("[KBORE][EPG][OFFSET] active playlist EPG offset=%d minute(s)\n", gEpgOffsetMinutes);
}

int runtimeEpgOffsetMinutes() {
  return gEpgOffsetMinutes;
}

int runtimeEpgOffsetSeconds() {
  return runtimeEpgOffsetMinutes() * 60;
}

std::time_t applyRuntimeEpgOffset(std::time_t timestamp) {
  return static_cast<std::time_t>(static_cast<long long>(timestamp) + runtimeEpgOffsetSeconds());
}

std::string formatEpgOffsetMinutes(int minutes) {
  if (minutes == 0) {
    return "0h";
  }

  const char sign = minutes < 0 ? '-' : '+';
  int absolute = minutes < 0 ? -minutes : minutes;
  const int hours = absolute / 60;
  const int mins = absolute % 60;

  char buffer[32] = {};
  if (mins == 0) {
    std::snprintf(buffer, sizeof(buffer), "%c%dh", sign, hours);
  } else {
    std::snprintf(buffer, sizeof(buffer), "%c%dh%02d", sign, hours, mins);
  }
  return buffer;
}

std::string playbackSleepBehaviorLabel(PlaybackSleepBehavior behavior) {
  switch (behavior) {
    case PlaybackSleepBehavior::SystemDefault: return tr("System default");
    case PlaybackSleepBehavior::DockedOnly: return tr("Docked only");
    case PlaybackSleepBehavior::AlwaysPrevent: return tr("Always prevent");
  }

  return tr("Docked only");
}

PlaybackSleepBehavior nextPlaybackSleepBehavior(PlaybackSleepBehavior behavior, int direction) {
  std::vector<PlaybackSleepBehavior> values{
    PlaybackSleepBehavior::SystemDefault,
    PlaybackSleepBehavior::DockedOnly,
    PlaybackSleepBehavior::AlwaysPrevent
  };

  auto it = std::find(values.begin(), values.end(), behavior);
  int index = it == values.end() ? 1 : static_cast<int>(std::distance(values.begin(), it));
  index = (index + direction + static_cast<int>(values.size())) % static_cast<int>(values.size());
  return values[static_cast<std::size_t>(index)];
}

std::string formatMinutesOption(int minutes) {
  if (minutes <= 0) {
    return tr("Off");
  }

  if (minutes % 60 == 0) {
    const int hours = minutes / 60;
    return std::to_string(hours) + (hours == 1 ? tr(" hour") : tr(" hours"));
  }

  return std::to_string(minutes) + tr(" minutes");
}

std::string formatHoursOption(int hours) {
  if (hours <= 0) {
    return tr("Cache only");
  }

  if (hours == 1) {
    return tr("1 hour");
  }

  return std::to_string(hours) + tr(" hours");
}

std::string formatAudioDelay(int ms) {
  if (ms == 0) {
    return tr("Default");
  }

  return (ms > 0 ? "+" : "") + std::to_string(ms) + " ms";
}

bool isNetworkStreamUrl(const std::string &url) {
  auto startsWith = [&](const char *prefix) {
    const std::size_t n = std::strlen(prefix);
    if (url.size() < n) return false;
    for (std::size_t i = 0; i < n; ++i) {
      if (std::tolower(static_cast<unsigned char>(url[i])) != prefix[i]) return false;
    }
    return true;
  };
  return startsWith("http://") || startsWith("https://");
}

// ---- Settings layout (shared by rendering and touch) ----------------------------------------
struct SettingsSectionDef {
  const char *icon;
  const char *title;
  const char *subtitle;
  std::vector<int> options;  // indexes handled by App::handle() for ScreenId::Settings
};

const std::vector<SettingsSectionDef> &settingsSections() {
  static const std::vector<SettingsSectionDef> sections = {
    {"playlist", "Playlists", "Choose the active list or add a new source.", {}},
    {"player-play", "Playback", "How the console behaves while a channel or movie is playing.", {1, 2, 3, 4, 9, 10}},
    {"calendar", "TV guide", "Programme times and how long guide data is kept.", {0, 7}},
    {"shield-lock", "Parental control", "Hide categories or require a PIN to open them.", {5}},
    {"refresh", "Updates", "How long playlists are served from cache before reloading.", {6}},
    {"language", "Language", "Language used by the interface.", {8}},
    {"info-circle", "About", "", {}},
  };
  return sections;
}


// Splits a trailing quality tag ("FHD", "HD", "SD", "4K", "UHD") off a channel name for its chip.
std::string splitQualityTag(const std::string &name, std::string &tag) {
  tag.clear();
  const std::size_t space = name.find_last_of(' ');
  if (space == std::string::npos || space == 0) return name;
  std::string last = name.substr(space + 1);
  for (char &c : last) c = static_cast<char>(std::toupper(static_cast<unsigned char>(c)));
  if (last == "FHD" || last == "HD" || last == "SD" || last == "4K" || last == "UHD") {
    tag = last;
    std::string base = name.substr(0, space);
    while (!base.empty() && base.back() == ' ') base.pop_back();
    return base;
  }
  return name;
}

const char *dashTypeIcon(StreamType type) {
  switch (type) {
    case StreamType::Home: return "home";
    case StreamType::Favorites: return "heart";
    case StreamType::Search: return "search";
    case StreamType::Movies: return "movie";
    case StreamType::Series: return "list-details";
    case StreamType::Radio: return "radio";
    default: return "device-tv";
  }
}

// Section indexes in settingsSections().
constexpr int kSectionPlaylists = 0;
constexpr int kSectionParental = 3;
constexpr int kSectionAbout = 6;
// Option ids beyond the fixed settings (0-8) used by the Playlists section.
constexpr int kOptionAddM3u = 90;
constexpr int kOptionAddXtream = 91;
constexpr int kOptionPlaylistBase = 100;  // + playlist index
constexpr int kSettingsVisibleRows = 4;
constexpr long long kDeleteConfirmMs = 3000;

bool settingsOptionActs(int option) {
  // Rows activated with A (open a screen, add or activate) rather than changed with Left/Right.
  return option == 5 || option >= kOptionAddM3u;
}

constexpr int kSettingsNavX = 48;
constexpr int kSettingsNavY = 92;
constexpr int kSettingsNavW = 296;
constexpr int kSettingsPanelH = 552;
constexpr int kSettingsNavItemH = 54;
constexpr int kSettingsNavItemPitch = 60;
constexpr int kSettingsContentX = 368;
constexpr int kSettingsContentW = 864;
constexpr int kSettingsInnerX = kSettingsContentX + 30;
constexpr int kSettingsInnerRight = kSettingsContentX + kSettingsContentW - 30;
constexpr int kSettingsRowsY = 190;
constexpr int kSettingsRowH = 84;
constexpr int kSettingsRowPitch = 94;
constexpr int kSettingsFooterY = 644;
constexpr int kStepperButton = 38;
constexpr int kStepperValueW = 176;
// Stepper geometry (absolute x), right-aligned inside the row.
constexpr int kStepperRightX = kSettingsInnerRight - 18 - kStepperButton;
constexpr int kStepperValueX = kStepperRightX - 6 - kStepperValueW;
constexpr int kStepperLeftX = kStepperValueX - 6 - kStepperButton;

int settingsNavItemY(int index, int count) {
  // The last section (About) sits at the bottom of the list.
  if (index == count - 1) {
    return kSettingsNavY + kSettingsPanelH - 15 - kSettingsNavItemH;
  }
  return kSettingsNavY + 15 + index * kSettingsNavItemPitch;
}

// Parental screen geometry.
constexpr int kParentalTabsY = 186;
constexpr int kParentalTabH = 44;
constexpr int kParentalRowsY = 250;
constexpr int kParentalRowH = 58;
constexpr int kParentalRowPitch = 66;
constexpr int kParentalVisibleRows = 5;
constexpr int kParentalPinX = kSettingsInnerRight - 178;
constexpr int kParentalPinY = 112;
constexpr int kParentalPinW = 178;
constexpr int kParentalPinH = 42;

const char *parentalTypeIcon(StreamType type) {
  switch (type) {
    case StreamType::Movies: return "movie";
    case StreamType::Series: return "list-details";
    case StreamType::Radio: return "radio";
    default: return "device-tv";
  }
}

const char *parentalTypeTitle(StreamType type) {
  switch (type) {
    case StreamType::Movies: return tr("Movies");
    case StreamType::Series: return tr("Series");
    case StreamType::Radio: return tr("Radio");
    default: return tr("Live TV");
  }
}

int parentalTabWidth(const Graphics &gfx, StreamType type) {
  return 18 + 20 + 9 + gfx.textWidthSize(parentalTypeTitle(type), 16, true) + 18;
}

bool cacheFileFresh(const std::string &path, int refreshHours) {
  if (refreshHours <= 0) {
    return true;
  }

  struct stat info {};
  if (stat(path.c_str(), &info) != 0) {
    return false;
  }

  const std::time_t now = currentUnixTime();
  if (now <= 0 || info.st_mtime <= 0) {
    return true;
  }

  const long long ageSeconds = static_cast<long long>(now - info.st_mtime);
  return ageSeconds >= 0 && ageSeconds < static_cast<long long>(refreshHours) * 3600LL;
}

bool playlistManifestCacheFresh(const std::string &playlistId, int refreshHours) {
  const std::string raw = playlistManifestPath(playlistId);
  return cacheFileFresh(raw + ".gz", refreshHours) || cacheFileFresh(raw, refreshHours);
}

std::string digitsOnly(std::string value, std::size_t maxLen = 8) {
  value.erase(
    std::remove_if(value.begin(), value.end(), [](unsigned char c) {
      return !std::isdigit(c);
    }),
    value.end()
  );

  if (value.size() > maxLen) {
    value = value.substr(0, maxLen);
  }

  return value;
}

std::string parentalRuleLabel(ParentalRule rule) {
  switch (rule) {
    case ParentalRule::Hidden: return tr("Hide");
    case ParentalRule::Locked: return tr("Lock");
    case ParentalRule::None: return tr("Unlock");
  }

  return tr("Unlock");
}

std::string formatSecondsClock(long long ms) {
  if (ms < 0) {
    ms = 0;
  }

  long long totalSeconds = (ms + 999) / 1000;
  const long long minutes = totalSeconds / 60;
  const long long seconds = totalSeconds % 60;

  char buffer[32] = {};
  std::snprintf(buffer, sizeof(buffer), "%02lld:%02lld", minutes, seconds);
  return buffer;
}

int nextOptionValue(int current, const std::vector<int> &values, int direction) {
  if (values.empty()) {
    return current;
  }

  auto it = std::find(values.begin(), values.end(), current);
  int index = it == values.end() ? 0 : static_cast<int>(std::distance(values.begin(), it));
  index = (index + direction + static_cast<int>(values.size())) % static_cast<int>(values.size());
  return values[static_cast<std::size_t>(index)];
}

bool isVodType(StreamType type) {
  return type == StreamType::Movies || type == StreamType::Series;
}

bool startsWith(const std::string &value, const std::string &prefix) {
  return value.size() >= prefix.size() &&
    value.compare(0, prefix.size(), prefix) == 0;
}

bool endsWith(const std::string &value, const std::string &suffix) {
  return value.size() >= suffix.size() &&
    value.compare(value.size() - suffix.size(), suffix.size(), suffix) == 0;
}

std::string formatSystemClockTime() {
  const std::time_t rawTime = currentUnixTime();

  if (rawTime <= 0) {
    return "--:--";
  }

  PlatformLocalTime localTime;
  if (!localTimeFromUnix(rawTime, localTime)) {
    return "--:--";
  }

  char buffer[8] = {};
  std::snprintf(buffer, sizeof(buffer), "%02d:%02d", localTime.hour, localTime.minute);
  return buffer;
}


int parseFixedInt(const std::string &value, std::size_t pos, std::size_t len, int fallback = 0) {
  if (pos + len > value.size()) {
    return fallback;
  }

  int out = 0;
  for (std::size_t i = pos; i < pos + len; ++i) {
    if (!std::isdigit(static_cast<unsigned char>(value[i]))) {
      return fallback;
    }
    out = out * 10 + (value[i] - '0');
  }

  return out;
}

long long daysFromCivil(int year, unsigned month, unsigned day) {
  year -= month <= 2;
  const int era = (year >= 0 ? year : year - 399) / 400;
  const unsigned yoe = static_cast<unsigned>(year - era * 400);
  const unsigned doy = (153 * (month + (month > 2 ? -3 : 9)) + 2) / 5 + day - 1;
  const unsigned doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
  return era * 146097LL + static_cast<long long>(doe) - 719468LL;
}

long long epochFromUtcParts(int year, int month, int day, int hour, int minute, int second) {
  return daysFromCivil(year, static_cast<unsigned>(month), static_cast<unsigned>(day)) * 86400LL +
    hour * 3600LL +
    minute * 60LL +
    second;
}

bool parseZoneOffsetSeconds(const std::string &zone, int &offsetSeconds) {
  if (zone == "Z" || zone == "z") {
    offsetSeconds = 0;
    return true;
  }

  if (zone.size() < 5 || (zone[0] != '+' && zone[0] != '-')) {
    return false;
  }

  const int sign = zone[0] == '-' ? -1 : 1;
  const int hour = parseFixedInt(zone, 1, 2, -1);
  const std::size_t minutePos = zone.size() > 3 && zone[3] == ':' ? 4 : 3;
  const int minute = parseFixedInt(zone, minutePos, 2, -1);

  if (hour < 0 || minute < 0) {
    return false;
  }

  offsetSeconds = sign * (hour * 3600 + minute * 60);
  return true;
}

std::string trimEpgValue(const std::string &value) {
  std::size_t first = 0;
  while (first < value.size() && std::isspace(static_cast<unsigned char>(value[first]))) {
    ++first;
  }

  std::size_t last = value.size();
  while (last > first && std::isspace(static_cast<unsigned char>(value[last - 1]))) {
    --last;
  }

  return value.substr(first, last - first);
}

std::string normalizeEpgIdentityToken(const std::string &value) {
  const std::string trimmed = trimEpgValue(value);
  std::string normalized;
  normalized.reserve(trimmed.size());

  bool previousSpace = false;
  for (char ch : trimmed) {
    const unsigned char uch = static_cast<unsigned char>(ch);
    if (std::isspace(uch)) {
      if (!previousSpace && !normalized.empty()) {
        normalized.push_back(' ');
        previousSpace = true;
      }
      continue;
    }

    normalized.push_back(static_cast<char>(std::tolower(uch)));
    previousSpace = false;
  }

  while (!normalized.empty() && normalized.back() == ' ') {
    normalized.pop_back();
  }

  return normalized;
}

void addUniqueEpgIdentityToken(std::vector<std::string> &tokens, const std::string &value) {
  const std::string normalized = normalizeEpgIdentityToken(value);
  if (normalized.empty()) {
    return;
  }

  if (std::find(tokens.begin(), tokens.end(), normalized) == tokens.end()) {
    tokens.push_back(normalized);
  }
}

void addEpgIdentityTokenWithVariants(std::vector<std::string> &tokens, const std::string &value) {
  addUniqueEpgIdentityToken(tokens, value);

  const std::string trimmed = trimEpgValue(value);
  const std::size_t colon = trimmed.find_last_of(':');
  if (colon != std::string::npos && colon + 1 < trimmed.size()) {
    addUniqueEpgIdentityToken(tokens, trimmed.substr(colon + 1));
  }

  const std::size_t slash = trimmed.find_last_of('/');
  if (slash != std::string::npos && slash + 1 < trimmed.size()) {
    addUniqueEpgIdentityToken(tokens, trimmed.substr(slash + 1));
  }
}

std::vector<std::string> strongEpgIdentityTokensForChannel(const Channel &channel) {
  std::vector<std::string> tokens;
  addEpgIdentityTokenWithVariants(tokens, channel.tvgId);
  addEpgIdentityTokenWithVariants(tokens, channel.streamId);
  addEpgIdentityTokenWithVariants(tokens, channel.id);
  return tokens;
}

std::vector<std::string> weakEpgIdentityTokensForChannel(const Channel &channel) {
  std::vector<std::string> tokens;
  addUniqueEpgIdentityToken(tokens, channel.tvgName);
  addUniqueEpgIdentityToken(tokens, channel.name);
  return tokens;
}

bool tokenListContains(const std::vector<std::string> &tokens, const std::string &token) {
  return !token.empty() && std::find(tokens.begin(), tokens.end(), token) != tokens.end();
}

bool epgProgramHasChannelIdentity(const EpgProgram &program) {
  return !trimEpgValue(program.channelId).empty() || !trimEpgValue(program.channelName).empty();
}

bool epgProgramMatchesChannelIdentity(const EpgProgram &program, const Channel &channel) {
  const std::vector<std::string> strongTokens = strongEpgIdentityTokensForChannel(channel);
  const std::vector<std::string> weakTokens = weakEpgIdentityTokensForChannel(channel);

  const std::string programChannelId = normalizeEpgIdentityToken(program.channelId);
  if (!programChannelId.empty()) {
    if (tokenListContains(strongTokens, programChannelId)) {
      return true;
    }

    // Some parser responses expose the XMLTV channel name in a field named
    // channelId. Only allow this loose comparison when the focused item has no
    // stronger identifiers, otherwise IDs such as 426095/426147 must remain
    // strict and must not be matched by title/time alone.
    if (strongTokens.empty() && tokenListContains(weakTokens, programChannelId)) {
      return true;
    }

    return false;
  }

  const std::string programChannelName = normalizeEpgIdentityToken(program.channelName);
  if (!programChannelName.empty()) {
    return tokenListContains(weakTokens, programChannelName) || tokenListContains(strongTokens, programChannelName);
  }

  return false;
}

std::vector<std::size_t> epgCandidateIndicesForChannel(const EpgPage &page, const Channel *channel) {
  std::vector<std::size_t> all;
  all.reserve(page.programs.size());
  for (std::size_t i = 0; i < page.programs.size(); ++i) {
    all.push_back(i);
  }

  if (!channel) {
    return all;
  }

  std::vector<std::size_t> identifiedMatches;
  bool pageHasIdentifiedPrograms = false;
  std::vector<std::string> distinctPageIds;

  auto addDistinctPageId = [&distinctPageIds](const std::string &value) {
    const std::string token = normalizeEpgIdentityToken(value);
    if (token.empty()) {
      return;
    }
    if (std::find(distinctPageIds.begin(), distinctPageIds.end(), token) == distinctPageIds.end()) {
      distinctPageIds.push_back(token);
    }
  };

  for (std::size_t i = 0; i < page.programs.size(); ++i) {
    const EpgProgram &program = page.programs[i];
    if (!epgProgramHasChannelIdentity(program)) {
      continue;
    }

    pageHasIdentifiedPrograms = true;
    addDistinctPageId(program.channelId);
    if (program.channelId.empty()) {
      addDistinctPageId(program.channelName);
    }

    if (epgProgramMatchesChannelIdentity(program, *channel)) {
      identifiedMatches.push_back(i);
    }
  }

  if (!identifiedMatches.empty()) {
    return identifiedMatches;
  }

  // Some parser responses are already scoped to the requested focused channel,
  // but the programme.channel value is the raw XMLTV id, while the app item only
  // has streamId/name/url metadata. In that situation a strict ID comparison
  // would hide a valid page as "EPG unavailable". If the page itself contains a
  // single EPG channel id, trust the parser-scoped page and match by time inside
  // that page. If multiple programme channel ids are present, keep protection
  // against borrowing another channel's current programme.
  if (pageHasIdentifiedPrograms) {
    // Called while rendering every frame: log each channel's decision once, not per frame.
    static std::set<std::string> loggedChannels;
    const bool firstTime = loggedChannels.size() < 4096 && loggedChannels.insert(channel->name).second;
    if (distinctPageIds.size() <= 1) {
      if (firstTime) {
        std::printf(
          "[KBORE][EPG][MATCH] no direct channel id match for '%s', but EPG page is single-channel id='%s'; trusting parser-scoped page\n",
          channel->name.c_str(),
          distinctPageIds.empty() ? "" : distinctPageIds.front().c_str()
        );
      }
      return all;
    }

    if (firstTime) {
      std::printf(
        "[KBORE][EPG][MATCH] no direct channel id match for '%s' and EPG page has %zu channel ids; refusing mixed-page fallback\n",
        channel->name.c_str(),
        distinctPageIds.size()
      );
    }
    return {};
  }

  return all;
}

enum class EpgMeridiem {
  None,
  AM,
  PM
};

enum class EpgTimeInterpretation {
  Exact,
  LocalWallClock
};

EpgMeridiem detectMeridiemInRange(const std::string &text, std::size_t start, std::size_t end) {
  if (start >= text.size()) {
    return EpgMeridiem::None;
  }

  end = std::min(end, text.size());

  for (std::size_t i = start; i < end; ++i) {
    const char first = static_cast<char>(std::tolower(static_cast<unsigned char>(text[i])));
    if (first != 'a' && first != 'p') {
      continue;
    }

    std::size_t j = i + 1;
    while (j < end && (std::isspace(static_cast<unsigned char>(text[j])) || text[j] == '.')) {
      ++j;
    }

    if (j >= end || static_cast<char>(std::tolower(static_cast<unsigned char>(text[j]))) != 'm') {
      continue;
    }

    std::size_t k = j + 1;
    while (k < end && text[k] == '.') {
      ++k;
    }

    // Reject words such as "America" while still accepting compact values like
    // "10:25PM". EPG time values must use 24h internally; AM/PM is only parsed
    // so PM programmes are not accidentally matched as morning programmes.
    if (k < end && std::isalpha(static_cast<unsigned char>(text[k]))) {
      continue;
    }

    return first == 'p' ? EpgMeridiem::PM : EpgMeridiem::AM;
  }

  return EpgMeridiem::None;
}

bool normalizeHourWithMeridiem(int &hour, EpgMeridiem meridiem) {
  if (meridiem == EpgMeridiem::None) {
    return hour >= 0 && hour <= 23;
  }

  // Some providers incorrectly append AM/PM to an already-24h value. Keep the
  // 24h value instead of rejecting the programme completely.
  if (hour == 0 || hour > 12) {
    return hour >= 0 && hour <= 23;
  }

  if (meridiem == EpgMeridiem::AM) {
    if (hour == 12) {
      hour = 0;
    }
  } else if (hour != 12) {
    hour += 12;
  }

  return hour >= 0 && hour <= 23;
}

struct ParsedClockEpgTime {
  int minutesOfDay = -1;
  int seconds = 0;
  int rawHour = -1;
  int rawMinute = -1;
  bool hasMeridiem = false;
  bool isPm = false;
};

int normalize12HourCandidateMinutes(int rawHour, int rawMinute, bool pm) {
  int hour = rawHour;
  if (hour == 12) {
    hour = pm ? 12 : 0;
  } else if (pm) {
    hour += 12;
  }
  return hour * 60 + rawMinute;
}

int positiveClockDurationMinutes(int startMinutes, int stopMinutes) {
  int duration = stopMinutes - startMinutes;
  if (duration <= 0) {
    duration += 24 * 60;
  }
  return duration;
}

bool canInferMissingMeridiem(const ParsedClockEpgTime &clock) {
  return !clock.hasMeridiem && clock.rawHour >= 1 && clock.rawHour <= 12;
}

void inferMissingMeridiemForClockRange(ParsedClockEpgTime &start, bool hasStart, ParsedClockEpgTime &stop, bool hasStop) {
  if (!hasStart || !hasStop) {
    return;
  }

  if (canInferMissingMeridiem(start) && stop.hasMeridiem) {
    const int amStart = normalize12HourCandidateMinutes(start.rawHour, start.rawMinute, false);
    const int pmStart = normalize12HourCandidateMinutes(start.rawHour, start.rawMinute, true);
    const int amDuration = positiveClockDurationMinutes(amStart, stop.minutesOfDay);
    const int pmDuration = positiveClockDurationMinutes(pmStart, stop.minutesOfDay);
    start.minutesOfDay = pmDuration < amDuration ? pmStart : amStart;
    start.hasMeridiem = true;
    start.isPm = pmDuration < amDuration;
  }

  if (canInferMissingMeridiem(stop) && start.hasMeridiem) {
    const int amStop = normalize12HourCandidateMinutes(stop.rawHour, stop.rawMinute, false);
    const int pmStop = normalize12HourCandidateMinutes(stop.rawHour, stop.rawMinute, true);
    const int amDuration = positiveClockDurationMinutes(start.minutesOfDay, amStop);
    const int pmDuration = positiveClockDurationMinutes(start.minutesOfDay, pmStop);
    stop.minutesOfDay = pmDuration < amDuration ? pmStop : amStop;
    stop.hasMeridiem = true;
    stop.isPm = pmDuration < amDuration;
  }
}

bool parseEpgTimeInternal(const std::string &value, std::time_t &timestamp, EpgTimeInterpretation interpretation) {
  const std::string text = trimEpgValue(value);
  if (text.empty()) {
    return false;
  }

  const bool allDigits = std::all_of(text.begin(), text.end(), [](char ch) {
    return std::isdigit(static_cast<unsigned char>(ch));
  });

  if (allDigits && text.size() >= 10 && text.size() <= 13) {
    long long raw = 0;

    try {
      raw = std::stoll(text);
    } catch (...) {
      return false;
    }

    if (text.size() == 13) raw /= 1000;
    if (raw <= 0) return false;

    // Numeric timestamps are already absolute Unix time. Do not reinterpret
    // them as local wall-clock values.
    timestamp = static_cast<std::time_t>(raw);
    return true;
  }

  auto localWallClockTimestamp = [](int year, int month, int day, int hour, int minute, int second, std::time_t &out) {
    return unixTimeFromLocal(year, month, day, hour, minute, second, out);
  };

  std::size_t dateTimePos = text.find('T');
  if (dateTimePos == std::string::npos && text.size() >= 16 && text[4] == '-' && text[7] == '-' && text[10] == ' ') {
    dateTimePos = 10;
  }

  if (dateTimePos != std::string::npos && text.size() >= dateTimePos + 6) {
    const int year = parseFixedInt(text, 0, 4, -1);
    const int month = parseFixedInt(text, 5, 2, -1);
    const int day = parseFixedInt(text, 8, 2, -1);
    int hour = parseFixedInt(text, dateTimePos + 1, 2, -1);
    const int minute = parseFixedInt(text, dateTimePos + 4, 2, -1);
    const int second = text.size() >= dateTimePos + 9 ? parseFixedInt(text, dateTimePos + 7, 2, 0) : 0;

    std::size_t zonePos = text.find_first_of("Zz+-", dateTimePos + 6);
    const std::size_t meridiemEnd = zonePos == std::string::npos ? text.size() : zonePos;
    const EpgMeridiem meridiem = detectMeridiemInRange(text, dateTimePos + 6, meridiemEnd);

    if (year < 0 || month < 1 || day < 1 || hour < 0 || minute < 0 || minute > 59 || second < 0 || second > 59 ||
        !normalizeHourWithMeridiem(hour, meridiem)) {
      return false;
    }

    if (zonePos != std::string::npos) {
      int offsetSeconds = 0;
      if (parseZoneOffsetSeconds(text.substr(zonePos), offsetSeconds)) {
        if (interpretation == EpgTimeInterpretation::LocalWallClock) {
          // Some parser/provider combinations return XMLTV/ISO values whose
          // date+hour already represent the intended playlist schedule, while
          // the trailing timezone belongs to the EPG source. Applying that
          // offset can move the programme by several hours (for example +0400
          // on a UTC-3 console shows a programme 7h early). In this guarded
          // interpretation we keep the full date+time, but ignore the explicit
          // offset and anchor it to the console local timezone.
          return localWallClockTimestamp(year, month, day, hour, minute, second, timestamp);
        }

        timestamp = static_cast<std::time_t>(
          epochFromUtcParts(year, month, day, hour, minute, second) - offsetSeconds
        );
        return true;
      }
    }

    return localWallClockTimestamp(year, month, day, hour, minute, second, timestamp);
  }

  // XMLTV common format: YYYYMMDDHHMMSS +/-ZZZZ
  if (text.size() >= 14 && std::all_of(text.begin(), text.begin() + 14, [](char ch) {
        return std::isdigit(static_cast<unsigned char>(ch));
      })) {
    const int year = parseFixedInt(text, 0, 4, -1);
    const int month = parseFixedInt(text, 4, 2, -1);
    const int day = parseFixedInt(text, 6, 2, -1);
    const int hour = parseFixedInt(text, 8, 2, -1);
    const int minute = parseFixedInt(text, 10, 2, -1);
    const int second = parseFixedInt(text, 12, 2, 0);

    if (year < 0 || month < 1 || day < 1 || hour < 0 || hour > 23 || minute < 0 || minute > 59 || second < 0 || second > 59) {
      return false;
    }

    int offsetSeconds = 0;
    std::size_t zonePos = text.find_first_of("+-", 14);
    if (zonePos != std::string::npos && parseZoneOffsetSeconds(text.substr(zonePos), offsetSeconds)) {
      if (interpretation == EpgTimeInterpretation::LocalWallClock) {
        return localWallClockTimestamp(year, month, day, hour, minute, second, timestamp);
      }
    } else {
      /*
        Match the Android parser: compact XMLTV values without an explicit
        timezone are interpreted as UTC, while ISO/local date strings without
        a timezone stay anchored to the device timezone.
      */
      offsetSeconds = 0;
    }

    timestamp = static_cast<std::time_t>(
      epochFromUtcParts(year, month, day, hour, minute, second) - offsetSeconds
    );
    return true;
  }

  return false;
}

bool parseEpgTime(const std::string &value, std::time_t &timestamp) {
  return parseEpgTimeInternal(value, timestamp, EpgTimeInterpretation::Exact);
}

bool parseEpgTimeLocalWallClock(const std::string &value, std::time_t &timestamp) {
  return parseEpgTimeInternal(value, timestamp, EpgTimeInterpretation::LocalWallClock);
}

bool epgValueHasExplicitTimezone(const std::string &value) {
  const std::string text = trimEpgValue(value);
  if (text.empty()) {
    return false;
  }

  std::size_t dateTimePos = text.find('T');
  if (dateTimePos == std::string::npos && text.size() >= 16 && text[4] == '-' && text[7] == '-' && text[10] == ' ') {
    dateTimePos = 10;
  }

  if (dateTimePos != std::string::npos && text.size() >= dateTimePos + 6) {
    return text.find_first_of("Zz+-", dateTimePos + 6) != std::string::npos;
  }

  if (text.size() >= 14 && std::all_of(text.begin(), text.begin() + 14, [](char ch) {
        return std::isdigit(static_cast<unsigned char>(ch));
      })) {
    return text.find_first_of("+-", 14) != std::string::npos;
  }

  return false;
}

bool parseExplicitEpgTimezoneOffsetSeconds(const std::string &value, int &offsetSeconds) {
  const std::string text = trimEpgValue(value);
  if (text.empty()) {
    return false;
  }

  std::size_t dateTimePos = text.find('T');
  if (dateTimePos == std::string::npos && text.size() >= 16 && text[4] == '-' && text[7] == '-' && text[10] == ' ') {
    dateTimePos = 10;
  }

  if (dateTimePos != std::string::npos && text.size() >= dateTimePos + 6) {
    const std::size_t zonePos = text.find_first_of("Zz+-", dateTimePos + 6);
    if (zonePos != std::string::npos) {
      return parseZoneOffsetSeconds(text.substr(zonePos), offsetSeconds);
    }
  }

  if (text.size() >= 14 && std::all_of(text.begin(), text.begin() + 14, [](char ch) {
        return std::isdigit(static_cast<unsigned char>(ch));
      })) {
    const std::size_t zonePos = text.find_first_of("+-", 14);
    if (zonePos != std::string::npos) {
      return parseZoneOffsetSeconds(text.substr(zonePos), offsetSeconds);
    }
  }

  return false;
}

int localUtcOffsetSeconds(std::time_t value) {
  PlatformLocalTime localTime;
  if (!localTimeFromUnix(value, localTime)) {
    return 0;
  }
  return localTime.utcOffsetSeconds;
}

bool parseClockOnlyEpgTimeDetailed(const std::string &value, ParsedClockEpgTime &clock) {
  const std::string text = trimEpgValue(value);
  if (text.size() < 4) {
    return false;
  }

  std::size_t colon = text.find(':');
  if (colon == std::string::npos || colon == 0 || colon > 2 || colon + 2 >= text.size()) {
    return false;
  }

  int hour = 0;
  for (std::size_t i = 0; i < colon; ++i) {
    if (!std::isdigit(static_cast<unsigned char>(text[i]))) {
      return false;
    }
    hour = hour * 10 + (text[i] - '0');
  }

  if (!std::isdigit(static_cast<unsigned char>(text[colon + 1])) ||
      !std::isdigit(static_cast<unsigned char>(text[colon + 2]))) {
    return false;
  }

  const int minute = (text[colon + 1] - '0') * 10 + (text[colon + 2] - '0');
  int parsedSeconds = 0;
  std::size_t timeEnd = colon + 3;

  if (text.size() >= colon + 6 && text[colon + 3] == ':' &&
      std::isdigit(static_cast<unsigned char>(text[colon + 4])) &&
      std::isdigit(static_cast<unsigned char>(text[colon + 5]))) {
    parsedSeconds = (text[colon + 4] - '0') * 10 + (text[colon + 5] - '0');
    timeEnd = colon + 6;
  }

  const EpgMeridiem meridiem = detectMeridiemInRange(text, timeEnd, text.size());
  const int rawHour = hour;

  if (minute < 0 || minute > 59 || parsedSeconds < 0 || parsedSeconds > 59 ||
      !normalizeHourWithMeridiem(hour, meridiem)) {
    return false;
  }

  clock.minutesOfDay = hour * 60 + minute;
  clock.seconds = parsedSeconds;
  clock.rawHour = rawHour;
  clock.rawMinute = minute;
  clock.hasMeridiem = meridiem != EpgMeridiem::None;
  clock.isPm = meridiem == EpgMeridiem::PM;
  return true;
}

bool parseClockOnlyEpgTime(const std::string &value, int &minutesOfDay, int &seconds) {
  ParsedClockEpgTime clock;
  if (!parseClockOnlyEpgTimeDetailed(value, clock)) {
    return false;
  }

  minutesOfDay = clock.minutesOfDay;
  seconds = clock.seconds;
  return true;
}

std::time_t localDateWithClock(std::time_t anchor, int minutesOfDay, int seconds, int dayOffset = 0) {
  PlatformLocalTime localDate;
  if (!localTimeFromUnix(anchor, localDate)) {
    return static_cast<std::time_t>(-1);
  }

  std::time_t out{};
  if (!unixTimeFromLocal(
        localDate.year,
        localDate.month,
        localDate.day + dayOffset,
        minutesOfDay / 60,
        minutesOfDay % 60,
        seconds,
        out)) {
    return static_cast<std::time_t>(-1);
  }
  return out;
}

struct ResolvedEpgRange {
  bool hasAnyTime = false;
  bool hasStartTime = false;
  bool hasDatedTime = false;
  bool validRange = false;
  std::time_t start = 0;
  std::time_t stop = 0;
};

ResolvedEpgRange resolveEpgRangeForNow(
  const EpgProgram &program,
  std::time_t now,
  const EpgPage *page = nullptr,
  std::size_t index = 0,
  EpgTimeInterpretation interpretation = EpgTimeInterpretation::Exact
) {
  ResolvedEpgRange range;

  std::time_t start{};
  std::time_t stop{};
  const bool hasDatedStart = interpretation == EpgTimeInterpretation::LocalWallClock
    ? parseEpgTimeLocalWallClock(program.start, start)
    : parseEpgTime(program.start, start);
  bool hasDatedStop = interpretation == EpgTimeInterpretation::LocalWallClock
    ? parseEpgTimeLocalWallClock(program.stop, stop)
    : parseEpgTime(program.stop, stop);

  ParsedClockEpgTime startClockParsed;
  ParsedClockEpgTime stopClockParsed;
  const bool hasClockStart = !hasDatedStart && parseClockOnlyEpgTimeDetailed(program.start, startClockParsed);
  const bool hasClockStop = !hasDatedStop && parseClockOnlyEpgTimeDetailed(program.stop, stopClockParsed);

  inferMissingMeridiemForClockRange(startClockParsed, hasClockStart, stopClockParsed, hasClockStop);

  int startClock = startClockParsed.minutesOfDay;
  int stopClock = stopClockParsed.minutesOfDay;
  int startSecond = startClockParsed.seconds;
  int stopSecond = stopClockParsed.seconds;

  range.hasAnyTime = hasDatedStart || hasDatedStop || hasClockStart || hasClockStop;
  range.hasStartTime = hasDatedStart || hasClockStart;
  range.hasDatedTime = hasDatedStart || hasDatedStop;

  if (hasDatedStart) {
    range.start = applyRuntimeEpgOffset(start);
  } else if (hasClockStart) {
    int dayOffset = 0;
    if (hasClockStop && stopClock <= startClock) {
      PlatformLocalTime nowLocal;
      if (!localTimeFromUnix(now, nowLocal)) {
        return range;
      }
      const int nowClock = nowLocal.hour * 60 + nowLocal.minute;
      if (nowClock < stopClock) {
        dayOffset = -1;
      }
    }

    range.start = applyRuntimeEpgOffset(localDateWithClock(now, startClock, startSecond, dayOffset));
  }

  if (hasDatedStop) {
    range.stop = applyRuntimeEpgOffset(stop);
  } else if (hasClockStop) {
    int dayOffset = 0;
    if (hasClockStart && stopClock <= startClock) {
      PlatformLocalTime nowLocal;
      if (!localTimeFromUnix(now, nowLocal)) {
        return range;
      }
      const int nowClock = nowLocal.hour * 60 + nowLocal.minute;
      dayOffset = nowClock < stopClock ? 0 : 1;
    }

    const std::time_t anchor = hasDatedStart ? range.start : now;
    range.stop = applyRuntimeEpgOffset(localDateWithClock(anchor, stopClock, stopSecond, dayOffset));
  }

  const bool hasStart = hasDatedStart || hasClockStart;
  bool hasStop = hasDatedStop || hasClockStop;

  if (hasStart && !hasStop && page) {
    for (std::size_t j = index + 1; j < page->programs.size(); ++j) {
      ResolvedEpgRange next = resolveEpgRangeForNow(page->programs[j], now, nullptr, 0, interpretation);
      if (next.hasStartTime && next.start > range.start) {
        range.stop = next.start;
        hasStop = true;
        break;
      }
    }

    if (!hasStop) {
      range.stop = range.start + 3 * 60 * 60;
      hasStop = true;
    }
  }

  if (hasStart && hasStop && range.start != static_cast<std::time_t>(-1) && range.stop != static_cast<std::time_t>(-1)) {
    if (range.stop <= range.start && (hasClockStart || hasClockStop)) {
      range.stop += 24 * 60 * 60;
    }

    range.validRange = range.stop > range.start;
  }

  return range;
}

bool epgPageHasDatedTimes(const EpgPage &page) {
  for (const EpgProgram &program : page.programs) {
    std::time_t ignored{};
    if (parseEpgTime(program.start, ignored) || parseEpgTime(program.stop, ignored)) {
      return true;
    }
  }

  return false;
}

bool epgPageHasExplicitTimezone(const EpgPage &page) {
  for (const EpgProgram &program : page.programs) {
    if (epgValueHasExplicitTimezone(program.start) || epgValueHasExplicitTimezone(program.stop)) {
      return true;
    }
  }

  return false;
}

bool epgPageHasLargeTimezoneDelta(const EpgPage &page, std::time_t now) {
  int sourceOffsetSeconds = 0;
  bool foundOffset = false;

  for (const EpgProgram &program : page.programs) {
    if (parseExplicitEpgTimezoneOffsetSeconds(program.start, sourceOffsetSeconds) ||
        parseExplicitEpgTimezoneOffsetSeconds(program.stop, sourceOffsetSeconds)) {
      foundOffset = true;
      break;
    }
  }

  if (!foundOffset) {
    return false;
  }

  const int localOffset = localUtcOffsetSeconds(now);
  const int delta = std::abs(sourceOffsetSeconds - localOffset);

  // Do not reinterpret normal UTC/local differences of 1-4 hours. The reported
  // bug is a large source-offset drift (for example +0400 EPG on a UTC-3 console
  // = 7h), which should use the EPG date+clock as the playlist local schedule.
  return delta >= 5 * 60 * 60;
}

std::string formatLocalClock(std::time_t timestamp) {
  PlatformLocalTime localTime;
  if (!localTimeFromUnix(timestamp, localTime)) {
    return "--:--";
  }

  char buffer[8] = {};
  std::snprintf(buffer, sizeof(buffer), "%02d:%02d", localTime.hour, localTime.minute);
  return buffer;
}

std::string formatEpgClock(const std::string &value, EpgTimeInterpretation interpretation = EpgTimeInterpretation::Exact) {
  std::time_t timestamp{};
  const bool parsedTimestamp = interpretation == EpgTimeInterpretation::LocalWallClock
    ? parseEpgTimeLocalWallClock(value, timestamp)
    : parseEpgTime(value, timestamp);
  if (parsedTimestamp) {
    return formatLocalClock(applyRuntimeEpgOffset(timestamp));
  }

  ParsedClockEpgTime clock;
  if (parseClockOnlyEpgTimeDetailed(value, clock)) {
    int minutes = clock.minutesOfDay + runtimeEpgOffsetMinutes();
    minutes %= 24 * 60;
    if (minutes < 0) {
      minutes += 24 * 60;
    }
    char buffer[8] = {};
    std::snprintf(buffer, sizeof(buffer), "%02d:%02d", minutes / 60, minutes % 60);
    return buffer;
  }

  return value.size() > 5 ? value.substr(0, 5) : value;
}

struct EpgProgramMatch {
  int index = -1;
  EpgTimeInterpretation interpretation = EpgTimeInterpretation::Exact;
};

int currentProgramIndexForInterpretation(const EpgPage &page, EpgTimeInterpretation interpretation, const Channel *channel = nullptr) {
  if (page.programs.empty()) {
    return -1;
  }

  const std::vector<std::size_t> candidates = epgCandidateIndicesForChannel(page, channel);
  if (candidates.empty()) {
    return -1;
  }

  const std::time_t now = currentUnixTime();
  bool anyTimed = false;

  for (std::size_t i : candidates) {
    const ResolvedEpgRange range = resolveEpgRangeForNow(page.programs[i], now, &page, i, interpretation);
    anyTimed = anyTimed || range.hasAnyTime;

    // Match against the resolved full timestamp, not just HH:mm. Full dated EPG
    // values must overlap the current date/time, and the programme must belong
    // to the focused channel when the EPG response carries channel IDs/names.
    if (range.validRange && now >= range.start && now < range.stop) {
      return static_cast<int>(i);
    }
  }

  // Do not fall back to the first/nearest programme when the EPG page has times.
  // Example: at 10:46, a clock-only 03:00-05:00 programme is a valid timed range
  // from today, but it is not current, so the UI must show unavailable instead
  // of presenting it as NOW.
  return anyTimed ? -1 : static_cast<int>(candidates.front());
}

EpgProgramMatch currentProgramMatch(const EpgPage &page, const Channel *channel = nullptr) {
  EpgProgramMatch match;
  match.index = currentProgramIndexForInterpretation(page, EpgTimeInterpretation::Exact, channel);

  // Keep one canonical timeline. XMLTV timestamps such as
  // 20260608211500 -0300 already describe an absolute instant. Reinterpreting
  // the same date+clock as local wall-clock can pair the display range from one
  // interpretation with a title from another slot/channel.
  match.interpretation = EpgTimeInterpretation::Exact;
  return match;
}

int currentProgramIndex(const EpgPage &page, const Channel *channel = nullptr) {
  return currentProgramMatch(page, channel).index;
}

int nextProgramIndexAfter(const EpgPage &page, int currentIndex, const Channel *channel = nullptr) {
  if (currentIndex < 0) {
    return -1;
  }

  const std::vector<std::size_t> candidates = epgCandidateIndicesForChannel(page, channel);
  for (std::size_t i : candidates) {
    if (static_cast<int>(i) > currentIndex) {
      return static_cast<int>(i);
    }
  }

  return -1;
}

std::string formatEpgRange(const EpgProgram &program, EpgTimeInterpretation interpretation = EpgTimeInterpretation::Exact) {
  const std::string start = formatEpgClock(program.start, interpretation);
  const std::string stop = formatEpgClock(program.stop, interpretation);

  if (start == "--:--" && stop == "--:--") {
    return "";
  }

  if (stop == "--:--") {
    return start;
  }

  if (start == "--:--") {
    return stop;
  }

  return start + "-" + stop;
}


std::vector<std::string> wrapText(const std::string &text, std::size_t maxCharsPerLine) {
  std::vector<std::string> lines;

  if (text.empty()) {
    return lines;
  }

  std::string current;
  std::string word;

  auto flushWord = [&]() {
    if (word.empty()) {
      return;
    }

    if (word.size() > maxCharsPerLine) {
      if (!current.empty()) {
        lines.push_back(current);
        current.clear();
      }

      for (std::size_t i = 0; i < word.size(); i += maxCharsPerLine) {
        lines.push_back(word.substr(i, maxCharsPerLine));
      }

      word.clear();
      return;
    }

    if (current.empty()) {
      current = word;
    } else if (current.size() + 1 + word.size() <= maxCharsPerLine) {
      current += " ";
      current += word;
    } else {
      lines.push_back(current);
      current = word;
    }

    word.clear();
  };

  for (char ch : text) {
    if (ch == ' ' || ch == '\n' || ch == '\t') {
      flushWord();

      if (ch == '\n' && !current.empty()) {
        lines.push_back(current);
        current.clear();
      }

      continue;
    }

    word.push_back(ch);
  }

  flushWord();

  if (!current.empty()) {
    lines.push_back(current);
  }

  return lines;
}

void drawWrappedText(
  Graphics &gfx,
  const std::string &text,
  int x,
  int y,
  int maxLines,
  std::size_t maxCharsPerLine,
  int scale,
  Color color,
  bool bold = false
) {
  const std::vector<std::string> lines = wrapText(text, maxCharsPerLine);

  const int lineHeight = scale <= 1 ? 14 : 18;

  for (int i = 0; i < maxLines && i < static_cast<int>(lines.size()); ++i) {
    std::string line = lines[static_cast<std::size_t>(i)];

    if (i == maxLines - 1 && static_cast<int>(lines.size()) > maxLines) {
      if (line.size() > 3) {
        line = line.substr(0, line.size() - 3) + "...";
      } else {
        line += "...";
      }
    }

    gfx.drawText(line, x, y + i * lineHeight, scale, color, bold);
  }
}

std::string safePlaylistId(const std::string &name, Provider provider) {
  std::string out = toString(provider);

  for (char ch : name) {
    unsigned char c = static_cast<unsigned char>(ch);

    if (std::isalnum(c)) {
      out.push_back('-');
      out.push_back(static_cast<char>(std::tolower(c)));
    } else if ((ch == '-' || ch == '_') && !out.empty() && out.back() != '-') {
      out.push_back('-');
    }
  }

  while (!out.empty() && out.back() == '-') {
    out.pop_back();
  }

  return out + "-" + std::to_string(nowMs());
}

std::string trimText(std::string value) {
  while (!value.empty() && std::isspace(static_cast<unsigned char>(value.front()))) {
    value.erase(value.begin());
  }

  while (!value.empty() && std::isspace(static_cast<unsigned char>(value.back()))) {
    value.pop_back();
  }

  return value;
}

std::string formatReleaseDate(std::string value) {
  value = trimText(value);
  if (value.empty()) {
    return "";
  }

  int year = -1;
  int month = -1;
  int day = -1;

  if (value.size() >= 10 && value[4] == '-' && value[7] == '-') {
    year = parseFixedInt(value, 0, 4, -1);
    month = parseFixedInt(value, 5, 2, -1);
    day = parseFixedInt(value, 8, 2, -1);
  } else if (value.size() >= 10 && value[4] == '/' && value[7] == '/') {
    year = parseFixedInt(value, 0, 4, -1);
    month = parseFixedInt(value, 5, 2, -1);
    day = parseFixedInt(value, 8, 2, -1);
  } else if (value.size() >= 10 && value[2] == '/' && value[5] == '/') {
    day = parseFixedInt(value, 0, 2, -1);
    month = parseFixedInt(value, 3, 2, -1);
    year = parseFixedInt(value, 6, 4, -1);
  }

  if (year < 0 || year > 9999 || month < 1 || month > 12 || day < 1 || day > 31) {
    return value;
  }

  char buffer[32] = {};
  std::snprintf(buffer, sizeof(buffer), "%02d/%02d/%04d", day, month, year);
  return buffer;
}

std::string trimTrailingSlashLocal(std::string value) {
  while (!value.empty() && value.back() == '/') {
    value.pop_back();
  }

  return value;
}

int nodeCount(const MediaNode &node) {
  if (node.totalItems > 0) return node.totalItems;
  if (node.totalChannels > 0) return node.totalChannels;
  if (node.childCount > 0) return node.childCount;
  return static_cast<int>(node.children.size());
}

bool nodeCanHaveChildren(const MediaNode &node) {
  return node.hasChildren || node.childCount > 0 || !node.children.empty();
}

bool nodeChildrenAreItems(const MediaNode &node) {
  if (node.children.empty()) {
    return false;
  }

  bool hasPlayableItem = false;

  for (const auto &child : node.children) {
    if (nodeCanHaveChildren(child)) {
      return false;
    }

    if (child.playable || !child.url.empty()) {
      hasPlayableItem = true;
    }
  }

  return hasPlayableItem;
}

std::string nodeDisplayTitle(const MediaNode &node) {
  return node.title.empty() ? node.name : node.title;
}

bool channelMatchesNode(const Channel &channel, const MediaNode &node) {
  if (!channel.id.empty() && !node.id.empty() && channel.id == node.id) {
    return true;
  }

  if (!channel.url.empty() && !node.url.empty() && channel.url == node.url) {
    return true;
  }

  if (!channel.streamId.empty() && !node.streamId.empty() && channel.streamId == node.streamId) {
    return true;
  }

  if (!channel.tvgId.empty() && !node.tvgId.empty() && channel.tvgId == node.tvgId) {
    return true;
  }

  const std::string title = nodeDisplayTitle(node);
  return !channel.name.empty() &&
    !title.empty() &&
    channel.name == title &&
    channel.type == streamTypeFromString(node.type);
}

}

static int windowStart(int selected, int size, int maxRows);
static int gridWindowStart(int selected, int size, int columns, int rows);

App::App() : api_(loadConfig()), player_(createPlayerBackend()) {
  splashStartedAtMs_ = nowMs();
  splashVisible_ = true;

  state_.config = loadConfig();
  setUiLanguage(state_.config.uiLanguage);
  api_ = ParserApiClient(state_.config);
  loadFavoritesForActivePlaylist();
  clearSearch();

  const PlaylistConfig *playlist = activePlaylist();
  setRuntimeEpgOffsetMinutes(playlist ? playlist->epgOffsetMinutes : 0);

  if (playlist) {
    startPlaylistLoad(*playlist);
  } else if (loadManifest(state_.manifest) && (!state_.manifest.nodes.empty() || !state_.manifest.types.empty())) {
    state_.hasManifest = true;
    state_.message =
      tr("Loaded cached manifest: ") +
      std::to_string(state_.manifest.totalChannels) +
      tr(" channels");
  } else {
    state_.message = controlText(tr("Press + to add an M3U or Xtream playlist"), '+');
  }

  startChannelWorker();
  startEpgWorker();
  startNodeLoadWorker();
}

App::~App() {
  setMediaPlaybackActive(false);

  if (player_) {
    player_->close();
    player_.reset();
  }

  stopChannelWorker();
  stopEpgWorker();
  stopNodeLoadWorker();
  cancelStreamProbe();
  if (streamProbeThread_.joinable()) {
    streamProbeThread_.join();
  }
  pendingPlayer_.reset();
  if (vodDetailsThread_.joinable()) {
    vodDetailsThread_.join();
  }
  if (searchThread_.joinable()) {
    searchThread_.join();
  }
}

// Sleeps only for what is left of a ~60 fps frame (the work already spent counts), instead of a
// fixed 16 ms after rendering, and logs frame work time every few seconds for profiling.
void App::paceFrame() {
  constexpr long long kFrameBudgetMs = 16;
  constexpr int kPerfWindow = 180;
  const long long workMs = nowMs() - frameStartMs_;

  frameWorkSamples_.push_back(static_cast<int>(workMs));
  if (static_cast<int>(frameWorkSamples_.size()) >= kPerfWindow) {
    std::vector<int> sorted = frameWorkSamples_;
    std::sort(sorted.begin(), sorted.end());
    long long total = 0;
    for (int value : sorted) total += value;
    const int p50 = sorted[sorted.size() / 2];
    const int p95 = sorted[(sorted.size() * 95) / 100];
    std::printf(
      "[KBORE][PERF] frames=%zu work_ms avg=%.1f p50=%d p95=%d max=%d over_budget=%zu\n",
      sorted.size(),
      double(total) / double(sorted.size()),
      p50,
      p95,
      sorted.back(),
      static_cast<std::size_t>(std::count_if(sorted.begin(), sorted.end(), [](int v) { return v > 16; }))
    );
    frameWorkSamples_.clear();
  }

  if (workMs < kFrameBudgetMs) {
    sleepMs(static_cast<int>(kFrameBudgetMs - workMs));
  }
  frameStartMs_ = nowMs();
}

int App::run() {
  render();
  frameStartMs_ = nowMs();

  while (state_.running) {
    const bool hadPlaylistLoad = playlistLoadActive();
    updatePlaylistLoad();
    updateCacheSave();

    if (hadPlaylistLoad && !playlistLoadActive()) {
      render();
      paceFrame();
      continue;
    }

    if (splashVisible_) {
      InputEvent input = pollInput();

      if (input.type == InputType::Button && input.button == Button::Quit) {
        state_.running = false;
        break;
      }

      render();
      paceFrame();
      continue;
    }

    if (playlistLoadActive()) {
      InputEvent input = pollInput();

      if (input.type == InputType::Button && input.button == Button::Quit) {
        state_.running = false;
        break;
      }

      render();
      paceFrame();
      continue;
    }

    if (state_.screen == ScreenId::Player) {
      InputEvent input = pollInput();

      if (input.type != InputType::None) {
        handleInput(input);
      }

      applyPlaybackSleepPolicy();
      render();
      paceFrame();
      continue;
    }

    InputEvent input = pollInput();
    if (input.type != InputType::None) {
      handleInput(input);
    }
    render();
    paceFrame();
  }

  setMediaPlaybackActive(false);
  return 0;
}

void App::handleInput(const InputEvent &event) {
  if (event.type == InputType::Button || event.type == InputType::TouchDown) {
    ++inputCount_;  // Any user action cancels a pending folder auto-open (see drainFinishedNodeLoads).
  }
  if (event.type == InputType::Button) {
    handle(event.button);
    return;
  }

  if (event.type == InputType::TouchDown) {
    touchActive_ = true;
    touchDragging_ = false;
    touchFingerId_ = event.fingerId;
    touchStartX_ = event.x;
    touchStartY_ = event.y;
    touchLastX_ = event.x;
    touchLastY_ = event.y;
    home_.dragRow = kHomeDragNone;
    if (state_.screen == ScreenId::Player) {
      const long long now = nowMs();
      playerTouchOverlayWasVisible_ =
        !state_.playerFrameSeen ||
        now < state_.playerOverlayUntilMs ||
        (player_ && player_->isPaused()) ||
        !player_ ||
        !player_->isOpen();
      state_.playerOverlayUntilMs = now + 5000;
      state_.lastPlaybackInputMs = now;
      playerTouchLastSeekMs_ = 0;
    }
    return;
  }

  if (!touchActive_ || event.fingerId != touchFingerId_) {
    return;
  }

  if (event.type == InputType::TouchMove) {
    const int dx = event.x - touchStartX_;
    const int dy = event.y - touchStartY_;
    if (dx * dx + dy * dy > 12 * 12) {
      touchDragging_ = true;
    }
    if (state_.screen == ScreenId::Player &&
        touchStartX_ <= 160 &&
        dx >= 120 &&
        std::abs(dy) <= 90) {
      touchDragging_ = true;
      handle(Button::Back);
      touchActive_ = false;
      touchFingerId_ = -1;
      return;
    }
    if (touchDragging_ && state_.screen == ScreenId::Dashboard) {
      handleDashboardTouchDrag(event.x, event.y);
    } else if (touchDragging_ && state_.screen == ScreenId::Player) {
      handlePlayerTouchDrag(event.x, event.y);
    } else if (touchDragging_) {
      handleSecondaryTouchDrag(event.x, event.y);
    }
    return;
  }

  if (event.type == InputType::TouchUp) {
    const bool activate = !touchDragging_;
    if (touchDragging_ && state_.screen == ScreenId::Player) {
      playerTouchLastSeekMs_ = 0;
      handlePlayerTouchDrag(event.x, event.y);
    }
    touchActive_ = false;
    touchFingerId_ = -1;
    if (activate) {
      handleTouchTap(event.x, event.y);
    }
  }
}

void App::handleTouchTap(int x, int y) {
  if (splashVisible_ || playlistLoadActive() || state_.loading) {
    return;
  }

  switch (state_.screen) {
    case ScreenId::Dashboard:
      handleDashboardTouchTap(x, y);
      break;
    case ScreenId::AddPlaylist:
    case ScreenId::Playlists:
      // Legacy playlist screens now live in Settings > Playlists.
      openSettingsScreen(kSectionPlaylists, true);
      break;
    case ScreenId::Settings:
      handleSettingsTouchTap(x, y);
      break;
    case ScreenId::Parental:
      handleParentalTouchTap(x, y);
      break;
    case ScreenId::Player:
      handlePlayerTouchTap(x, y);
      break;
    default:
      break;
  }
}

void App::handleDashboardTouchTap(int x, int y) {
  auto contains = [&](int left, int top, int width, int height) {
    return x >= left && x < left + width && y >= top && y < top + height;
  };

  if (contains(kDashPlaylistX, kDashPlaylistY - 6, kDashPlaylistW, kDashPlaylistH + 12)) {
    state_.focus = FocusColumn::Playlist;
    handleDashboard(Button::Select);
    return;
  }
  if (contains(kDashSettingsX - 8, kDashSettingsY - 8, kDashSettingsSize + 16, kDashSettingsSize + 16)) {
    openSettingsScreen();
    return;
  }

  const int typeCount = static_cast<int>(visibleTypes().size());
  const int typeStart = windowStart(state_.selectedType, typeCount, kDashTypeRows);
  for (int row = 0; row < kDashTypeRows; ++row) {
    const int index = typeStart + row;
    if (index < typeCount && contains(kDashRailX + 12, kDashRailRowsY + row * kDashRailRowPitch, kDashRailW - 24, kDashRailRowPitch)) {
      state_.selectedType = index;
      state_.focus = FocusColumn::Types;
      handleDashboard(Button::Select);
      return;
    }
  }

  if (selectedTypeIsHome()) {
    handleHomeTouchTap(x, y);
    return;
  }

  const int categoryCount = usingNodeTree()
    ? (currentNodeChildrenAreItems() ? 1 : static_cast<int>(currentNodeChildren().size()))
    : static_cast<int>(visibleCategoriesForSelectedType().size());
  const int categoryStart = windowStart(state_.selectedCategory, categoryCount, kDashCatRows);
  for (int row = 0; row < kDashCatRows; ++row) {
    const int index = categoryStart + row;
    if (index < categoryCount && contains(kDashCatX + 12, kDashRowsY + row * kDashCatRowPitch, kDashCatW - 24, kDashCatRowPitch)) {
      state_.selectedCategory = index;
      state_.selectedChannel = 0;
      state_.focus = FocusColumn::Categories;
      handleDashboard(Button::Select);
      return;
    }
  }

  const int channelCount = usingNodeTree()
    ? static_cast<int>(previewNodeChildren().size())
    : static_cast<int>(state_.loadedChannels.size());
  if (state_.channelGridView) {
    const int start = gridWindowStart(state_.selectedChannel, channelCount, kDashGridColumns, kDashGridRows);
    for (int row = 0; row < kDashGridRows; ++row) {
      for (int col = 0; col < kDashGridColumns; ++col) {
        const int index = start + row * kDashGridColumns + col;
        const int cardX = kDashChanX + 14 + col * (kDashGridCardW + kDashGridGap);
        const int cardY = kDashRowsY + row * (kDashGridCardH + kDashGridGap);
        if (index < channelCount && contains(cardX, cardY, kDashGridCardW, kDashGridCardH)) {
          state_.selectedChannel = index;
          state_.focus = FocusColumn::Channels;
          if (x >= cardX + kDashGridCardW - 52 && y < cardY + 52) {
            handleDashboard(Button::FavoriteToggle);
            return;
          }
          handleDashboard(Button::Select);
          return;
        }
      }
    }
  } else {
    const int start = windowStart(state_.selectedChannel, channelCount, kDashListRows);
    for (int row = 0; row < kDashListRows; ++row) {
      const int index = start + row;
      if (index < channelCount && contains(kDashChanX + 14, kDashRowsY + row * kDashChanRowPitch, kDashChanW - 28, kDashChanRowPitch)) {
        state_.selectedChannel = index;
        state_.focus = FocusColumn::Channels;
        if (x >= kDashChanX + kDashChanW - 70) {
          handleDashboard(Button::FavoriteToggle);
          return;
        }
        handleDashboard(Button::Select);
        return;
      }
    }
  }
}

void App::handleDashboardTouchDrag(int x, int y) {
  const int bodyH = selectedTypeIsHome() ? kDashHomeBodyH : kDashBodyH;
  if (touchStartY_ < kDashBodyY || touchStartY_ >= kDashBodyY + bodyH) {
    return;
  }

  int rowHeight = 0;
  int *selected = nullptr;
  int count = 0;
  FocusColumn column = FocusColumn::Types;

  if (touchStartX_ >= kDashRailX && touchStartX_ < kDashRailX + kDashRailW) {
    rowHeight = kDashRailRowPitch;
    selected = &state_.selectedType;
    count = static_cast<int>(visibleTypes().size());
    column = FocusColumn::Types;
  } else if (selectedTypeIsHome()) {
    handleHomeTouchDrag(x, y);
    return;
  } else if (touchStartX_ >= kDashCatX && touchStartX_ < kDashCatX + kDashCatW) {
    rowHeight = kDashCatRowPitch;
    selected = &state_.selectedCategory;
    count = usingNodeTree()
      ? (currentNodeChildrenAreItems() ? 1 : static_cast<int>(currentNodeChildren().size()))
      : static_cast<int>(visibleCategoriesForSelectedType().size());
    column = FocusColumn::Categories;
  } else if (touchStartX_ >= kDashChanX && touchStartX_ < kDashChanX + kDashChanW) {
    rowHeight = state_.channelGridView ? kDashGridCardH + kDashGridGap : kDashChanRowPitch;
    selected = &state_.selectedChannel;
    count = usingNodeTree()
      ? static_cast<int>(previewNodeChildren().size())
      : static_cast<int>(state_.loadedChannels.size());
    column = FocusColumn::Channels;
  } else {
    return;
  }

  const int deltaY = y - touchLastY_;
  if (rowHeight <= 0 || std::abs(deltaY) < rowHeight / 2 || !selected || count <= 0) {
    return;
  }

  const int direction = deltaY < 0 ? 1 : -1;
  const int itemStep = column == FocusColumn::Channels && state_.channelGridView ? 2 : 1;
  const int oldSelection = *selected;
  *selected = std::clamp(*selected + direction * itemStep, 0, count - 1);
  touchLastY_ = y;

  if (*selected == oldSelection) {
    return;
  }

  state_.focus = column;
  if (column == FocusColumn::Types) {
    state_.nodePath.clear();
    state_.selectedCategory = 0;
    state_.selectedChannel = 0;
    if (!usingNodeTree()) {
      resetLoadedChannels();
    }
  } else if (column == FocusColumn::Categories) {
    state_.selectedChannel = 0;
    if (!usingNodeTree()) {
      resetLoadedChannels();
    }
  } else if (!usingNodeTree()) {
    maybePreloadNextPage();
  }

  normalizeIndexes();
  loadVisibleEpgForChannelList();
  loadSelectedEpg(false, false);
}

void App::handleSettingsTouchTap(int x, int y) {
  if (y >= kSettingsFooterY) {
    handle(Button::Back);
    return;
  }

  const auto &sections = settingsSections();
  const int count = static_cast<int>(sections.size());
  if (x >= kSettingsNavX && x < kSettingsNavX + kSettingsNavW) {
    for (int i = 0; i < count; ++i) {
      const int top = settingsNavItemY(i, count);
      if (y >= top && y < top + kSettingsNavItemH) {
        state_.settingsSection = i;
        state_.settingsInSections = true;
        return;
      }
    }
    return;
  }

  const std::vector<int> options = settingsSectionOptions(std::clamp(state_.settingsSection, 0, count - 1));
  const int optionCount = static_cast<int>(options.size());
  int focusedPosition = 0;
  for (int j = 0; j < optionCount; ++j) {
    if (options[static_cast<std::size_t>(j)] == state_.selectedSettingsOption) focusedPosition = j;
  }
  const int firstRow = state_.settingsInSections ? 0 : windowStart(focusedPosition, optionCount, kSettingsVisibleRows);
  for (int row = 0; row < kSettingsVisibleRows && firstRow + row < optionCount; ++row) {
    const int top = kSettingsRowsY + row * kSettingsRowPitch;
    if (y < top || y >= top + kSettingsRowH || x < kSettingsInnerX || x >= kSettingsInnerRight) {
      continue;
    }
    const int option = options[static_cast<std::size_t>(firstRow + row)];
    state_.settingsInSections = false;
    state_.selectedSettingsOption = option;
    if (settingsOptionActs(option) || option >= kOptionPlaylistBase) {
      handle(Button::Select);
    } else if (x >= kStepperLeftX - 8 && x < kStepperValueX) {
      handle(Button::Left);
    } else if (x >= kStepperRightX - 8) {
      handle(Button::Right);
    }
    return;
  }
}

void App::handleParentalTouchTap(int x, int y) {
  if (y >= kSettingsFooterY) {
    handleParental(Button::Back);
    return;
  }
  if (x >= kParentalPinX && x < kParentalPinX + kParentalPinW && y >= kParentalPinY && y < kParentalPinY + kParentalPinH) {
    handleParental(Button::FavoriteToggle);
    return;
  }

  const std::vector<StreamType> streamTypes{StreamType::Live, StreamType::Movies, StreamType::Series, StreamType::Radio};
  if (y >= kParentalTabsY && y < kParentalTabsY + kParentalTabH) {
    int tabX = kSettingsInnerX;
    for (int index = 0; index < static_cast<int>(streamTypes.size()); ++index) {
      const int tabW = parentalTabWidth(gfx_, streamTypes[static_cast<std::size_t>(index)]);
      if (x >= tabX && x < tabX + tabW) {
        state_.selectedParentalType = index;
        state_.selectedParentalCategory = 0;
        return;
      }
      tabX += tabW + 10;
    }
    return;
  }

  const int typeIndex = std::clamp(state_.selectedParentalType, 0, 3);
  const int categoryCount = static_cast<int>(parentalCategoriesForType(streamTypes[static_cast<std::size_t>(typeIndex)]).size());
  const int start = windowStart(state_.selectedParentalCategory, categoryCount, kParentalVisibleRows);
  for (int row = 0; row < kParentalVisibleRows; ++row) {
    const int top = kParentalRowsY + row * kParentalRowPitch;
    const int index = start + row;
    if (index < categoryCount && x >= kSettingsInnerX && x < kSettingsInnerRight && y >= top && y < top + kParentalRowH) {
      state_.selectedParentalCategory = index;
      handleParental(Button::Select);
      return;
    }
  }
}

void App::handleSecondaryTouchDrag(int x, int y) {
  const int deltaY = y - touchLastY_;
  if (std::abs(deltaY) < 18) {
    return;
  }

  const int direction = deltaY < 0 ? 1 : -1;
  if (state_.screen == ScreenId::Settings) {
    // Dragging moves the focus through the section's options (the playlist list can be long).
    const std::vector<int> options = settingsSectionOptions(state_.settingsSection);
    auto position = std::find(options.begin(), options.end(), state_.selectedSettingsOption);
    if (!state_.settingsInSections && position != options.end()) {
      const int index = std::clamp(static_cast<int>(position - options.begin()) + direction, 0, static_cast<int>(options.size()) - 1);
      state_.selectedSettingsOption = options[static_cast<std::size_t>(index)];
    }
    touchLastY_ = y;
    return;
  }

  if (state_.screen == ScreenId::Parental) {
    const std::vector<StreamType> streamTypes{
      StreamType::Live,
      StreamType::Movies,
      StreamType::Series,
      StreamType::Radio
    };
    const int typeIndex = std::clamp(state_.selectedParentalType, 0, 3);
    const int count = static_cast<int>(parentalCategoriesForType(
      streamTypes[static_cast<std::size_t>(typeIndex)]
    ).size());
    state_.selectedParentalCategory = std::clamp(
      state_.selectedParentalCategory + direction,
      0,
      std::max(0, count - 1)
    );
    touchLastY_ = y;
  }
  (void)x;
}

void App::handlePlayerTouchTap(int x, int y) {
  const long long now = nowMs();
  state_.playerOverlayUntilMs = now + 5000;
  state_.lastPlaybackInputMs = now;
  if (platformIsDockedMode() && state_.config.dockedSleepTimerMinutes > 0) {
    state_.playbackStartedAtMs = now;
  }

  if (!playerTouchOverlayWasVisible_) {
    return;
  }
  if (x < 150 && (y < 100 || y >= 550)) {
    handle(Button::Back);
    return;
  }
  if (!player_ || !player_->isOpen()) {
    return;
  }

  const bool vod = state_.hasPlaybackChannel &&
    isVodType(state_.playbackChannel.type) &&
    player_->canSeek();
  if (vod && y >= 670 && x >= 188 && x <= 1092 && player_->durationMs() > 0) {
    const int64_t target = (static_cast<int64_t>(x - 188) * player_->durationMs()) / (1092 - 188);
    if (player_->seekToMs(target)) {
      state_.message = tr("Playback position changed");
    }
    return;
  }

  if (y >= 540) {
    if (vod && x >= 260 && x < 430) {
      handle(Button::ShoulderLeft);
    } else if (vod && x >= 430 && x < 560) {
      handle(Button::Left);
    } else if (x >= 560 && x < 720) {
      handle(Button::Select);
    } else if (vod && x >= 720 && x < 850) {
      handle(Button::Right);
    } else if (vod && x >= 850 && x < 1020) {
      handle(Button::ShoulderRight);
    } else if (!vod) {
      handle(Button::Select);
    }
    return;
  }

  if (x >= 440 && x <= 840 && y >= 180 && y <= 540) {
    handle(Button::Select);
  }
}

void App::handlePlayerTouchDrag(int x, int y) {
  if (!playerTouchOverlayWasVisible_ || touchStartY_ < 650 || !player_ ||
      !player_->isOpen() || !player_->canSeek() || player_->durationMs() <= 0) {
    return;
  }
  const long long now = nowMs();
  if (playerTouchLastSeekMs_ > 0 && now - playerTouchLastSeekMs_ < 120) {
    return;
  }
  const int clampedX = std::clamp(x, 188, 1092);
  const int64_t target =
    (static_cast<int64_t>(clampedX - 188) * player_->durationMs()) / (1092 - 188);
  if (player_->seekToMs(target)) {
    playerTouchLastSeekMs_ = now;
  }
  state_.playerOverlayUntilMs = now + 5000;
  touchLastY_ = y;
}

void App::handle(Button button) {
  if (button == Button::Quit) {
    setMediaPlaybackActive(false);

    if (player_) {
      logLine("[KBORE][PLAYBACK][LIFECYCLE] closing player on Quit");
      player_->close();
      player_.reset();
      gfx_.resumeAfterNativeVideo();
    }

    state_.running = false;
    return;
  }

  switch (state_.screen) {
    case ScreenId::Dashboard: handleDashboard(button); break;
    case ScreenId::AddPlaylist: openSettingsScreen(kSectionPlaylists, true); break;
    case ScreenId::Parental: handleParental(button); break;
    case ScreenId::Player: {
      const long long now = nowMs();
      const bool isOpen = player_ && player_->isOpen();
      const bool isPaused = player_ && player_->isPaused();
      const bool overlayWasVisible =
        !state_.playerFrameSeen ||
        now < state_.playerOverlayUntilMs ||
        isPaused ||
        !isOpen;

      if (button == Button::Back) {
        setMediaPlaybackActive(false);
        cancelStreamProbe();  // B while connecting cancels the connection check.

        if (player_) {
          logLine("[KBORE][PLAYBACK][LIFECYCLE] closing player on Back");
          player_->close();
          player_.reset();
        }

        gfx_.resumeAfterNativeVideo();

        state_.screen = ScreenId::Dashboard;
        state_.message = tr("Playback stopped");
        state_.playerStarted = false;
        state_.playerFrameSeen = false;
        state_.playerLoading = false;
        state_.playerLoadFailed = false;
        state_.playerErrorMessage.clear();
        state_.hasPlaybackChannel = false;
        resetPlaybackSleepTimers();
        break;
      }

      if (button != Button::None) {
        state_.playerOverlayUntilMs = now + 5000;
        state_.lastPlaybackInputMs = now;
        if (platformIsDockedMode() && state_.config.dockedSleepTimerMinutes > 0) {
          state_.playbackStartedAtMs = now;
          state_.message = tr("Sleep timer reset");
        }
      }

      // Playback commands are intentional only while the overlay is visible.
      // The first button press wakes the overlay; B remains the immediate exit.
      if (!overlayWasVisible) {
        break;
      }

      const bool isVod =
        state_.hasPlaybackChannel &&
        isVodType(state_.playbackChannel.type) &&
        player_ &&
        player_->canSeek();

      if (button == Button::Select) {
        if (player_) {
          player_->togglePause();
          state_.message = player_->isPaused() ? tr("Playback paused") : tr("Playback resumed");
        }
      } else if (isVod && button == Button::ShoulderLeft) {
        if (player_->seekByMs(-30000)) {
          state_.message = tr("Rewind 30 seconds");
        }
      } else if (isVod && button == Button::ShoulderRight) {
        if (player_->seekByMs(30000)) {
          state_.message = tr("Forward 30 seconds");
        }
      } else if (isVod && button == Button::Left) {
        if (player_->seekByMs(-10000)) {
          state_.message = tr("Rewind 10 seconds");
        }
      } else if (isVod && button == Button::Right) {
        if (player_->seekByMs(10000)) {
          state_.message = tr("Forward 10 seconds");
        }
      }
      break;
    }
    case ScreenId::Settings: {
      // Two columns: the section list, then the options of the selected section.
      const auto &sections = settingsSections();
      const int sectionCount = static_cast<int>(sections.size());
      state_.settingsSection = std::clamp(state_.settingsSection, 0, sectionCount - 1);
      const std::vector<int> options = settingsSectionOptions(state_.settingsSection);

      if (state_.settingsInSections) {
        if (button == Button::Back) {
          state_.screen = ScreenId::Dashboard;
        } else if (button == Button::Up) {
          state_.settingsSection = std::max(0, state_.settingsSection - 1);
        } else if (button == Button::Down) {
          state_.settingsSection = std::min(sectionCount - 1, state_.settingsSection + 1);
        } else if ((button == Button::Right || button == Button::Select) && !options.empty()) {
          state_.settingsInSections = false;
          state_.selectedSettingsOption = options.front();
        }
        break;
      }

      auto position = std::find(options.begin(), options.end(), state_.selectedSettingsOption);
      if (position == options.end()) {
        if (options.empty()) {
          state_.settingsInSections = true;
          break;
        }
        state_.selectedSettingsOption = options.front();
        position = options.begin();
      }

      if (button == Button::Back) {
        state_.settingsInSections = true;
        break;
      }
      if (button == Button::Up) {
        if (position != options.begin()) state_.selectedSettingsOption = *(position - 1);
        break;
      }
      if (button == Button::Down) {
        if (position + 1 != options.end()) state_.selectedSettingsOption = *(position + 1);
        break;
      }
      // Rows activated with A have no value to change: LEFT returns to the sections.
      if (settingsOptionActs(state_.selectedSettingsOption) && button == Button::Left) {
        state_.settingsInSections = true;
        break;
      }

      if (state_.selectedSettingsOption >= kOptionPlaylistBase) {
        const int index = state_.selectedSettingsOption - kOptionPlaylistBase;
        if (button == Button::Select) {
          state_.pendingDeletePlaylist = -1;
          activatePlaylist(index);
        } else if (button == Button::Favorite) {
          // Deleting needs a second X within a few seconds.
          const long long now = nowMs();
          if (state_.pendingDeletePlaylist == index && now - state_.pendingDeleteAtMs <= kDeleteConfirmMs) {
            state_.pendingDeletePlaylist = -1;
            deletePlaylist(index);
            const int remaining = static_cast<int>(state_.config.playlists.size());
            state_.selectedSettingsOption = remaining > 0
              ? kOptionPlaylistBase + std::min(index, remaining - 1)
              : kOptionAddM3u;
          } else if (index >= 0 && index < static_cast<int>(state_.config.playlists.size())) {
            state_.pendingDeletePlaylist = index;
            state_.pendingDeleteAtMs = now;
            state_.message = controlText(tr("Press X again to delete "), 'X') + state_.config.playlists[static_cast<std::size_t>(index)].name;
          }
        }
        break;
      }
      if (state_.selectedSettingsOption == kOptionAddM3u || state_.selectedSettingsOption == kOptionAddXtream) {
        if (button == Button::Select) {
          if (state_.selectedSettingsOption == kOptionAddM3u) {
            addM3uPlaylist();
          } else {
            addXtreamPlaylist();
          }
        }
        break;
      }

      if (button == Button::Select && state_.selectedSettingsOption != 5) {
        break;
      }

      if (button == Button::Left || button == Button::Right ||
          button == Button::ShoulderLeft || button == Button::ShoulderRight ||
          button == Button::FavoriteToggle || button == Button::Select) {
        const int direction = (button == Button::Left || button == Button::ShoulderLeft) ? -1 : 1;

        if (state_.selectedSettingsOption == 0) {
          const PlaylistConfig *active = activePlaylist();
          if (!active) {
            state_.message = tr("No active playlist");
            break;
          }

          for (PlaylistConfig &playlist : state_.config.playlists) {
            if (playlist.id != active->id) {
              continue;
            }

            if (button == Button::FavoriteToggle) {
              playlist.epgOffsetMinutes = 0;
            } else {
              const int step = (button == Button::ShoulderLeft || button == Button::ShoulderRight) ? 60 : 30;
              playlist.epgOffsetMinutes += direction * step;
              playlist.epgOffsetMinutes = std::max(-12 * 60, std::min(12 * 60, playlist.epgOffsetMinutes));
            }

            saveConfig(state_.config);
            setRuntimeEpgOffsetMinutes(playlist.epgOffsetMinutes);
            state_.epgByChannel.clear();
            state_.currentEpgAvailable = false;
            state_.message = tr("EPG offset: ") + formatEpgOffsetMinutes(playlist.epgOffsetMinutes);
            loadVisibleEpgForChannelList();
            loadSelectedEpg(false, false);
            break;
          }
        } else if (state_.selectedSettingsOption == 1) {
          state_.config.playbackSleepBehavior = button == Button::FavoriteToggle
            ? PlaybackSleepBehavior::DockedOnly
            : nextPlaybackSleepBehavior(state_.config.playbackSleepBehavior, direction);
          saveConfig(state_.config);
          state_.message = tr("Playback sleep: ") + playbackSleepBehaviorLabel(state_.config.playbackSleepBehavior);
          applyPlaybackSleepPolicy();
        } else if (state_.selectedSettingsOption == 2) {
          state_.config.dockedSleepTimerMinutes = button == Button::FavoriteToggle
            ? 0
            : nextOptionValue(state_.config.dockedSleepTimerMinutes, std::vector<int>{0, 30, 60, 120}, direction);
          saveConfig(state_.config);
          state_.message = tr("Docked sleep timer: ") + formatMinutesOption(state_.config.dockedSleepTimerMinutes);
        } else if (state_.selectedSettingsOption == 3) {
          state_.config.batterySleepTimeoutMinutes = button == Button::FavoriteToggle
            ? 10
            : nextOptionValue(state_.config.batterySleepTimeoutMinutes, std::vector<int>{5, 10, 15, 30}, direction);
          saveConfig(state_.config);
          state_.message = tr("Battery warning estimate: ") + std::to_string(state_.config.batterySleepTimeoutMinutes) + tr(" minutes");
        } else if (state_.selectedSettingsOption == 4) {
          state_.config.sleepWarningSeconds = button == Button::FavoriteToggle
            ? 60
            : nextOptionValue(state_.config.sleepWarningSeconds, std::vector<int>{30, 60, 120}, direction);
          saveConfig(state_.config);
          state_.message = tr("Sleep warning lead: ") + std::to_string(state_.config.sleepWarningSeconds) + tr(" seconds");
        } else if (state_.selectedSettingsOption == 5) {
          if (button == Button::Select) {
            state_.screen = ScreenId::Parental;
            state_.selectedParentalType = 0;
            state_.selectedParentalCategory = 0;
            break;
          }
          state_.message = controlText(tr("Press A to open parental controls"), 'A');
        } else if (state_.selectedSettingsOption == 6) {
          state_.config.manifestRefreshHours = button == Button::FavoriteToggle
            ? 24
            : nextOptionValue(state_.config.manifestRefreshHours, std::vector<int>{0, 6, 12, 24, 48, 72}, direction);
          saveConfig(state_.config);
          state_.message = tr("Manifest refresh: ") + formatHoursOption(state_.config.manifestRefreshHours);
        } else if (state_.selectedSettingsOption == 7) {
          state_.config.epgRefreshHours = button == Button::FavoriteToggle
            ? 12
            : nextOptionValue(state_.config.epgRefreshHours, std::vector<int>{0, 3, 6, 12, 24}, direction);
          saveConfig(state_.config);
          state_.message = tr("EPG refresh: ") + formatHoursOption(state_.config.epgRefreshHours);
        } else if (state_.selectedSettingsOption == 9) {
          state_.config.dynamicStreaming = button == Button::FavoriteToggle ? false : !state_.config.dynamicStreaming;
          saveConfig(state_.config);
          state_.message = std::string(tr("Dynamic streaming: ")) + (state_.config.dynamicStreaming ? tr("On") : tr("Off"));
        } else if (state_.selectedSettingsOption == 10) {
          state_.config.audioDelayMs = button == Button::FavoriteToggle
            ? 0
            : nextOptionValue(state_.config.audioDelayMs,
                std::vector<int>{-140, -120, -100, -80, -60, -40, -20, 0, 20, 40, 60, 80, 100, 120}, direction);
          saveConfig(state_.config);
          state_.message = tr("Audio sync: ") + formatAudioDelay(state_.config.audioDelayMs) +
            tr(" (applies to the next channel opened)");
        } else if (state_.selectedSettingsOption == 8) {
          // Y returns to "follow the console language".
          state_.config.uiLanguage = button == Button::FavoriteToggle
            ? std::string()
            : nextUiLanguage(state_.config.uiLanguage, direction);
          setUiLanguage(state_.config.uiLanguage);
          saveConfig(state_.config);
          state_.message = tr("Language: ") + uiLanguageLabel(uiLanguage());
        }
      }
      break;
    }
    case ScreenId::Playlists:
      openSettingsScreen(kSectionPlaylists, true);
      break;
  }
  normalizeIndexes();
}

void App::handleDashboard(Button button) {
  if (button == Button::Menu) {
    openSettingsScreen(kSectionPlaylists, false);
    return;
  }

  if (selectedTypeIsHome() && handleHome(button)) {
    return;
  }
  if (button == Button::Back && returnToHomeOnBack()) {
    return;
  }
  if (button == Button::Back && state_.hasManifest && state_.focus == FocusColumn::Types) {
    goHome();
    return;
  }

  if (button == Button::Back && !usingNodeTree()) {
    if (state_.focus == FocusColumn::Playlist) {
      state_.focus = FocusColumn::Types;
    } else if (state_.focus == FocusColumn::Channels) {
      state_.focus = FocusColumn::Categories;
    } else if (state_.focus == FocusColumn::Categories) {
      state_.focus = FocusColumn::Types;
    }
    return;
  }


  if (button == Button::Favorite) {
    state_.channelGridView = !state_.channelGridView;
    state_.message = state_.channelGridView
      ? controlText(tr("Grid view enabled (X)"), 'X')
      : controlText(tr("List view enabled (X)"), 'X');
    std::printf("[KBORE][INPUT] X toggled dashboard item view: %s\n", state_.channelGridView ? "grid" : "list");
    normalizeIndexes();
    loadVisibleEpgForChannelList();
    loadSelectedEpg(false, false);
    return;
  }

  if (button == Button::ShoulderLeft || button == Button::ShoulderRight) {
    const int delta = button == Button::ShoulderRight ? 10 : -10;
    int count = 0;
    int *selected = nullptr;

    if (state_.focus == FocusColumn::Types) {
      count = static_cast<int>(visibleTypes().size());
      selected = &state_.selectedType;
    } else if (state_.focus == FocusColumn::Categories) {
      count = usingNodeTree()
        ? static_cast<int>(currentNodeChildren().size())
        : (selectedTypeGroup() ? static_cast<int>(selectedTypeGroup()->categories.size()) : 0);
      selected = &state_.selectedCategory;
    } else if (state_.focus == FocusColumn::Channels) {
      count = usingNodeTree()
        ? static_cast<int>(previewNodeChildren().size())
        : static_cast<int>(state_.loadedChannels.size());
      selected = &state_.selectedChannel;
    }

    if (selected && count > 0) {
      *selected = std::clamp(*selected + delta, 0, count - 1);

      if (state_.focus == FocusColumn::Types) {
        state_.nodePath.clear();
        state_.selectedCategory = 0;
        state_.selectedChannel = 0;
        if (!usingNodeTree()) resetLoadedChannels();
      } else if (state_.focus == FocusColumn::Categories) {
        state_.selectedChannel = 0;
        if (!usingNodeTree()) resetLoadedChannels();
      } else if (state_.focus == FocusColumn::Channels && !usingNodeTree()) {
        maybePreloadNextPage();
      }

      std::printf(
        "[KBORE][INPUT] %s skip 10 focus=%d selected=%d count=%d\n",
        button == Button::ShoulderRight ? "R" : "L",
        static_cast<int>(state_.focus),
        *selected,
        count
      );
      state_.message = std::string(button == Button::ShoulderRight ? tr("Skipped +10") : tr("Skipped -10"));
    }

    normalizeIndexes();
    loadVisibleEpgForChannelList();
    loadSelectedEpg(false, false);
    return;
  }

  if (usingNodeTree()) {
    if (button == Button::Back) {
      if (state_.focus == FocusColumn::Channels) {
        state_.focus = FocusColumn::Categories;
      } else if (state_.focus == FocusColumn::Categories) {
        if (!state_.nodePath.empty()) {
          state_.nodePath.pop_back();
          state_.selectedCategory = 0;
          state_.selectedChannel = 0;
        } else {
          state_.focus = FocusColumn::Types;
        }
      } else if (state_.focus == FocusColumn::Types) {
        state_.focus = FocusColumn::Playlist;
      }
      return;
    }

    if (button == Button::Left) {
      if (state_.focus == FocusColumn::Playlist) {
        const int count = static_cast<int>(state_.config.playlists.size());
        if (count > 1) {
          int activeIndex = 0;

          for (int i = 0; i < count; ++i) {
            if (state_.config.playlists[static_cast<std::size_t>(i)].id == state_.config.activePlaylistId) {
              activeIndex = i;
              break;
            }
          }

          activeIndex = (activeIndex + count - 1) % count;
          activatePlaylist(activeIndex);
        }
        return;
      }

      if (state_.focus == FocusColumn::Channels) {
        if (state_.channelGridView && state_.selectedChannel % 2 == 1) {
          state_.selectedChannel--;
          loadVisibleEpgForChannelList();
          loadSelectedEpg(false, false);
        } else {
          state_.focus = FocusColumn::Categories;
        }
      } else if (state_.focus == FocusColumn::Categories) {
        state_.focus = FocusColumn::Types;
      }
      return;
    }

    if (button == Button::Right) {
      if (state_.focus == FocusColumn::Playlist) {
        const int count = static_cast<int>(state_.config.playlists.size());
        if (count > 1) {
          int activeIndex = 0;

          for (int i = 0; i < count; ++i) {
            if (state_.config.playlists[static_cast<std::size_t>(i)].id == state_.config.activePlaylistId) {
              activeIndex = i;
              break;
            }
          }

          activeIndex = (activeIndex + 1) % count;
          activatePlaylist(activeIndex);
        }
        return;
      }

      if (state_.focus == FocusColumn::Types) {
        state_.focus = FocusColumn::Categories;
      } else if (state_.focus == FocusColumn::Categories) {
        state_.focus = FocusColumn::Channels;
      } else if (state_.focus == FocusColumn::Channels && state_.channelGridView) {
        const int count = static_cast<int>(previewNodeChildren().size());
        if (state_.selectedChannel % 2 == 0 && state_.selectedChannel + 1 < count) {
          state_.selectedChannel++;
          loadVisibleEpgForChannelList();
          loadSelectedEpg(false, false);
        }
      }
      return;
    }

    if (button == Button::Up) {
      if (state_.focus == FocusColumn::Playlist) {
        return;
      }

      if (state_.focus == FocusColumn::Types) {
        if (state_.selectedType <= 0) {
          state_.focus = FocusColumn::Playlist;
        } else {
          state_.selectedType--;
          state_.nodePath.clear();
          state_.selectedCategory = 0;
          state_.selectedChannel = 0;
          loadVisibleEpgForChannelList();
          loadSelectedEpg(false, false);
        }
        return;
      }

      if (state_.focus == FocusColumn::Categories) {
        if (state_.selectedCategory <= 0) {
          state_.focus = FocusColumn::Playlist;
        } else {
          state_.selectedCategory--;
          state_.selectedChannel = 0;
          loadVisibleEpgForChannelList();
          loadSelectedEpg(false, false);
        }
        return;
      }

      if (state_.focus == FocusColumn::Channels) {
        const int step = state_.channelGridView ? 2 : 1;
        if (state_.selectedChannel <= 0) {
          state_.focus = FocusColumn::Categories;
        } else {
          state_.selectedChannel = std::max(0, state_.selectedChannel - step);
          loadVisibleEpgForChannelList();
          loadSelectedEpg(false, false);
        }
        return;
      }
    }

    if (button == Button::Down) {
      if (state_.focus == FocusColumn::Playlist) {
        state_.focus = FocusColumn::Types;
        return;
      }

      if (state_.focus == FocusColumn::Types) {
        state_.selectedType++;
        state_.nodePath.clear();
        state_.selectedCategory = 0;
        state_.selectedChannel = 0;
      } else if (state_.focus == FocusColumn::Categories) {
        state_.selectedCategory++;
        state_.selectedChannel = 0;
      } else if (state_.focus == FocusColumn::Channels) {
        state_.selectedChannel += state_.channelGridView ? 2 : 1;
      }

      normalizeIndexes();
      loadVisibleEpgForChannelList();
      loadSelectedEpg(false, false);
      return;
    }

    if (button == Button::FavoriteToggle) {
      const MediaNode *node = state_.focus == FocusColumn::Channels
        ? selectedPreviewNode()
        : selectedCurrentNode();

      if (!node || !canFavoriteNode(*node)) {
        state_.message = tr("Only playable items and series can be favorited");
        return;
      }

      toggleFavorite(favoriteChannelForNode(*node));
      normalizeIndexes();
      loadVisibleEpgForChannelList();
      loadSelectedEpg(false, false);
      return;
    }

    if (button == Button::Select) {
      if (state_.focus == FocusColumn::Playlist) {
        openSettingsScreen(kSectionPlaylists, true);
        return;
      }

      if (state_.focus == FocusColumn::Types && selectedTypeIsSearch()) {
        promptSearch();
        return;
      }

      if (state_.focus == FocusColumn::Types) {
        state_.nodePath.clear();
        state_.selectedCategory = 0;
        state_.selectedChannel = 0;
        state_.focus = FocusColumn::Categories;
        loadVisibleEpgForChannelList();
        loadSelectedEpg(false, false);
        return;
      }

      if (state_.focus == FocusColumn::Categories) {
        MediaNode *node = selectedCurrentNode();

        if (!node) {
          if (selectedTypeIsSearch()) promptSearch();
          return;
        }

        const std::string nodeKey = parentalKeyForNode(*node);
        const std::string nodeTitle = node->title.empty() ? node->name : node->title;
        if (!requestParentalUnlock(nodeKey, nodeTitle)) {
          return;
        }

        if (nodeCanHaveChildren(*node)) {
          if (!ensureNodeChildrenLoaded(*node)) {
            return;
          }

          // Search and Favorites groups mix items with series folders: always show them as a list.
          const bool virtualGroup = state_.nodePath.empty() && (selectedTypeIsSearch() || selectedTypeIsFavorites());
          if (nodeChildrenAreItems(*node) || virtualGroup) {
            state_.focus = FocusColumn::Channels;
            state_.selectedChannel = 0;
            normalizeIndexes();
            loadVisibleEpgForChannelList();
            loadSelectedEpg(false, false);
            return;
          }

          enterNode(*node, state_.selectedCategory);
          loadVisibleEpgForChannelList();
          loadSelectedEpg(false, false);
          return;
        }

        if (node->playable || !node->url.empty()) {
          playNode(*node);
          return;
        }

        state_.message = tr("Empty folder");
        return;
      }

      if (state_.focus == FocusColumn::Channels) {
        MediaNode *preview = selectedPreviewNode();

        if (!preview) {
          // When the item list is focused but still empty, pressing A loads it
          // from the parent/category currently in focus instead of doing
          // nothing. This preserves the dynamic tree behavior for empty lists.
          MediaNode *node = selectedCurrentNode();
          if (node && nodeCanHaveChildren(*node)) {
            if (!ensureNodeChildrenLoaded(*node)) {
              return;
            }
            state_.selectedChannel = 0;
            state_.focus = FocusColumn::Channels;
            normalizeIndexes();
            loadVisibleEpgForChannelList();
            loadSelectedEpg(false, false);
            return;
          }
          return;
        }

        const std::string previewKey = parentalKeyForNode(*preview);
        const std::string previewTitle = preview->title.empty() ? preview->name : preview->title;
        if (!requestParentalUnlock(previewKey, previewTitle)) {
          return;
        }

        if (nodeCanHaveChildren(*preview)) {
          if (!ensureNodeChildrenLoaded(*preview)) {
            return;
          }

          const bool previewContainsItems = nodeChildrenAreItems(*preview) || preview->children.empty();

          // Preview nodes are children of the currently selected category.
          state_.nodePath.push_back(state_.selectedCategory);
          state_.nodePath.push_back(state_.selectedChannel);
          state_.selectedCategory = 0;
          state_.selectedChannel = 0;
          state_.focus = previewContainsItems ? FocusColumn::Channels : FocusColumn::Categories;
          normalizeIndexes();
          loadVisibleEpgForChannelList();
          loadSelectedEpg(false, false);
          return;
        }

        if (preview->playable || !preview->url.empty()) {
          playNode(*preview);
          return;
        }

        state_.message = tr("Empty folder");
        return;
      }
    }
  }

  if (button == Button::Left) {
    if (state_.focus == FocusColumn::Playlist) {
      const int count = static_cast<int>(state_.config.playlists.size());
      if (count > 1) {
        int activeIndex = 0;

        for (int i = 0; i < count; ++i) {
          if (state_.config.playlists[static_cast<std::size_t>(i)].id == state_.config.activePlaylistId) {
            activeIndex = i;
            break;
          }
        }

        activeIndex = (activeIndex + count - 1) % count;
        activatePlaylist(activeIndex);
      }
      return;
    }

    if (state_.focus == FocusColumn::Channels) {
      if (state_.channelGridView && state_.selectedChannel % 2 == 1) {
        state_.selectedChannel--;
        loadVisibleEpgForChannelList();
        loadSelectedEpg(false, false);
      } else {
        state_.focus = FocusColumn::Categories;
      }
    } else if (state_.focus == FocusColumn::Categories) {
      state_.focus = FocusColumn::Types;
    }
    return;
  }

  if (button == Button::Right) {
    if (state_.focus == FocusColumn::Playlist) {
      const int count = static_cast<int>(state_.config.playlists.size());
      if (count > 1) {
        int activeIndex = 0;

        for (int i = 0; i < count; ++i) {
          if (state_.config.playlists[static_cast<std::size_t>(i)].id == state_.config.activePlaylistId) {
            activeIndex = i;
            break;
          }
        }

        activeIndex = (activeIndex + 1) % count;
        activatePlaylist(activeIndex);
      }
      return;
    }

    if (state_.focus == FocusColumn::Types) {
      state_.focus = FocusColumn::Categories;
    } else if (state_.focus == FocusColumn::Categories) {
      state_.focus = FocusColumn::Channels;
    } else if (state_.focus == FocusColumn::Channels && state_.channelGridView) {
      const int count = static_cast<int>(state_.loadedChannels.size());
      if (state_.selectedChannel % 2 == 0 && state_.selectedChannel + 1 < count) {
        state_.selectedChannel++;
        maybePreloadNextPage();
        loadVisibleEpgForChannelList();
        loadSelectedEpg(false, false);
      }
    }
    return;
  }

  if (button == Button::Up) {
    if (state_.focus == FocusColumn::Playlist) {
      return;
    }

    if (state_.focus == FocusColumn::Types) {
      if (state_.selectedType <= 0) {
        state_.focus = FocusColumn::Playlist;
      } else {
        state_.selectedType--;
        resetLoadedChannels();
      }
      return;
    }

    if (state_.focus == FocusColumn::Categories) {
      if (state_.selectedCategory <= 0) {
        state_.focus = FocusColumn::Playlist;
      } else {
        state_.selectedCategory--;
        resetLoadedChannels();
      }
      return;
    }

    if (state_.focus == FocusColumn::Channels) {
      const int step = state_.channelGridView ? 2 : 1;
      if (state_.selectedChannel <= 0) {
        state_.focus = FocusColumn::Playlist;
      } else {
        state_.selectedChannel = std::max(0, state_.selectedChannel - step);
        loadVisibleEpgForChannelList();
        loadSelectedEpg(false, false);
      }
      return;
    }
  }

  if (button == Button::Down) {
    if (state_.focus == FocusColumn::Playlist) {
      state_.focus = FocusColumn::Types;
      return;
    }

    if (state_.focus == FocusColumn::Types) {
      state_.selectedType++;
      resetLoadedChannels();
    } else if (state_.focus == FocusColumn::Categories) {
      state_.selectedCategory++;
      resetLoadedChannels();
    } else {
      state_.selectedChannel += state_.channelGridView ? 2 : 1;
      normalizeIndexes();
      maybePreloadNextPage();
      loadVisibleEpgForChannelList();
      loadSelectedEpg(false, false);
    }
    return;
  }

  if (button == Button::FavoriteToggle) {
    const Channel *channel = selectedChannelPtr();
    if (!channel) {
      state_.message = tr("Only playable items can be favorited");
      return;
    }
    toggleFavorite(*channel);
    normalizeIndexes();
    loadVisibleEpgForChannelList();
    loadSelectedEpg(false, false);
    return;
  }

  if (button == Button::Select) {
    if (state_.focus == FocusColumn::Playlist) {
      openSettingsScreen(kSectionPlaylists, true);
      return;
    }

    if (state_.focus == FocusColumn::Types) {
      state_.focus = FocusColumn::Categories;
      return;
    }

    if (state_.focus == FocusColumn::Categories) {
      const Category *category = selectedCategoryPtr();
      if (category && !requestParentalUnlock(parentalKeyForCategory(*category), category->name)) {
        return;
      }
      loadCategory(false);
      state_.focus = FocusColumn::Channels;
      loadVisibleEpgForChannelList();
      loadSelectedEpg(false, false);
      return;
    }

    if (state_.loadedChannels.empty()) {
      loadCategory(false);
      return;
    }

    playSelectedChannel();
  }
}

void App::handleParental(Button button) {
  const std::vector<StreamType> streamTypes{
    StreamType::Live,
    StreamType::Movies,
    StreamType::Series,
    StreamType::Radio
  };

  if (button == Button::Back) {
    state_.screen = ScreenId::Settings;
    state_.settingsSection = kSectionParental;
    state_.settingsInSections = false;
    state_.selectedSettingsOption = 5;
    return;
  }

  if (button == Button::FavoriteToggle) {
    changeParentalPin();
    return;
  }

  if (button == Button::Left || button == Button::Right ||
      button == Button::ShoulderLeft || button == Button::ShoulderRight) {
    const int direction = (button == Button::Left || button == Button::ShoulderLeft) ? -1 : 1;
    state_.selectedParentalType =
      (state_.selectedParentalType + direction + static_cast<int>(streamTypes.size())) %
      static_cast<int>(streamTypes.size());
    state_.selectedParentalCategory = 0;
    return;
  }

  const StreamType activeType = streamTypes[static_cast<std::size_t>(
    std::clamp(state_.selectedParentalType, 0, static_cast<int>(streamTypes.size()) - 1)
  )];
  const std::vector<Category> categories = parentalCategoriesForType(activeType);

  if (button == Button::Up) {
    state_.selectedParentalCategory = std::max(0, state_.selectedParentalCategory - 1);
    return;
  }

  if (button == Button::Down) {
    state_.selectedParentalCategory = std::min(
      std::max(0, static_cast<int>(categories.size()) - 1),
      state_.selectedParentalCategory + 1
    );
    return;
  }

  if (button != Button::Select) {
    return;
  }

  if (categories.empty()) {
    state_.message = tr("No categories in this stream type");
    return;
  }

  const int index = std::clamp(
    state_.selectedParentalCategory,
    0,
    std::max(0, static_cast<int>(categories.size()) - 1)
  );
  const Category &category = categories[static_cast<std::size_t>(index)];

  if (!verifyParentalPin(tr("Parental PIN for ") + Graphics::fitText(category.name, 24), 3)) {
    return;
  }

  const std::string key = parentalKeyForCategory(category);
  const ParentalRule current = parentalRuleForKey(key);
  ParentalRule next = ParentalRule::Hidden;
  if (current == ParentalRule::Hidden) {
    next = ParentalRule::Locked;
  } else if (current == ParentalRule::Locked) {
    next = ParentalRule::None;
  }

  if (next == ParentalRule::None) {
    state_.config.parentalRules.erase(key);
  } else {
    state_.config.parentalRules[key] = next;
  }

  saveConfig(state_.config);
  state_.parentalUnlocked = false;
  state_.parentalDeniedKey.clear();
  resetLoadedChannels();
  normalizeIndexes();
  state_.message = category.name + ": " + parentalRuleLabel(next);
}


const PlaylistConfig *App::activePlaylist() const {
  return state_.config.activePlaylist();
}

std::string App::activePlaylistName() const {
  const PlaylistConfig *playlist = activePlaylist();

  if (!playlist) {
    return tr("ADD LIST");
  }

  if (!playlist->name.empty()) {
    return playlist->name;
  }

  return playlist->provider == Provider::Xtream ? "Xtream" : "M3U";
}

bool App::loadCachedPlaylist(const PlaylistConfig &playlist) {
  Manifest cached;

  if (!loadManifestForPlaylist(cached, playlist.id) || (cached.nodes.empty() && cached.types.empty())) {
    return false;
  }

  cached.id = playlist.id;
  cached.name = playlist.name.empty() ? cached.name : playlist.name;
  cached.provider = playlist.provider;
  if (cached.source.empty()) {
    cached.source = playlist.sourceUrl();
  }

  state_.manifest = cached;
  state_.hasManifest = true;
  state_.screen = ScreenId::Dashboard;
  state_.focus = FocusColumn::Types;
  state_.selectedType = 0;
  state_.selectedCategory = 0;
  state_.selectedChannel = 0;
  state_.nodePath.clear();
  loadFavoritesForActivePlaylist();
  clearSearch();
  resetLoadedChannels();
  selectStartSection();
  normalizeIndexes();

  state_.message =
    tr("Loaded cached manifest: ") +
    std::to_string(state_.manifest.totalChannels > 0 ? state_.manifest.totalChannels : state_.manifest.totalItems) +
    tr(" items");

  return true;
}

void App::activatePlaylist(int index) {
  if (index < 0 || index >= static_cast<int>(state_.config.playlists.size())) {
    return;
  }

  PlaylistConfig playlist = state_.config.playlists[static_cast<std::size_t>(index)];
  state_.config.activePlaylistId = playlist.id;
  setRuntimeEpgOffsetMinutes(playlist.epgOffsetMinutes);
  state_.epgByChannel.clear();
  saveConfig(state_.config);

  /*
    Manifest loading can be heavy for dynamic node manifests (tens of MB).
    Always load it through the background worker, even when it is already
    cached locally, so the UI keeps rendering the Loading spinner.
  */
  startPlaylistLoad(playlist, false);
}

void App::importPlaylist(const PlaylistConfig &playlist) {
  startPlaylistLoad(playlist, false);
}

bool App::playlistLoadActive() const {
  std::lock_guard<std::mutex> lock(playlistLoadMutex_);
  return playlistLoadActive_;
}

void App::startPlaylistLoad(const PlaylistConfig &playlist, bool forceRefresh) {
  updatePlaylistLoad();
  setRuntimeEpgOffsetMinutes(playlist.epgOffsetMinutes);

  {
    std::lock_guard<std::mutex> lock(playlistLoadMutex_);

    if (playlistLoadActive_) {
      state_.message = tr("Playlist is already loading. Please wait.");
      return;
    }
  }

  if (playlistLoadThread_.joinable()) {
    playlistLoadThread_.join();
  }

  state_.loading = true;
  state_.loadingMessage = tr("Loading playlist...");
  state_.message = tr("Loading ") + playlist.name + "...";

  {
    std::lock_guard<std::mutex> lock(playlistLoadMutex_);
    playlistLoadActive_ = true;
    playlistLoadDone_ = false;
    playlistLoadSuccess_ = false;
    playlistLoadForceRefresh_ = forceRefresh;
    playlistLoadPlaylist_ = playlist;
    playlistLoadManifest_ = Manifest{};
    playlistLoadMessage_ = tr("Loading playlist...");
    playlistLoadError_.clear();
  }

  Config config = state_.config;

  playlistLoadThread_ = std::thread([this, playlist, config, forceRefresh]() {
    auto setStatus = [this](const std::string &message) {
      std::lock_guard<std::mutex> lock(playlistLoadMutex_);
      playlistLoadMessage_ = message;
    };

    try {
      // Publishes the result, with the Home's recent rows read here to keep the SD card off the UI thread.
      auto finish = [&](Manifest loaded) {
        std::vector<MediaNode> recentMovies;
        std::vector<MediaNode> recentSeries;
        if (loaded.provider == Provider::Xtream) {
          try {
            const XtreamDirectClient client(loaded.source);
            recentMovies = client.recentlyAdded("movies");
            recentSeries = client.recentlyAdded("series");
          } catch (const std::exception &ex) {
            std::printf("[KBORE][HOME] recent titles not read: %s\n", ex.what());
          }
        }
        std::lock_guard<std::mutex> lock(playlistLoadMutex_);
        playlistLoadManifest_ = std::move(loaded);
        playlistLoadRecentMovies_ = std::move(recentMovies);
        playlistLoadRecentSeries_ = std::move(recentSeries);
        playlistLoadSuccess_ = true;
        playlistLoadDone_ = true;
        playlistLoadMessage_ = tr("Preparing interface...");
      };
      auto finishFromCache = [&]() {
        Manifest manifest;
        if (!loadManifestForPlaylist(manifest, playlist.id) || manifest.id != playlist.id ||
            (manifest.nodes.empty() && manifest.types.empty())) {
          return false;
        }
        manifest.id = playlist.id;
        manifest.name = playlist.name.empty() ? manifest.name : playlist.name;
        manifest.source = playlist.sourceUrl().empty() ? manifest.source : playlist.sourceUrl();
        manifest.provider = playlist.provider;
        finish(std::move(manifest));
        return true;
      };

      const bool cacheIsFresh = playlistManifestCacheFresh(playlist.id, config.manifestRefreshHours);
      // Catalogs stored by older versions have no list of recent titles: download them once more.
      bool upgradeCatalog = false;
      if (!forceRefresh && cacheIsFresh && playlist.provider == Provider::Xtream) {
        try {
          upgradeCatalog = !XtreamDirectClient(playlist.sourceUrl()).hasRecentLists();
        } catch (const std::exception &) {
          // Incomplete account data: keep using what is cached.
        }
      }
      if (!forceRefresh && cacheIsFresh && !upgradeCatalog) {
        setStatus(tr("Loading cached manifest..."));

        if (finishFromCache()) {
          return;
        }
      } else if (!forceRefresh) {
        setStatus(tr("Refreshing stale manifest cache..."));
      }

      const std::string sourceUrl = playlist.sourceUrl();

      if (config.parserApiBaseUrl.empty()) {
        throw std::runtime_error(tr("Internal parser API base URL is empty"));
      }

      if (sourceUrl.empty()) {
        throw std::runtime_error(tr("Playlist URL/source is empty"));
      }

      setStatus(tr("Downloading manifest..."));

      ParserApiClient api(config, setStatus);
      ManifestLoadResult loadResult;

      if (playlist.provider == Provider::Xtream) {
        try {
          loadResult = api.loadXtreamManifestWithCacheText(sourceUrl);
        } catch (const std::exception &ex) {
          if (!upgradeCatalog) throw;
          logLinef("[KBORE][XTREAM] catalog upgrade failed, using the stored list: %s", ex.what());
          XtreamDirectClient(sourceUrl).markRecentLists();
          if (finishFromCache()) return;
          throw;
        }
      } else {
        loadResult = api.loadM3uManifestWithCacheText(sourceUrl);
      }

      setStatus(tr("Preparing manifest..."));

      Manifest imported = std::move(loadResult.manifest);
      imported.id = playlist.id;
      imported.name = playlist.name.empty() ? imported.name : playlist.name;
      imported.source = sourceUrl;
      imported.provider = playlist.provider;

      if (imported.nodes.empty() && imported.types.empty()) {
        throw std::runtime_error(tr("Parser returned an empty manifest"));
      }

      setStatus(tr("Saving manifest..."));
      saveManifestForPlaylist(imported, playlist.id);

      setStatus(tr("Preparing interface..."));
      finish(std::move(imported));
    } catch (const std::exception &ex) {
      std::lock_guard<std::mutex> lock(playlistLoadMutex_);
      playlistLoadSuccess_ = false;
      playlistLoadDone_ = true;
      playlistLoadError_ = ex.what();
      playlistLoadMessage_ = tr("Failed");
    }
  });
}

void App::updatePlaylistLoad() {
  PlaylistConfig playlist;
  Manifest manifest;
  std::vector<MediaNode> recentMovies;
  std::vector<MediaNode> recentSeries;
  std::string message;
  std::string error;
  bool active = false;
  bool done = false;
  bool success = false;

  {
    std::lock_guard<std::mutex> lock(playlistLoadMutex_);
    active = playlistLoadActive_;

    if (!active) {
      return;
    }

    done = playlistLoadDone_;
    success = playlistLoadSuccess_;
    playlist = playlistLoadPlaylist_;
    message = playlistLoadMessage_;
    error = playlistLoadError_;

    if (done && success) {
      /*
        The dynamic nodes manifest can be very large. Do not copy it from
        the worker result into the UI thread local variable; copying the
        whole tree here freezes the UI right after cache saving completes.
        Move it once, then reset the worker state below.
      */
      manifest = std::move(playlistLoadManifest_);
      recentMovies = std::move(playlistLoadRecentMovies_);
      recentSeries = std::move(playlistLoadRecentSeries_);
    }
  }

  if (!done) {
    state_.loading = true;
    state_.loadingMessage = message.empty() ? tr("Loading playlist...") : message;
    state_.message = state_.loadingMessage;
    return;
  }

  if (playlistLoadThread_.joinable()) {
    playlistLoadThread_.join();
  }

  {
    std::lock_guard<std::mutex> lock(playlistLoadMutex_);
    playlistLoadActive_ = false;
    playlistLoadDone_ = false;
    playlistLoadSuccess_ = false;
    playlistLoadManifest_ = Manifest{};
    playlistLoadMessage_.clear();
    playlistLoadError_.clear();
  }

  state_.loading = false;
  state_.loadingMessage.clear();


  if (!success) {
    state_.hasManifest = false;
    resetLoadedChannels();
    openSettingsScreen(kSectionPlaylists, true);
    state_.message = tr("Failed to load stream data. Check the playlist info and add it again.");

    if (!error.empty()) {
      std::printf("[KBORE] playlist load failed: %s\n", error.c_str());
    }

    return;
  }

  state_.manifest = std::move(manifest);
  state_.recentMovies = std::move(recentMovies);
  state_.recentSeries = std::move(recentSeries);
  nodeChildrenEmpty_.clear();
  nodeChildrenLoaded_.clear();  // The new tree has no folder items yet.
  state_.hasManifest = true;
  state_.screen = ScreenId::Dashboard;
  state_.focus = FocusColumn::Types;
  state_.selectedType = 0;
  state_.selectedCategory = 0;
  state_.selectedChannel = 0;
  state_.nodePath.clear();

  loadFavoritesForActivePlaylist();
  clearSearch();
  resetLoadedChannels();
  selectStartSection();
  normalizeIndexes();

  // Keep the active manifest path compatible without forcing re-downloads.
  // The per-playlist cache is the source of truth for large dynamic manifests.
  // Avoid doing another large write here.
  state_.message =
    tr("Loaded ") +
    playlist.name +
    ": " +
    std::to_string(state_.manifest.totalChannels > 0 ? state_.manifest.totalChannels : state_.manifest.totalItems) +
    tr(" items");
}

void App::updateCacheSave() {
  bool active = false;
  bool done = false;
  bool success = false;
  std::string playlistId;
  std::string error;
  std::size_t written = 0;
  std::size_t total = 0;

  {
    std::lock_guard<std::mutex> lock(cacheSaveMutex_);
    active = cacheSaveActive_;

    if (!active) {
      return;
    }

    done = cacheSaveDone_;
    success = cacheSaveSuccess_;
    playlistId = cacheSavePlaylistId_;
    error = cacheSaveError_;
    written = cacheSaveWritten_;
    total = cacheSaveTotal_;
  }

  if (!done) {
    /*
      Keep this non-invasive. The cache save happens after the playlist is
      already usable, so do not show a blocking overlay. Leave breadcrumbs in
      the status message only when the app is otherwise idle.
    */
    if (!state_.loading && state_.screen == ScreenId::Dashboard && total > 0) {
      std::ostringstream message;
      message << tr("Saving playlist cache... ") << (written / 1024) << " / " << (total / 1024) << " KB";
      state_.message = message.str();
    }

    return;
  }

  if (cacheSaveThread_.joinable()) {
    cacheSaveThread_.join();
  }

  {
    std::lock_guard<std::mutex> lock(cacheSaveMutex_);
    cacheSaveActive_ = false;
    cacheSaveDone_ = false;
    cacheSaveSuccess_ = false;
    cacheSavePlaylistId_.clear();
    cacheSaveError_.clear();
    cacheSaveWritten_ = 0;
    cacheSaveTotal_ = 0;
  }

  if (!state_.loading && state_.screen == ScreenId::Dashboard) {
    state_.message = success
      ? tr("Playlist cache saved")
      : tr("Playlist cache save failed");
  }

  if (!success && !error.empty()) {
    std::printf("[KBORE][CACHE] cache save failed for %s: %s\n", playlistId.c_str(), error.c_str());
  }
}

bool App::cacheSaveActive() const {
  std::lock_guard<std::mutex> lock(cacheSaveMutex_);
  return cacheSaveActive_;
}




void App::addM3uPlaylist() {
  std::string name = trimText(requestTextInput(tr("Playlist name"), "M3U", 80));

  if (name.empty()) {
    state_.message = tr("Playlist name is required");
    return;
  }

  std::string url = trimText(requestTextInput(tr("M3U URL"), "", 900));

  if (url.empty()) {
    state_.message = tr("M3U URL is required");
    return;
  }

  std::string epgUrl = trimText(requestTextInput(tr("Optional EPG URL"), "", 900));

  PlaylistConfig playlist;
  playlist.id = safePlaylistId(name, Provider::M3u);
  playlist.name = name;
  playlist.provider = Provider::M3u;
  playlist.m3uUrl = url;
  playlist.epgUrl = epgUrl;

  state_.config.playlists.push_back(playlist);
  state_.config.activePlaylistId = playlist.id;
  state_.config.defaultPlaylistUrl = playlist.m3uUrl;

  if (!saveConfig(state_.config)) {
    state_.message = tr("Could not save config.json");
    return;
  }

  importPlaylist(playlist);
}

void App::addXtreamPlaylist() {
  std::string name = trimText(requestTextInput(tr("Playlist name"), "Xtream", 80));

  if (name.empty()) {
    state_.message = tr("Playlist name is required");
    return;
  }

  std::string server = trimTrailingSlashLocal(trimText(requestTextInput(tr("Xtream server URL"), "http://", 500)));

  if (server.empty() || server == "http://" || server == "https://") {
    state_.message = tr("Xtream server URL is required");
    return;
  }

  std::string username = trimText(requestTextInput(tr("Xtream username"), "", 180));

  if (username.empty()) {
    state_.message = tr("Xtream username is required");
    return;
  }

  std::string password = trimText(requestTextInput(tr("Xtream password"), "", 180));

  if (password.empty()) {
    state_.message = tr("Xtream password is required");
    return;
  }

  PlaylistConfig playlist;
  playlist.id = safePlaylistId(name, Provider::Xtream);
  playlist.name = name;
  playlist.provider = Provider::Xtream;
  playlist.serverUrl = server;
  playlist.username = username;
  playlist.password = password;

  state_.config.playlists.push_back(playlist);
  state_.config.activePlaylistId = playlist.id;
  state_.config.defaultXtreamUrl = playlist.sourceUrl();

  if (!saveConfig(state_.config)) {
    state_.message = tr("Could not save config.json");
    return;
  }

  importPlaylist(playlist);
}


void App::deletePlaylist(int index) {
  if (index < 0 || index >= static_cast<int>(state_.config.playlists.size())) {
    return;
  }

  const PlaylistConfig removed = state_.config.playlists[static_cast<std::size_t>(index)];
  state_.config.playlists.erase(state_.config.playlists.begin() + index);

  if (state_.config.activePlaylistId == removed.id) {
    if (!state_.config.playlists.empty()) {
      const int nextIndex = std::min(index, static_cast<int>(state_.config.playlists.size()) - 1);
      state_.config.activePlaylistId = state_.config.playlists[static_cast<std::size_t>(nextIndex)].id;
    } else {
      state_.config.activePlaylistId.clear();
    }
  }

  if (state_.selectedAddOption >= static_cast<int>(state_.config.playlists.size())) {
    state_.selectedAddOption = std::max(0, static_cast<int>(state_.config.playlists.size()) - 1);
  }

  saveConfig(state_.config);

  const std::string removedSource = removed.sourceUrl();
  if (removed.provider == Provider::Xtream &&
      std::none_of(state_.config.playlists.begin(), state_.config.playlists.end(), [&](const PlaylistConfig &other) {
        return other.sourceUrl() == removedSource;
      })) {
    XtreamDirectClient::removeStoredCatalog(removedSource);
  }

  if (state_.config.playlists.empty()) {
    state_.hasManifest = false;
    state_.manifest = Manifest{};
    resetLoadedChannels();
    state_.message = tr("Playlist deleted. Add a new list to continue.");
    return;
  }

  state_.message = tr("Playlist deleted: ") + removed.name;

  const PlaylistConfig *playlist = activePlaylist();
  setRuntimeEpgOffsetMinutes(playlist ? playlist->epgOffsetMinutes : 0);

  if (playlist) {
    startPlaylistLoad(*playlist);
  }
}

void App::importM3u() {
  addM3uPlaylist();
}

void App::importXtream() {
  addXtreamPlaylist();
}

void App::loadCategory(bool append) {
  try {
    const Category *category = selectedCategoryPtr();

    if (!category) {
      state_.message = tr("No category selected");
      return;
    }

    if (!state_.hasManifest) {
      state_.message = tr("No playlist loaded");
      return;
    }

    if (selectedTypeIsFavorites()) {
      state_.loadedChannels = state_.favoriteChannels;
      state_.loadedPage = 1;
      state_.loadedTotal = static_cast<int>(state_.loadedChannels.size());
      state_.loadedTotalPages = 1;
      state_.loadedCategoryKey = "favorites:" + state_.manifest.id;
      state_.channelListLoading = false;
      state_.channelListLoadingKey.clear();
      state_.selectedChannel = std::clamp(state_.selectedChannel, 0, std::max(0, static_cast<int>(state_.loadedChannels.size()) - 1));
      state_.message = state_.loadedChannels.empty()
        ? tr("No favorites yet. Select an item and press Y.")
        : tr("Loaded favorites");
      loadVisibleEpgForChannelList();
      loadSelectedEpg(false, false);
      return;
    }

    if (!requestParentalUnlock(parentalKeyForCategory(*category), category->name)) {
      return;
    }

    int page = append ? state_.loadedPage + 1 : 1;
    std::string key =
      toString(state_.manifest.provider) + ":" +
      toString(category->type) + ":" +
      category->id;

    if (!append && key == state_.loadedCategoryKey && !state_.loadedChannels.empty()) {
      return;
    }

    ChannelPage result;
    bool fromCache = loadChannelPage(
      state_.manifest.id,
      state_.manifest.provider,
      category->type,
      category->id,
      page,
      result
    );

    if (!fromCache) {
      const std::string queuedKey = state_.manifest.id + ":" + key + ":" + std::to_string(page);
      bool queued = false;

      {
        std::lock_guard<std::mutex> lock(channelMutex_);
        if (!append) {
          for (const ChannelLoadJob &pending : channelQueue_) {
            channelQueuedKeys_.erase(pending.manifestId + ":" + pending.categoryKey + ":" + std::to_string(pending.page));
          }
          channelQueue_.clear();
        }

        if (!channelQueuedKeys_.count(queuedKey)) {
          channelQueuedKeys_.insert(queuedKey);
          ChannelLoadJob job{
            state_.config,
            state_.manifest.id,
            state_.manifest.source,
            state_.manifest.provider,
            category->type,
            category->id,
            key,
            page,
            append
          };

          if (append) {
            channelQueue_.push_back(job);
          } else {
            channelQueue_.insert(channelQueue_.begin(), job);
          }
          queued = true;
        }
      }

      if (!append) {
        resetLoadedChannels();
        state_.loadedCategoryKey = key;
      }
      state_.channelListLoading = true;
      state_.channelListLoadingKey = key;

      state_.message = append
        ? tr("Loading more channels in background...")
        : tr("Loading channels in background...");

      if (queued) {
        channelCv_.notify_one();
      }
      return;
    } else {
      state_.message = append
        ? tr("Loading more channels from cache...")
        : tr("Loading channels from cache...");
    }

    if (append) {
      state_.loadedChannels.insert(
        state_.loadedChannels.end(),
        result.channels.begin(),
        result.channels.end()
      );
    } else {
      state_.loadedChannels = result.channels;
      state_.selectedChannel = 0;
    }

    state_.loadedPage = result.page;
    state_.loadedTotal = result.totalChannels;
    state_.loadedTotalPages = result.totalPages;
    state_.loadedCategoryKey = key;
    state_.channelListLoading = false;
    state_.channelListLoadingKey.clear();
    state_.loading = false;
    state_.loadingMessage.clear();

    loadVisibleEpgForChannelList();
    loadSelectedEpg(false, false);

    const std::string origin = fromCache ? "cache" : "API";

    state_.message =
      std::to_string(state_.loadedChannels.size()) + "/" +
      std::to_string(result.totalChannels) +
      tr(" channels loaded from ") + origin +
      tr(", page ") + std::to_string(result.page) +
      "/" + std::to_string(result.totalPages);
    } catch (const std::exception &ex) {
      std::printf("[KBORE] loadCategory failed: %s\n", ex.what());

      state_.loading = false;
      state_.loadingMessage.clear();

      /*
        Não apague o manifest aqui.

        Se o manifest já carregou, types/categories devem continuar visíveis.
        Uma falha ao carregar channels pode ser:
          - categoria vazia
          - endpoint de channels com formato diferente
          - erro temporário de rede
          - cache antigo/inválido
          - categoria não suportada pela API

        Mas isso não significa que a playlist inteira é inválida.
      */
      resetLoadedChannels();

      state_.screen = ScreenId::Dashboard;
      state_.focus = FocusColumn::Categories;
      state_.message = tr("Failed to load channels for this category.");
    }
}

void App::maybePreloadNextPage() {
  if (state_.focus != FocusColumn::Channels) {
    return;
  }

  if (state_.loadedChannels.empty()) {
    return;
  }

  if (state_.loadedPage >= state_.loadedTotalPages) {
    return;
  }

  const int preloadThreshold = std::max(1, state_.config.preloadThreshold);
  const int remaining =
    static_cast<int>(state_.loadedChannels.size()) - 1 - state_.selectedChannel;

  if (remaining <= preloadThreshold) {
    loadCategory(true);
  }
}

void App::startChannelWorker() {
  channelStop_ = false;
  channelWorker_ = std::thread(&App::channelWorkerLoop, this);
}

void App::stopChannelWorker() {
  channelStop_ = true;
  channelCv_.notify_all();

  if (channelWorker_.joinable()) {
    channelWorker_.join();
  }
}

void App::channelWorkerLoop() {
  while (!channelStop_) {
    ChannelLoadJob job;

    {
      std::unique_lock<std::mutex> lock(channelMutex_);
      channelCv_.wait(lock, [this]() {
        return channelStop_ || !channelQueue_.empty();
      });

      if (channelStop_) {
        break;
      }

      job = channelQueue_.front();
      channelQueue_.erase(channelQueue_.begin());
    }

    const std::string queuedKey = job.manifestId + ":" + job.categoryKey + ":" + std::to_string(job.page);
    ChannelLoadResult result;
    result.manifestId = job.manifestId;
    result.categoryKey = job.categoryKey;
    result.type = job.type;
    result.categoryId = job.categoryId;
    result.page = job.page;
    result.append = job.append;

    try {
      ParserApiClient channelApi(job.config);
      result.pageData = channelApi.loadChannels(
        job.source,
        job.provider,
        job.type,
        job.categoryId,
        job.page
      );
      saveChannelPage(job.manifestId, job.provider, job.type, job.categoryId, result.pageData);
      result.ok = true;
    } catch (const std::exception &ex) {
      std::printf("[KBORE] background channel load failed: %s\n", ex.what());
      result.error = ex.what();
    }

    {
      std::lock_guard<std::mutex> lock(channelMutex_);
      channelFinished_.push_back(result);
      channelQueuedKeys_.erase(queuedKey);
    }
  }
}

void App::drainFinishedChannelLoads() {
  std::vector<ChannelLoadResult> finished;

  {
    std::lock_guard<std::mutex> lock(channelMutex_);
    finished.swap(channelFinished_);
  }

  for (const ChannelLoadResult &result : finished) {
    if (!state_.hasManifest || result.manifestId != state_.manifest.id) {
      continue;
    }

    if (result.categoryKey != state_.loadedCategoryKey) {
      continue;
    }

    if (result.categoryKey == state_.channelListLoadingKey) {
      state_.channelListLoading = false;
      state_.channelListLoadingKey.clear();
    }

    if (!result.ok) {
      if (!result.append && state_.loadedChannels.empty()) {
        resetLoadedChannels();
        state_.focus = FocusColumn::Categories;
      }
      state_.message = result.append
        ? tr("Failed to load more channels.")
        : tr("Failed to load channels for this category.");
      continue;
    }

    if (result.append) {
      if (result.page <= state_.loadedPage) {
        continue;
      }

      state_.loadedChannels.insert(
        state_.loadedChannels.end(),
        result.pageData.channels.begin(),
        result.pageData.channels.end()
      );
    } else {
      state_.loadedChannels = result.pageData.channels;
      state_.selectedChannel = 0;
    }

    state_.loadedPage = result.pageData.page;
    state_.loadedTotal = result.pageData.totalChannels;
    state_.loadedTotalPages = result.pageData.totalPages;
    state_.loadedCategoryKey = result.categoryKey;

    loadVisibleEpgForChannelList();
    loadSelectedEpg(false, false);

    state_.message =
      std::to_string(state_.loadedChannels.size()) + "/" +
      std::to_string(result.pageData.totalChannels) +
      tr(" channels loaded from API, page ") +
      std::to_string(result.pageData.page) +
      "/" + std::to_string(result.pageData.totalPages);
  }
}


std::string App::channelEpgKey(const Channel &channel) const {
  const std::vector<std::string> keys = channelEpgKeys(channel);
  return keys.empty() ? "" : keys.front();
}

std::vector<std::string> App::channelEpgKeys(const Channel &channel) const {
  std::vector<std::string> keys;
  auto addKey = [&keys](const std::string &key) {
    if (key.empty()) {
      return;
    }
    if (std::find(keys.begin(), keys.end(), key) == keys.end()) {
      keys.push_back(key);
    }
  };

  addKey(channel.tvgId);
  addKey(channel.tvgName);
  addKey(channel.streamId);
  addKey(channel.id);
  addKey(channel.name);
  return keys;
}

const EpgPage *App::cachedEpgForChannel(const Channel &channel) const {
  for (const std::string &key : channelEpgKeys(channel)) {
    auto it = state_.epgByChannel.find(key);
    if (it != state_.epgByChannel.end()) {
      return &it->second;
    }
  }

  return nullptr;
}

void App::loadSelectedEpg(bool force, bool fetchRemote) {
  Channel nodeChannel;
  const Channel *channel = nullptr;

  if (usingNodeTree()) {
    const MediaNode *node = selectedPreviewNode();
    if (node && (node->playable || !node->url.empty())) {
      nodeChannel = channelFromNode(*node);
      channel = &nodeChannel;
    }
  } else {
    channel = selectedChannelPtr();
  }

  if (!channel || !state_.hasManifest || channel->type != StreamType::Live) {
    state_.currentEpgKey.clear();
    state_.currentEpgAvailable = false;
    return;
  }

  const std::string key = channelEpgKey(*channel);

  state_.currentEpgKey = key;

  const EpgPage *memoryPage = cachedEpgForChannel(*channel);
  if (!force && memoryPage) {
    state_.currentEpgAvailable = currentProgramIndex(*memoryPage, channel) >= 0;
    if ((state_.currentEpgAvailable && epgPageHasDatedTimes(*memoryPage)) || !fetchRemote) {
      return;
    }
  }

  if (!force && !fetchRemote) {
    // Focus moves: hand the disk/network lookup to the EPG worker instead of reading the SD
    // card on the UI thread. drainFinishedEpg() updates currentEpgAvailable when it lands.
    state_.currentEpgAvailable = false;
    loadEpgForChannels({*channel});
    return;
  }

  EpgPage cached;
  const bool epgCacheFresh = cacheFileFresh(epgCachePath(state_.manifest.id, *channel), state_.config.epgRefreshHours);
  if (!force && epgCacheFresh && loadEpgPage(state_.manifest.id, *channel, cached)) {
    for (const std::string &alias : channelEpgKeys(*channel)) {
      state_.epgByChannel[alias] = cached;
    }
    state_.currentEpgAvailable = currentProgramIndex(cached, channel) >= 0;
    if ((state_.currentEpgAvailable && epgPageHasDatedTimes(cached)) || !fetchRemote) {
      return;
    }
  }

  if (!fetchRemote) {
    state_.currentEpgAvailable = false;
    return;
  }

  try {
    const PlaylistConfig *playlist = activePlaylist();
    const std::string manualEpgUrl = playlist && playlist->provider == Provider::M3u ? playlist->epgUrl : "";
    std::printf("[KBORE] loading selected EPG channel='%s' provider='%s' key='%s' remote=%s\n", channel->name.c_str(), toString(state_.manifest.provider).c_str(), key.c_str(), fetchRemote ? "yes" : "no");
    const int epgOffsetMinutes = playlist ? playlist->epgOffsetMinutes : 0;
    EpgPage epg = api_.loadEpgPrograms(state_.manifest.source, state_.manifest.provider, *channel, 1, 48, manualEpgUrl, epgOffsetMinutes);
    for (const std::string &alias : channelEpgKeys(*channel)) {
      state_.epgByChannel[alias] = epg;
    }
    state_.currentEpgAvailable = currentProgramIndex(epg, channel) >= 0;
    saveEpgPage(state_.manifest.id, *channel, epg);
  } catch (const std::exception &ex) {
    std::printf("[KBORE] loadSelectedEpg failed: %s\n", ex.what());
    for (const std::string &alias : channelEpgKeys(*channel)) {
      state_.epgByChannel[alias] = EpgPage{};
    }
    state_.currentEpgAvailable = false;
  }
}

void App::loadEpgForChannels(const std::vector<Channel> &channels) {
  if (!state_.hasManifest || channels.empty()) {
    return;
  }

  std::vector<Channel> missing;

  for (const Channel &channel : channels) {
    if (channel.type != StreamType::Live) {
      continue;
    }

    const std::string key = channelEpgKey(channel);
    const EpgPage *memoryPage = cachedEpgForChannel(channel);
    if (memoryPage && currentProgramIndex(*memoryPage, &channel) >= 0 && epgPageHasDatedTimes(*memoryPage)) {
      continue;
    }

    // Runs on every D-pad move: never touch the SD card here (the EPG worker reads the disk
    // cache first), and don't retry a channel that recently came back without a current
    // programme, otherwise it is re-queued on every single key press.
    const std::string attemptKey = state_.manifest.id + ":" + key;
    const auto attempted = epgAttemptedAtMs_.find(attemptKey);
    if (attempted != epgAttemptedAtMs_.end() && nowMs() - attempted->second < kEpgRetryIntervalMs) {
      continue;
    }
    epgAttemptedAtMs_[attemptKey] = nowMs();

    missing.push_back(channel);
  }

  if (missing.empty()) {
    return;
  }

  const PlaylistConfig *playlist = activePlaylist();
  const std::string manualEpgUrl = playlist && playlist->provider == Provider::M3u ? playlist->epgUrl : "";
  const int epgOffsetMinutes = playlist ? playlist->epgOffsetMinutes : 0;
  std::vector<EpgJob> jobs;

  for (const Channel &channel : missing) {
    if (jobs.size() >= 8) {
      break;
    }

    const std::string key = channelEpgKey(channel);
    const std::string queuedKey = state_.manifest.id + ":" + key;

    {
      std::lock_guard<std::mutex> lock(epgMutex_);
      if (epgQueuedKeys_.count(queuedKey)) {
        continue;
      }
      epgQueuedKeys_.insert(queuedKey);
    }

    jobs.push_back(EpgJob{
      state_.config,
      channel,
      key,
      state_.manifest.id,
      state_.manifest.source,
      state_.manifest.provider,
      manualEpgUrl,
      48,
      epgOffsetMinutes
    });
  }

  if (jobs.empty()) {
    return;
  }

  std::printf("[KBORE] queueing %zu EPG request(s) for visible live channels\n", jobs.size());

  {
    std::lock_guard<std::mutex> lock(epgMutex_);
    epgQueue_.insert(epgQueue_.begin(), jobs.begin(), jobs.end());

    constexpr std::size_t maxPendingEpgJobs = 24;
    while (epgQueue_.size() > maxPendingEpgJobs) {
      const EpgJob &stale = epgQueue_.back();
      epgQueuedKeys_.erase(stale.manifestId + ":" + stale.key);
      // Dropped before running: allow it to be queued again as soon as it is visible.
      epgAttemptedAtMs_.erase(stale.manifestId + ":" + stale.key);
      epgQueue_.pop_back();
    }
  }

  epgCv_.notify_one();
}

void App::loadVisibleEpgForChannelList() {
  const int channelRows = state_.channelGridView ? kDashGridColumns * kDashGridRows : kDashListRows;

  if (usingNodeTree()) {
    std::vector<const MediaNode *> nodes = previewNodeChildren();
    if (nodes.empty()) {
      return;
    }

    const int size = static_cast<int>(nodes.size());
    const int start = state_.channelGridView
      ? gridWindowStart(state_.selectedChannel, size, kDashGridColumns, kDashGridRows)
      : windowStart(state_.selectedChannel, size, channelRows);

    std::vector<Channel> visible;
    for (int i = 0; i < channelRows; ++i) {
      const int index = start + i;
      if (index >= static_cast<int>(nodes.size())) {
        break;
      }

      const MediaNode *node = nodes[static_cast<std::size_t>(index)];
      if (!node || !(node->playable || !node->url.empty())) {
        continue;
      }

      Channel channel = channelFromNode(*node);
      if (channel.type == StreamType::Live) {
        visible.push_back(channel);
      }
    }

    loadEpgForChannels(visible);
    return;
  }

  if (state_.loadedChannels.empty()) {
    return;
  }

  const int size = static_cast<int>(state_.loadedChannels.size());
  const int start = state_.channelGridView
    ? gridWindowStart(state_.selectedChannel, size, kDashGridColumns, kDashGridRows)
    : windowStart(state_.selectedChannel, size, channelRows);
  std::vector<Channel> visible;

  for (int i = 0; i < channelRows; ++i) {
    const int index = start + i;
    if (index >= static_cast<int>(state_.loadedChannels.size())) {
      break;
    }
    visible.push_back(state_.loadedChannels[static_cast<std::size_t>(index)]);
  }

  loadEpgForChannels(visible);
}

void App::startEpgWorker() {
  epgStop_ = false;
  // One worker: the Switch has few network sessions and extra workers competed with stream
  // connections; the parser's per-channel EPG index made requests fast enough.
  epgWorker_ = std::thread(&App::epgWorkerLoop, this);
}

void App::stopEpgWorker() {
  epgStop_ = true;
  epgCv_.notify_all();

  if (epgWorker_.joinable()) {
    epgWorker_.join();
  }
  if (epgWorker2_.joinable()) {
    epgWorker2_.join();
  }
}

void App::epgWorkerLoop() {
  while (!epgStop_) {
    EpgJob job;

    {
      std::unique_lock<std::mutex> lock(epgMutex_);
      epgCv_.wait(lock, [this]() {
        return epgStop_ || !epgQueue_.empty();
      });

      if (epgStop_) {
        break;
      }

      job = epgQueue_.front();
      epgQueue_.erase(epgQueue_.begin());
    }

    const std::string queuedKey = job.manifestId + ":" + job.key;

    try {
      // Disk cache first (moved off the UI thread): only go to the network when the cached page
      // is stale or has no programme airing now.
      EpgPage cached;
      if (cacheFileFresh(epgCachePath(job.manifestId, job.channel), job.config.epgRefreshHours) &&
          loadEpgPage(job.manifestId, job.channel, cached) &&
          currentProgramIndex(cached, &job.channel) >= 0 &&
          epgPageHasDatedTimes(cached)) {
        std::lock_guard<std::mutex> lock(epgMutex_);
        epgFinished_.push_back(EpgResult{job.manifestId, job.key, job.channel, cached});
        epgQueuedKeys_.erase(queuedKey);
        continue;
      }

      std::printf("[KBORE] loading EPG for channel='%s' provider='%s' key='%s'\n", job.channel.name.c_str(), toString(job.provider).c_str(), job.key.c_str());
      ParserApiClient epgApi(job.config);
      EpgPage epg = epgApi.loadEpgPrograms(
        job.source,
        job.provider,
        job.channel,
        1,
        job.pageSize,
        job.manualEpgUrl,
        job.epgOffsetMinutes
      );
      saveEpgPage(job.manifestId, job.channel, epg);
      std::printf("[KBORE] EPG loaded for channel='%s': %zu program(s)\n", job.channel.name.c_str(), epg.programs.size());

      std::lock_guard<std::mutex> lock(epgMutex_);
      epgFinished_.push_back(EpgResult{job.manifestId, job.key, job.channel, epg});
      epgQueuedKeys_.erase(queuedKey);
    } catch (const std::exception &ex) {
      std::printf("[KBORE] background EPG failed for %s: %s\n", job.channel.name.c_str(), ex.what());
      std::lock_guard<std::mutex> lock(epgMutex_);
      EpgResult failure{job.manifestId, job.key, job.channel, EpgPage{}};
      failure.failed = true;
      epgFinished_.push_back(failure);
      epgQueuedKeys_.erase(queuedKey);
    }
  }
}

void App::drainFinishedEpg() {
  std::vector<EpgResult> finished;

  {
    std::lock_guard<std::mutex> lock(epgMutex_);
    finished.swap(epgFinished_);
  }

  for (const EpgResult &result : finished) {
    if (result.failed) {
      // Let the next focus/visibility pass retry after a short backoff.
      epgAttemptedAtMs_[result.manifestId + ":" + result.key] = nowMs() - kEpgRetryIntervalMs + kEpgFailureRetryMs;
      continue;
    }

    if (!state_.hasManifest || result.manifestId != state_.manifest.id) {
      continue;
    }

    for (const std::string &alias : channelEpgKeys(result.channel)) {
      state_.epgByChannel[alias] = result.page;
    }

    if (result.key == state_.currentEpgKey) {
      state_.currentEpgAvailable = currentProgramIndex(result.page, &result.channel) >= 0;
    }
  }
}

std::string App::vodDetailsKeyForChannel(const Channel &channel) const {
  return state_.manifest.id + ":" + toString(channel.type) + ":" + vodDetailsCacheKey(channel);
}

const VodDetails *App::cachedVodDetailsForChannel(const Channel &channel) const {
  const std::string key = vodDetailsKeyForChannel(channel);
  auto it = state_.vodDetailsByKey.find(key);
  if (it == state_.vodDetailsByKey.end()) {
    return nullptr;
  }
  return &it->second;
}

void App::requestVodDetailsForChannel(const Channel &channel) {
  if (!state_.hasManifest || !isVodType(channel.type)) {
    return;
  }

  const std::string key = vodDetailsKeyForChannel(channel);
  if (state_.vodDetailsByKey.count(key) || state_.vodDetailsAttemptedKeys.count(key)) {
    return;
  }

  VodDetails cached;
  if (loadVodDetails(state_.manifest.id, channel, cached)) {
    state_.vodDetailsByKey[key] = cached;
    return;
  }

  {
    std::lock_guard<std::mutex> lock(vodDetailsMutex_);
    if (vodDetailsActive_) {
      return;
    }
  }

  if (vodDetailsThread_.joinable()) {
    vodDetailsThread_.join();
  }

  const PlaylistConfig *playlist = activePlaylist();
  const std::string source = state_.manifest.source.empty() && playlist
    ? playlist->sourceUrl()
    : state_.manifest.source;
  if (source.empty()) {
    return;
  }

  state_.vodDetailsAttemptedKeys.insert(key);

  VodDetailsJob job;
  job.config = state_.config;
  job.manifestId = state_.manifest.id;
  job.source = source;
  job.provider = state_.manifest.provider;
  job.channel = channel;
  job.key = key;
  job.language = uiLanguage();

  {
    std::lock_guard<std::mutex> lock(vodDetailsMutex_);
    vodDetailsActive_ = true;
    vodDetailsDone_ = false;
    vodDetailsJob_ = job;
    vodDetailsResult_ = VodDetailsResult{};
  }

  vodDetailsThread_ = std::thread([this, job]() {
    VodDetailsResult result;
    result.manifestId = job.manifestId;
    result.key = job.key;
    result.channel = job.channel;

    try {
      ParserApiClient api(job.config);
      result.details = api.loadVodDetails(job.source, job.provider, job.channel, job.language);
      if (result.details.title.empty()) {
        result.details.title = job.channel.name;
      }
      if (result.details.posterUrl.empty()) {
        result.details.posterUrl = job.channel.logo;
      }
      saveVodDetails(job.manifestId, job.channel, result.details);
      result.ok = true;
    } catch (const std::exception &ex) {
      result.ok = false;
      result.error = ex.what();
    }

    std::lock_guard<std::mutex> lock(vodDetailsMutex_);
    vodDetailsResult_ = std::move(result);
    vodDetailsDone_ = true;
  });
}

bool App::vodDetailsBusy() const {
  std::lock_guard<std::mutex> lock(vodDetailsMutex_);
  return vodDetailsActive_;
}

void App::updateVodDetailsLoad() {
  VodDetailsResult result;
  bool done = false;

  {
    std::lock_guard<std::mutex> lock(vodDetailsMutex_);
    done = vodDetailsActive_ && vodDetailsDone_;
    if (done) {
      result = std::move(vodDetailsResult_);
    }
  }

  if (!done) {
    return;
  }

  if (vodDetailsThread_.joinable()) {
    vodDetailsThread_.join();
  }

  {
    std::lock_guard<std::mutex> lock(vodDetailsMutex_);
    vodDetailsActive_ = false;
    vodDetailsDone_ = false;
    vodDetailsJob_ = VodDetailsJob{};
    vodDetailsResult_ = VodDetailsResult{};
  }

  if (!state_.hasManifest || result.manifestId != state_.manifest.id) {
    return;
  }

  if (result.ok) {
    state_.vodDetailsByKey[result.key] = result.details;
  } else if (!result.error.empty()) {
    std::printf("[KBORE][VOD] details failed for '%s': %s\n", result.channel.name.c_str(), result.error.c_str());
  }
}

// Fraction of the current programme already aired, for the progress bars.
bool App::epgProgressForChannel(const Channel &channel, float &progress) const {
  if (channel.type != StreamType::Live) return false;
  const EpgPage *page = cachedEpgForChannel(channel);
  if (!page || page->programs.empty()) return false;
  const EpgProgramMatch match = currentProgramMatch(*page, &channel);
  if (match.index < 0) return false;
  const std::time_t now = currentUnixTime();
  const ResolvedEpgRange range = resolveEpgRangeForNow(
    page->programs[static_cast<std::size_t>(match.index)], now, page, static_cast<std::size_t>(match.index), match.interpretation);
  if (!range.validRange || range.stop <= range.start) return false;
  progress = std::clamp(static_cast<float>(now - range.start) / static_cast<float>(range.stop - range.start), 0.0f, 1.0f);
  return true;
}

std::string App::epgLineForChannel(const Channel &channel) const {
  if (channel.type != StreamType::Live) {
    return tr("EPG not applicable");
  }

  const std::string key = channelEpgKey(channel);
  const EpgPage *page = cachedEpgForChannel(channel);

  if (!page || page->programs.empty()) {
    return key == state_.currentEpgKey ? tr("EPG unavailable") : tr("EPG not loaded");
  }

  const EpgProgramMatch match = currentProgramMatch(*page, &channel);
  if (match.index < 0) {
    return tr("EPG unavailable");
  }

  const EpgProgram &program = page->programs[static_cast<std::size_t>(match.index)];
  const std::string timeRange = formatEpgRange(program, match.interpretation);

  if (!timeRange.empty()) {
    return timeRange + "  " + program.title;
  }

  return program.title;
}

std::string App::epgNowNextLine(const Channel &channel) const {
  if (channel.type != StreamType::Live) {
    return tr("EPG is available only for live channels");
  }

  const EpgPage *cachedPage = cachedEpgForChannel(channel);

  if (!cachedPage || cachedPage->programs.empty()) {
    return tr("EPG unavailable for this channel");
  }

  const EpgPage &page = *cachedPage;
  const EpgProgramMatch nowMatch = currentProgramMatch(page, &channel);
  if (nowMatch.index < 0) {
    return tr("EPG unavailable for this channel");
  }

  const int nowIndex = nowMatch.index;
  const EpgProgram &now = page.programs[static_cast<std::size_t>(nowIndex)];

  std::string line = tr("NOW ");
  const std::string nowRange = formatEpgRange(now, nowMatch.interpretation);
  if (!nowRange.empty()) {
    line += nowRange + " ";
  }
  line += now.title;

  const int nextIndex = nextProgramIndexAfter(page, nowIndex, &channel);
  if (nextIndex >= 0) {
    const EpgProgram &next = page.programs[static_cast<std::size_t>(nextIndex)];
    line += tr("\nNEXT ");
    const std::string nextRange = formatEpgRange(next, nowMatch.interpretation);
    if (!nextRange.empty()) {
      line += nextRange + " ";
    }
    line += next.title;
  }

  return line;
}


void App::playSelectedChannel() {
  const Channel *channel = selectedChannelPtr();

  if (!channel) {
    return;
  }

  Channel selected = *channel;
  if (usingNodeTree()) {
    NodeSelection selection;
    if (resolveNodeSelectionForChannel(selected, selection)) {
      resetLoadedChannels();
      applyNodeSelection(selection);
    } else if (!state_.loadedChannels.empty()) {
      resetLoadedChannels();
      state_.message = tr("Selected result is not in the loaded node tree");
    }
  }

  openChannel(selected);
}

void App::openChannel(const Channel &channel) {
  cancelStreamProbe();

  /*
    Troca de stream no Switch precisa ser tratada como troca de sessão.
    Reutilizar o mesmo backend depois de Deko3D/NVTEGRA ativo pode deixar
    frames, audio device ou wrappers de memória da sessão anterior vivos por
    tempo suficiente para quebrar a próxima inicialização.
  */
  if (player_) {
    logLine("[KBORE][PLAYBACK][LIFECYCLE] closing previous player before opening another stream");
    player_->close();
    player_.reset();
    gfx_.resumeAfterNativeVideo();
    std::this_thread::sleep_for(std::chrono::milliseconds(40));
  }

  state_.hasPlaybackChannel = true;
  state_.playbackChannel = channel;

  // EPG for the channel loads in the background; it used to be fetched synchronously here, which
  // blocked the UI and competed with the stream connection.
  loadEpgForChannels(std::vector<Channel>{channel});

  state_.screen = ScreenId::Player;
  state_.message = tr("Loading stream");
  state_.playerStarted = false;
  state_.playerFrameSeen = false;
  state_.playerLoading = true;
  state_.playerLoadFailed = false;
  state_.playerErrorMessage.clear();
  state_.playerOverlayUntilMs = nowMs() + 5000;

  // Network streams: check the server answers on a background thread first, while the UI stays
  // alive (loading box, attempt counter, B to cancel). The native player tears down the SDL UI and
  // blocks until it connects, which froze the screen for up to 30 s with no feedback when the
  // provider did not respond.
  if (isNetworkStreamUrl(channel.url)) {
    startStreamProbe(channel, 1);
    return;
  }

  startNativePlayback(channel);
}

// ---------------------------------------------------------------------------------------------
// Background stream connection. The player's network step (openInput: connect + read the stream
// header) runs on a worker thread while the UI keeps rendering the loading box; only once it has
// connected does the main thread hand the screen to the native player (finishOpen). A single
// connection is used: providers were seen dropping a second connection opened right after a first.
// ---------------------------------------------------------------------------------------------
void App::streamProbeLoop(std::string url) {
  // pendingPlayer_ is owned by this thread until streamProbeState_ leaves Running.
  const bool connected = pendingPlayer_ && pendingPlayer_->openInput(url);
  if (!connected) {
    std::string error = pendingPlayer_ ? pendingPlayer_->error() : tr("Player backend not available");
    const bool timeout = error.find("timed out") != std::string::npos || error.find("Timeout") != std::string::npos;
    const bool refused = error.find("refused") != std::string::npos || error.find("unreachable") != std::string::npos;
    const bool httpClientError = error.find("4XX") != std::string::npos || error.find("403") != std::string::npos ||
      error.find("404") != std::string::npos || error.find("401") != std::string::npos;
    std::string friendly = timeout ? tr("Server did not respond (timeout)")
      : refused ? tr("Could not connect to the server")
      : httpClientError ? tr("Access denied or stream not found")
      : error;
    {
      std::lock_guard<std::mutex> lock(streamProbeMutex_);
      streamProbeError_ = friendly;
      streamProbeDetail_ = error;
      // A missing protocol (e.g. HTTPS without TLS in FFmpeg) fails the same way every time.
      const bool protocolMissing = error.find("Protocol not found") != std::string::npos;
      streamProbeRetryable_ = !httpClientError && !protocolMissing;
    }
    streamProbeState_ = StreamProbeState::Failed;
    return;
  }
  streamProbeState_ = StreamProbeState::Reachable;
}

void App::startStreamProbe(const Channel &channel, int attempt) {
  streamProbeChannel_ = channel;
  streamProbeAttempt_ = attempt;
  streamProbeRetryAtMs_ = 0;
  streamProbeCancel_ = false;

  if (streamProbeThread_.joinable()) {
    // A previous connection is still finishing; abort it and start this one as soon as it
    // returns, from updateStreamProbe(). The UI stays responsive meanwhile.
    abortRunningStreamProbe();
    streamProbeQueued_ = true;
    state_.message = tr("Connecting");
    return;
  }

  streamProbeQueued_ = false;
  pendingPlayer_ = createPlayerBackend();
  pendingPlayer_->setAdaptiveStreaming(state_.config.dynamicStreaming);
  pendingPlayer_->setAudioDelayMs(state_.config.audioDelayMs);
  pendingPlayer_->setNativeVideoAllowed(true);
  pendingPlayer_->setOverlayVisible(true);
  streamProbeState_ = StreamProbeState::Running;
  imageCache_.setPaused(true);  // Leave the network to the stream while it connects.
  state_.message = attempt > 1 ? tr("Retrying connection") : tr("Connecting");
  logLinef("[KBORE][PLAYBACK][CONNECT] connecting name='%s' attempt=%d", channel.name.c_str(), attempt);
  streamProbeThread_ = std::thread(&App::streamProbeLoop, this, channel.url);
}

// Interrupts the blocking connect of the probe thread (FFmpeg interrupt callback). pendingPlayer_
// is not reassigned while the thread runs, so the pointer is stable here.
void App::abortRunningStreamProbe() {
  if (streamProbeState_.load() == StreamProbeState::Running && pendingPlayer_) {
    pendingPlayer_->abortOpen();
  }
}

// Abandons the connection in progress without blocking: its result is discarded when it returns.
void App::cancelStreamProbe() {
  abortRunningStreamProbe();
  streamProbeCancel_ = true;
  streamProbeQueued_ = false;
  streamProbeRetryAtMs_ = 0;
  streamProbeAttempt_ = 0;
}

// Called every frame (from render()).
void App::updateStreamProbe() {
  if (streamProbeRetryAtMs_ > 0) {
    if (nowMs() >= streamProbeRetryAtMs_ && !streamProbeCancel_) {
      startStreamProbe(streamProbeChannel_, streamProbeAttempt_ + 1);
    }
    return;
  }

  const StreamProbeState probeState = streamProbeState_.load();
  if (probeState == StreamProbeState::Idle || probeState == StreamProbeState::Running) {
    return;
  }

  if (streamProbeThread_.joinable()) {
    streamProbeThread_.join();
  }
  streamProbeState_ = StreamProbeState::Idle;
  imageCache_.setPaused(false);
  std::unique_ptr<IPlayerBackend> connected = std::move(pendingPlayer_);

  if (streamProbeCancel_) {
    // User left (B) while connecting: drop this connection.
    if (connected) connected->close();
    logLine("[KBORE][PLAYBACK][CONNECT] connection finished after cancel; discarded");
    if (streamProbeQueued_) {
      streamProbeCancel_ = false;
      startStreamProbe(streamProbeChannel_, 1);
    }
    return;
  }

  if (streamProbeQueued_) {
    // Another channel was requested while this one was connecting: start it instead.
    if (connected) connected->close();
    startStreamProbe(streamProbeChannel_, 1);
    return;
  }

  if (probeState == StreamProbeState::Reachable) {
    streamProbeAttempt_ = 0;
    if (state_.screen != ScreenId::Player) {
      if (connected) connected->close();  // The user is no longer on the player screen.
      return;
    }
    const Channel channel = streamProbeChannel_;
    finishNativePlayback(channel, std::move(connected));
    return;
  }

  if (state_.screen != ScreenId::Player) {
    if (connected) connected->close();
    streamProbeAttempt_ = 0;
    return;
  }

  std::string error;
  std::string detail;
  bool retryable = false;
  {
    std::lock_guard<std::mutex> lock(streamProbeMutex_);
    error = streamProbeError_;
    detail = streamProbeDetail_;
    retryable = streamProbeRetryable_;
  }
  if (connected) connected->close();

  if (retryable && streamProbeAttempt_ < kStreamProbeMaxAttempts) {
    // One automatic retry. Wait a few seconds: the provider dropped connections opened in a rush.
    streamProbeRetryAtMs_ = nowMs() + 3000;
    state_.message = tr("Retrying connection");
    logLinef("[KBORE][PLAYBACK][CONNECT] attempt %d failed ('%s'); retrying in 3 s", streamProbeAttempt_, detail.c_str());
    return;
  }

  logLinef(
    "[KBORE][PLAYBACK] failed to load %s stream name='%s' error='%s'",
    toString(streamProbeChannel_.type).c_str(),
    streamProbeChannel_.name.c_str(),
    detail.c_str()
  );
  streamProbeAttempt_ = 0;
  state_.message = tr("Failed to load stream");
  state_.playerStarted = false;
  state_.playerLoading = false;
  state_.playerLoadFailed = true;
  state_.playerErrorMessage = error;
  setMediaPlaybackActive(false);
  resetPlaybackSleepTimers();
}

void App::startNativePlayback(const Channel &channel) {
  render();

  std::unique_ptr<IPlayerBackend> player = createPlayerBackend();
  player->setAdaptiveStreaming(state_.config.dynamicStreaming);
  player->setAudioDelayMs(state_.config.audioDelayMs);
  player->setNativeVideoAllowed(true);
  player->setOverlayVisible(true);
  if (!player->openInput(channel.url)) {
    player_ = std::move(player);
    gfx_.suspendForNativeVideo();
    finishNativePlaybackResult(channel, false);
    return;
  }
  finishNativePlayback(channel, std::move(player));
}

// Main thread: the input is connected; hand the screen to the native player and start decoding.
void App::finishNativePlayback(const Channel &channel, std::unique_ptr<IPlayerBackend> player) {
  player_ = std::move(player);
  gfx_.suspendForNativeVideo();
  finishNativePlaybackResult(channel, player_ && player_->finishOpen());
}

void App::finishNativePlaybackResult(const Channel &channel, bool opened) {
  if (opened) {
    resetPlaybackSleepTimers();
    state_.playbackStartedAtMs = nowMs();
    state_.lastPlaybackInputMs = state_.playbackStartedAtMs;
    applyPlaybackSleepPolicy();
    logLine("[KBORE][PLAYBACK][LIFECYCLE] playback sleep policy applied");

    if (!player_->nativeVideoActive() && gfx_.isSuspendedForNativeVideo()) {
      gfx_.resumeAfterNativeVideo();
    }

    state_.message = tr("Playing: ") + channel.name;
    state_.playerStarted = true;
    state_.playerLoading = false;
    state_.playerLoadFailed = false;
    state_.playerErrorMessage.clear();
  } else {
    const std::string openError = player_ ? player_->error() : tr("Player backend not available");

    logLinef(
      "[KBORE][PLAYBACK] failed to load %s stream name='%s' error='%s' url=%s",
      toString(channel.type).c_str(),
      channel.name.c_str(),
      openError.c_str(),
      channel.url.c_str()
    );
    state_.message = tr("Failed to load stream");
    state_.playerStarted = false;
    state_.playerLoading = false;
    state_.playerLoadFailed = true;
    state_.playerErrorMessage = openError;
    setMediaPlaybackActive(false);
    resetPlaybackSleepTimers();
    gfx_.resumeAfterNativeVideo();

    if (player_) {
      player_->close();
      player_.reset();
    }
  }
}

void App::resetPlaybackSleepTimers() {
  state_.playbackStartedAtMs = 0;
  state_.lastPlaybackInputMs = 0;
  state_.lastSleepKeepAliveMs = 0;
}

void App::applyPlaybackSleepPolicy() {
  const bool playbackOpen = state_.screen == ScreenId::Player && player_ && player_->isOpen();

  if (!playbackOpen) {
    setMediaPlaybackActive(false);
    return;
  }

  const long long now = nowMs();
  if (state_.playbackStartedAtMs <= 0) {
    state_.playbackStartedAtMs = now;
  }
  if (state_.lastPlaybackInputMs <= 0) {
    state_.lastPlaybackInputMs = now;
  }

  const bool docked = platformIsDockedMode();
  bool preventSleep = false;

  switch (state_.config.playbackSleepBehavior) {
    case PlaybackSleepBehavior::SystemDefault:
      preventSleep = false;
      break;
    case PlaybackSleepBehavior::DockedOnly:
      preventSleep = docked;
      break;
    case PlaybackSleepBehavior::AlwaysPrevent:
      preventSleep = true;
      break;
  }

  if (docked && state_.config.dockedSleepTimerMinutes > 0) {
    const long long timerMs = static_cast<long long>(state_.config.dockedSleepTimerMinutes) * 60LL * 1000LL;
    const long long elapsedMs = now - state_.playbackStartedAtMs;

    if (elapsedMs >= timerMs) {
      logLine("[KBORE][SLEEP] docked playback sleep timer ended; stopping playback");
      setMediaPlaybackActive(false);

      if (player_) {
        player_->close();
        player_.reset();
      }

      gfx_.resumeAfterNativeVideo();
      state_.screen = ScreenId::Dashboard;
      state_.message = tr("Sleep timer ended");
      state_.playerStarted = false;
      state_.playerFrameSeen = false;
      state_.playerLoading = false;
      state_.playerLoadFailed = false;
      state_.playerErrorMessage.clear();
      state_.hasPlaybackChannel = false;
      resetPlaybackSleepTimers();
      return;
    }
  }

  setMediaPlaybackActive(preventSleep);

  if (preventSleep && now - state_.lastSleepKeepAliveMs >= 30000) {
    setMediaPlaybackActive(true);
    state_.lastSleepKeepAliveMs = now;
  }
}

std::string App::playbackSleepWarningText(bool compact) const {
  const bool playbackOpen = state_.screen == ScreenId::Player && player_ && player_->isOpen();
  if (!playbackOpen) {
    return "";
  }

  const long long now = nowMs();
  const int warningSeconds = std::max(10, state_.config.sleepWarningSeconds);
  const long long warningMs = static_cast<long long>(warningSeconds) * 1000LL;
  const bool docked = platformIsDockedMode();

  if (docked && state_.config.dockedSleepTimerMinutes > 0 && state_.playbackStartedAtMs > 0) {
    const long long timerMs = static_cast<long long>(state_.config.dockedSleepTimerMinutes) * 60LL * 1000LL;
    const long long remainingMs = timerMs - (now - state_.playbackStartedAtMs);

    if (remainingMs <= warningMs) {
      const std::string clock = formatSecondsClock(remainingMs);
      if (compact) {
        return tr("Sleep timer ending soon - Playback stops in ~") + clock + tr(" - Press any button to keep watching");
      }
      return tr("Sleep timer ending soon\nPlayback stops in ~") + clock + tr("\nPress any button to keep watching");
    }
  }

  if (!docked && state_.config.playbackSleepBehavior != PlaybackSleepBehavior::AlwaysPrevent && state_.lastPlaybackInputMs > 0) {
    const int timeoutMinutes = std::max(1, state_.config.batterySleepTimeoutMinutes);
    const long long timeoutMs = static_cast<long long>(timeoutMinutes) * 60LL * 1000LL;
    const long long remainingMs = timeoutMs - (now - state_.lastPlaybackInputMs);

    if (remainingMs <= warningMs) {
      const std::string clock = formatSecondsClock(remainingMs);
      if (compact) {
        return tr("Console may sleep soon - Auto sleep in ~") + clock + tr(" - Press any button to keep watching");
      }
      return tr("Console may sleep soon\nAuto sleep in ~") + clock + tr("\nPress any button to keep watching");
    }
  }

  return "";
}

void App::resetLoadedChannels() {
  state_.loadedChannels.clear();
  state_.loadedCategoryKey.clear();
  state_.loadedPage = 1;
  state_.loadedTotal = 0;
  state_.loadedTotalPages = 1;
  state_.selectedChannel = 0;
  state_.currentEpgKey.clear();
  state_.currentEpgAvailable = false;
  state_.channelListLoading = false;
  state_.channelListLoadingKey.clear();
}

std::vector<TypeGroup> App::visibleTypes() const {
  TypeGroup homeGroup;
  homeGroup.id = StreamType::Home;
  homeGroup.label = "Home";

  if (usingNodeTree()) {
    std::vector<TypeGroup> groups;
    groups.push_back(homeGroup);
    groups.push_back(state_.searchTypeGroup);
    groups.push_back(state_.favoritesTypeGroup);

    for (const auto &node : state_.manifest.nodes) {
      if (isParentalHidden(parentalKeyForNode(node))) {
        continue;
      }
      TypeGroup group;
      group.id = streamTypeFromString(node.type);
      group.label = node.title.empty() ? node.name : node.title;
      group.totalChannels = nodeCount(node);
      groups.push_back(group);
    }

    return groups;
  }

  if (state_.hasManifest) {
    std::vector<TypeGroup> groups;
    groups.push_back(homeGroup);
    groups.push_back(state_.favoritesTypeGroup);
    groups.insert(groups.end(), state_.manifest.types.begin(), state_.manifest.types.end());
    return groups;
  }

  return {
    {StreamType::Live, "Live TV", 0, {}},
    {StreamType::Movies, "Movies", 0, {}},
    {StreamType::Series, "Series", 0, {}},
    {StreamType::Radio, "Radio", 0, {}}
  };
}

const TypeGroup *App::selectedTypeGroup() const {
  if (!state_.hasManifest) return nullptr;

  if (selectedTypeIsFavorites()) {
    return &state_.favoritesTypeGroup;
  }

  int index = state_.selectedType - firstContentTypeIndex();
  if (index >= 0 && index < static_cast<int>(state_.manifest.types.size())) {
    return &state_.manifest.types[static_cast<std::size_t>(index)];
  }

  return nullptr;
}

std::vector<Category> App::visibleCategoriesForSelectedType() const {
  const TypeGroup *type = selectedTypeGroup();
  if (!type || type->categories.empty()) {
    return {};
  }

  std::vector<Category> categories;
  for (const Category &category : type->categories) {
    if (!isParentalHidden(parentalKeyForCategory(category))) {
      categories.push_back(category);
    }
  }

  return categories;
}

const Category *App::selectedCategoryPtr() const {
  if (usingNodeTree()) {
    return nullptr;
  }

  static thread_local std::vector<Category> visible;
  visible = visibleCategoriesForSelectedType();
  if (visible.empty()) return nullptr;
  int index = std::clamp(state_.selectedCategory, 0, static_cast<int>(visible.size()) - 1);
  return &visible[static_cast<std::size_t>(index)];
}

const Channel *App::selectedChannelPtr() const {
  if (state_.loadedChannels.empty()) return nullptr;
  int index = std::clamp(state_.selectedChannel, 0, static_cast<int>(state_.loadedChannels.size()) - 1);
  return &state_.loadedChannels[index];
}


bool App::usingNodeTree() const {
  return state_.hasManifest && !state_.manifest.nodes.empty();
}

const MediaNode *App::selectedRootNode() const {
  if (!usingNodeTree()) {
    return nullptr;
  }

  if (home_.browsing && state_.selectedType == 0) {
    return &home_.root;
  }

  // Rail: Home (no tree), Search, Favorites, then the playlist roots that are not hidden.
  if (selectedTypeIsHome()) {
    return nullptr;
  }
  if (selectedTypeIsSearch()) {
    return &state_.searchRootNode;
  }
  if (selectedTypeIsFavorites()) {
    return &state_.favoritesRootNode;
  }

  const int index = state_.selectedType - firstContentTypeIndex();
  std::vector<int> visibleIndexes;
  for (int i = 0; i < static_cast<int>(state_.manifest.nodes.size()); ++i) {
    if (!isParentalHidden(parentalKeyForNode(state_.manifest.nodes[static_cast<std::size_t>(i)]))) {
      visibleIndexes.push_back(i);
    }
  }

  if (index < 0 || index >= static_cast<int>(visibleIndexes.size())) {
    return nullptr;
  }

  return &state_.manifest.nodes[static_cast<std::size_t>(visibleIndexes[static_cast<std::size_t>(index)])];
}

MediaNode *App::selectedRootNode() {
  if (!usingNodeTree()) {
    return nullptr;
  }

  if (home_.browsing && state_.selectedType == 0) {
    return &home_.root;
  }

  // Rail: Home (no tree), Search, Favorites, then the playlist roots that are not hidden.
  if (selectedTypeIsHome()) {
    return nullptr;
  }
  if (selectedTypeIsSearch()) {
    return &state_.searchRootNode;
  }
  if (selectedTypeIsFavorites()) {
    return &state_.favoritesRootNode;
  }

  const int index = state_.selectedType - firstContentTypeIndex();
  std::vector<int> visibleIndexes;
  for (int i = 0; i < static_cast<int>(state_.manifest.nodes.size()); ++i) {
    if (!isParentalHidden(parentalKeyForNode(state_.manifest.nodes[static_cast<std::size_t>(i)]))) {
      visibleIndexes.push_back(i);
    }
  }

  if (index < 0 || index >= static_cast<int>(visibleIndexes.size())) {
    return nullptr;
  }

  return &state_.manifest.nodes[static_cast<std::size_t>(visibleIndexes[static_cast<std::size_t>(index)])];
}

const MediaNode *App::nodeAtPath(const MediaNode *root, const std::vector<int> &path) const {
  const MediaNode *node = root;

  for (int index : path) {
    if (!node || node->children.empty()) {
      return node;
    }

    int safeIndex = std::clamp(
      index,
      0,
      std::max(0, static_cast<int>(node->children.size()) - 1)
    );

    node = &node->children[static_cast<std::size_t>(safeIndex)];
  }

  return node;
}

MediaNode *App::nodeAtPath(MediaNode *root, const std::vector<int> &path) {
  MediaNode *node = root;

  for (int index : path) {
    if (!node || node->children.empty()) {
      return node;
    }

    int safeIndex = std::clamp(
      index,
      0,
      std::max(0, static_cast<int>(node->children.size()) - 1)
    );

    node = &node->children[static_cast<std::size_t>(safeIndex)];
  }

  return node;
}

const MediaNode *App::currentNodeParent() const {
  return nodeAtPath(selectedRootNode(), state_.nodePath);
}

MediaNode *App::currentNodeParent() {
  return nodeAtPath(selectedRootNode(), state_.nodePath);
}

std::vector<const MediaNode *> App::currentNodeChildren() const {
  return filteredNodeChildren(currentNodeParent());
}

bool App::currentNodeChildrenAreItems() const {
  const MediaNode *parent = currentNodeParent();

  if (!parent || parent->children.empty()) {
    return false;
  }

  bool hasPlayableItem = false;

  for (const auto &child : parent->children) {
    if (nodeCanHaveChildren(child)) {
      return false;
    }

    if (child.playable || !child.url.empty()) {
      hasPlayableItem = true;
    }
  }

  return hasPlayableItem;
}

const MediaNode *App::selectedCurrentNode() const {
  std::vector<const MediaNode *> children = currentNodeChildren();

  if (children.empty()) {
    return nullptr;
  }

  int index = std::clamp(
    state_.selectedCategory,
    0,
    std::max(0, static_cast<int>(children.size()) - 1)
  );

  return children[static_cast<std::size_t>(index)];
}

MediaNode *App::selectedCurrentNode() {
  const std::vector<const MediaNode *> visible = filteredNodeChildren(currentNodeParent());
  if (visible.empty()) {
    return nullptr;
  }

  const int index = std::clamp(state_.selectedCategory, 0, static_cast<int>(visible.size()) - 1);
  // The tree is owned (non-const) by this App; filteredNodeChildren only hands out const views.
  return const_cast<MediaNode *>(visible[static_cast<std::size_t>(index)]);
}

std::vector<const MediaNode *> App::previewNodeChildren() const {
  std::vector<const MediaNode *> nodes;

  if (currentNodeChildrenAreItems()) {
    return filteredNodeChildren(currentNodeParent());
  }

  const MediaNode *selected = selectedCurrentNode();

  if (!selected) {
    return nodes;
  }

  if (!selected->children.empty()) {
    return filteredNodeChildren(selected);
  }

  if ((selected->playable || !selected->url.empty()) && !isParentalHidden(parentalKeyForNode(*selected))) {
    nodes.push_back(selected);
  }

  return nodes;
}

const MediaNode *App::selectedPreviewNode() const {
  std::vector<const MediaNode *> nodes = previewNodeChildren();

  if (nodes.empty()) {
    return nullptr;
  }

  int index = std::clamp(
    state_.selectedChannel,
    0,
    std::max(0, static_cast<int>(nodes.size()) - 1)
  );

  return nodes[static_cast<std::size_t>(index)];
}

MediaNode *App::selectedPreviewNode() {
  if (currentNodeChildrenAreItems()) {
    MediaNode *parent = currentNodeParent();

    if (!parent || parent->children.empty()) {
      return nullptr;
    }

    int index = std::clamp(
      state_.selectedChannel,
      0,
      std::max(0, static_cast<int>(parent->children.size()) - 1)
    );

    return &parent->children[static_cast<std::size_t>(index)];
  }

  MediaNode *selected = selectedCurrentNode();

  if (!selected) {
    return nullptr;
  }

  if (!selected->children.empty()) {
    const std::vector<const MediaNode *> visible = filteredNodeChildren(selected);
    if (visible.empty()) {
      return nullptr;
    }

    const int index = std::clamp(state_.selectedChannel, 0, static_cast<int>(visible.size()) - 1);
    return const_cast<MediaNode *>(visible[static_cast<std::size_t>(index)]);
  }

  if (selected->playable || !selected->url.empty()) {
    return selected;
  }

  return nullptr;
}

std::string App::parentalKeyForCategory(StreamType type, const std::string &id, const std::string &name) const {
  std::string stable = id.empty() ? name : id;
  stable = trimText(stable);
  if (stable.empty()) {
    stable = "unknown";
  }
  return state_.manifest.id + ":" + toString(type) + ":" + stable;
}

std::string App::parentalKeyForCategory(const Category &category) const {
  return parentalKeyForCategory(category.type, category.id, category.name);
}

std::string App::parentalKeyForNode(const MediaNode &node) const {
  const StreamType type = streamTypeFromString(node.type);
  const std::string name = node.title.empty() ? node.name : node.title;
  return parentalKeyForCategory(type, node.id, name);
}

ParentalRule App::parentalRuleForKey(const std::string &key) const {
  auto it = state_.config.parentalRules.find(key);
  return it == state_.config.parentalRules.end() ? ParentalRule::None : it->second;
}

bool App::isParentalHidden(const std::string &key) const {
  return parentalRuleForKey(key) == ParentalRule::Hidden;
}

bool App::isParentalLocked(const std::string &key) const {
  return parentalRuleForKey(key) == ParentalRule::Locked &&
    (!state_.parentalUnlocked || state_.parentalDeniedKey == key);
}

bool App::verifyParentalPin(const std::string &title, int maxAttempts) {
  const std::string expected = state_.config.parentalPin.empty() ? "0000" : state_.config.parentalPin;

  for (int attempt = 0; attempt < maxAttempts; ++attempt) {
    std::string prompt = title;
    if (attempt > 0) {
      prompt += tr(" - wrong PIN");
    }

    const std::string entered = digitsOnly(requestTextInput(prompt, "", 8));
    if (entered.empty()) {
      state_.message = tr("Parental PIN cancelled");
      return false;
    }

    if (entered == expected) {
      state_.message = tr("Parental PIN accepted");
      return true;
    }

    state_.message = tr("Wrong parental PIN");
    render();
  }

  state_.message = tr("You don't have permission to watch this content.");
  return false;
}

bool App::requestParentalUnlock(const std::string &key, const std::string &title) {
  if (!isParentalLocked(key)) {
    return true;
  }

  if (verifyParentalPin("PIN: " + Graphics::fitText(title, 28), 3)) {
    state_.parentalUnlocked = true;
    state_.parentalDeniedKey.clear();
    return true;
  }

  state_.parentalDeniedKey = key;
  return false;
}

void App::changeParentalPin() {
  if (!verifyParentalPin(tr("Current parental PIN"), 3)) {
    return;
  }

  const std::string next = digitsOnly(requestTextInput(tr("New numeric parental PIN"), state_.config.parentalPin, 8));
  if (next.size() < 4) {
    state_.message = tr("PIN must have at least 4 numbers");
    return;
  }

  state_.config.parentalPin = next;
  saveConfig(state_.config);
  state_.message = tr("Parental PIN changed");
}

// Called several times per frame and per key press. Building a parental key string for every
// child made large folders (10k items) lag on every move, so: skip keys entirely when no "hidden"
// rule exists, and otherwise reuse the last result until the folder or the rules change.
std::vector<const MediaNode *> App::filteredNodeChildren(const MediaNode *parent) const {
  std::vector<const MediaNode *> nodes;
  if (!parent) {
    return nodes;
  }

  std::string hiddenSignature;
  for (const auto &rule : state_.config.parentalRules) {
    if (rule.second == ParentalRule::Hidden) {
      hiddenSignature += rule.first;
      hiddenSignature.push_back('\x1f');
    }
  }

  nodes.reserve(parent->children.size());
  if (hiddenSignature.empty()) {
    for (const auto &child : parent->children) {
      nodes.push_back(&child);
    }
    return nodes;
  }

  hiddenSignature += state_.manifest.id;
  const MediaNode *firstChild = parent->children.empty() ? nullptr : &parent->children.front();
  for (const FilteredChildrenCache &entry : filteredChildrenCache_) {
    if (entry.parent == parent && entry.firstChild == firstChild &&
        entry.size == parent->children.size() && entry.signature == hiddenSignature) {
      return entry.result;
    }
  }

  for (const auto &child : parent->children) {
    if (!isParentalHidden(parentalKeyForNode(child))) {
      nodes.push_back(&child);
    }
  }

  // Two entries: the current folder and the preview column alternate every frame.
  FilteredChildrenCache &slot = filteredChildrenCache_[filteredChildrenCacheNext_];
  filteredChildrenCacheNext_ = (filteredChildrenCacheNext_ + 1) % filteredChildrenCache_.size();
  slot.parent = parent;
  slot.firstChild = firstChild;
  slot.size = parent->children.size();
  slot.signature = std::move(hiddenSignature);
  slot.result = nodes;
  return nodes;
}

std::vector<Category> App::parentalCategoriesForType(StreamType type) const {
  std::vector<Category> categories;

  if (usingNodeTree()) {
    for (const MediaNode &node : state_.manifest.nodes) {
      if (streamTypeFromString(node.type) != type) {
        continue;
      }

      Category category;
      category.id = node.id;
      category.name = node.title.empty() ? node.name : node.title;
      category.totalChannels = nodeCount(node);
      category.type = type;
      categories.push_back(category);

      for (const MediaNode &child : node.children) {
        if (child.playable || !nodeCanHaveChildren(child)) {
          continue;
        }
        Category childCategory;
        childCategory.id = child.id;
        childCategory.name = child.title.empty() ? child.name : child.title;
        childCategory.totalChannels = nodeCount(child);
        childCategory.type = streamTypeFromString(child.type);
        if (childCategory.type == type) {
          categories.push_back(childCategory);
        }
      }
    }
    return categories;
  }

  for (const TypeGroup &group : state_.manifest.types) {
    if (group.id != type) {
      continue;
    }
    categories.insert(categories.end(), group.categories.begin(), group.categories.end());
    break;
  }

  return categories;
}

// The same folder can be in the playlist's tree, Favorites, Search and the Home, each with its own
// children: one that has them loaded.
const MediaNode *App::findLoadedCopy(const MediaNode &node) const {
  std::vector<const MediaNode *> stack = {&home_.root, &state_.searchRootNode, &state_.favoritesRootNode};
  for (const MediaNode &root : state_.manifest.nodes) stack.push_back(&root);
  while (!stack.empty()) {
    const MediaNode *current = stack.back();
    stack.pop_back();
    if (current != &node && current->id == node.id && !current->children.empty()) return current;
    for (const MediaNode &child : current->children) stack.push_back(&child);
  }
  return nullptr;
}

// Returns true when the folder's children are already available. Otherwise starts loading them on
// the node-load worker and returns false right away, so the UI never freezes while pages download.
// When the first page arrives, drainFinishedNodeLoads() replays the A press if the user is still on
// the same item; later pages are appended in the background.
bool App::ensureNodeChildrenLoaded(MediaNode &node) {
  const std::string loadedKey = state_.manifest.id + ":" + node.id;
  if (!node.children.empty()) {
    return true;
  }
  if (nodeChildrenLoaded_.count(loadedKey)) {
    if (nodeChildrenEmpty_.count(loadedKey)) {
      return true;
    }
    if (const MediaNode *copy = findLoadedCopy(node)) {
      node.children = copy->children;
      node.childCount = static_cast<int>(node.children.size());
      return true;
    }
    // Loaded into a copy that is gone (an old search or Home visit): load it again.
  }

  if (!nodeCanHaveChildren(node)) {
    state_.message = tr("Empty folder");
    return false;
  }

  const PlaylistConfig *playlist = activePlaylist();
  if (!playlist) {
    state_.message = tr("No playlist loaded");
    return false;
  }

  // Remember this A press: if nothing else is pressed before the first page arrives, it is replayed
  // to open the folder. Any other input in between only lets the load finish in the background.
  nodeLoadReplayKey_ = loadedKey;
  nodeLoadSnapshot_ = navigationSnapshot();
  nodeLoadReplayInputCount_ = inputCount_;
  state_.loading = false;
  state_.loadingMessage.clear();
  state_.channelListLoading = true;
  state_.channelListLoadingKey = "node:" + node.id;
  state_.message = tr("Loading ") + (node.title.empty() ? node.name : node.title) + "...";

  if (nodeLoadInFlight_.count(loadedKey)) {
    return false;  // Already paging this folder.
  }
  nodeLoadInFlight_.insert(loadedKey);

  NodeLoadJob job;
  job.config = state_.config;
  job.playlistId = playlist->id;
  job.manifestId = state_.manifest.id;
  job.nodeId = node.id;
  job.sourceUrl = state_.manifest.source.empty() ? playlist->sourceUrl() : state_.manifest.source;
  job.provider = state_.manifest.provider;
  job.type = streamTypeFromString(node.type);

  {
    std::lock_guard<std::mutex> lock(nodeLoadMutex_);
    // Jobs from another playlist are obsolete.
    for (auto it = nodeLoadQueue_.begin(); it != nodeLoadQueue_.end();) {
      it = it->manifestId != job.manifestId ? nodeLoadQueue_.erase(it) : std::next(it);
    }
    nodeLoadQueue_.push_front(job);  // The folder the user just opened goes first.
  }
  nodeLoadCv_.notify_one();
  return false;
}

App::NavigationSnapshot App::navigationSnapshot() const {
  NavigationSnapshot snapshot;
  snapshot.screen = state_.screen;
  snapshot.selectedType = state_.selectedType;
  snapshot.nodePath = state_.nodePath;
  snapshot.selectedCategory = state_.selectedCategory;
  snapshot.selectedChannel = state_.selectedChannel;
  snapshot.focus = state_.focus;
  return snapshot;
}

MediaNode *App::findNodeById(const std::string &nodeId) {
  // When the user has not moved, the requested folder is the selected one: prefer it, since the
  // same id can also exist as a copy under Favorites.
  if (navigationSnapshot() == nodeLoadSnapshot_) {
    if (MediaNode *current = selectedCurrentNode(); current && current->id == nodeId) return current;
    if (MediaNode *preview = selectedPreviewNode(); preview && preview->id == nodeId) return preview;
  }

  // Otherwise search the playlist tree first (popped first from the stack), then Favorites.
  std::vector<MediaNode *> stack;
  if (home_.browsing) stack.push_back(&home_.root);
  stack.push_back(&state_.searchRootNode);
  stack.push_back(&state_.favoritesRootNode);
  for (auto it = state_.manifest.nodes.rbegin(); it != state_.manifest.nodes.rend(); ++it) {
    stack.push_back(&*it);
  }

  while (!stack.empty()) {
    MediaNode *node = stack.back();
    stack.pop_back();
    if (node->id == nodeId) {
      return node;
    }
    for (MediaNode &child : node->children) {
      stack.push_back(&child);
    }
  }
  return nullptr;
}

void App::startNodeLoadWorker() {
  nodeLoadStop_ = false;
  nodeLoadWorker_ = std::thread(&App::nodeLoadWorkerLoop, this);
}

void App::stopNodeLoadWorker() {
  nodeLoadStop_ = true;
  nodeLoadCv_.notify_all();
  if (nodeLoadWorker_.joinable()) {
    nodeLoadWorker_.join();
  }
}

void App::nodeLoadWorkerLoop() {
  constexpr int kPageSize = 250;
  constexpr int kMaxPages = 200;

  while (!nodeLoadStop_) {
    NodeLoadJob job;
    {
      std::unique_lock<std::mutex> lock(nodeLoadMutex_);
      nodeLoadCv_.wait(lock, [this]() { return nodeLoadStop_ || !nodeLoadQueue_.empty(); });
      if (nodeLoadStop_) {
        break;
      }
      job = nodeLoadQueue_.front();
      nodeLoadQueue_.pop_front();
    }

    // One page per turn, so a newly opened folder never waits for another folder's remaining pages.
    NodeLoadPage result;
    result.manifestId = job.manifestId;
    result.nodeId = job.nodeId;
    result.pageNumber = job.nextPage;

    NodeChildrenPage page;
    bool hasMore = false;
    try {
      // Xtream categories come from the stored catalog, which each playlist refresh renews; a page
      // cached by an older version is only used when the category is not stored and cannot be read.
      const bool fromCatalog = job.provider == Provider::Xtream && XtreamDirectClient::isCategoryNodeId(job.nodeId);
      result.fromCache = !fromCatalog && loadNodeChildrenPage(job.playlistId, job.nodeId, job.nextPage, page);
      if (!result.fromCache) {
        ParserApiClient api(job.config);
        try {
          page = api.loadNodeChildren(job.sourceUrl, job.provider, job.type, job.nodeId, job.nextPage, kPageSize);
          if (!fromCatalog) saveNodeChildrenPage(job.playlistId, job.nodeId, page);
        } catch (const std::exception &) {
          if (!fromCatalog || !loadNodeChildrenPage(job.playlistId, job.nodeId, job.nextPage, page)) throw;
          result.fromCache = true;
        }
      }
      const int totalPages = std::max(1, page.totalPages);
      hasMore = page.hasNextPage && job.nextPage < totalPages && job.nextPage < kMaxPages;
      result.totalItems = page.totalItems;
      result.items = std::move(page.items);
      result.last = !hasMore;
    } catch (const std::exception &ex) {
      std::printf("[KBORE] node children load failed (page %d): %s\n", job.nextPage, ex.what());
      result.failed = true;
      result.last = true;
      result.error = ex.what();
    }

    std::lock_guard<std::mutex> lock(nodeLoadMutex_);
    nodeLoadFinished_.push_back(std::move(result));
    if (hasMore) {
      ++job.nextPage;
      nodeLoadQueue_.push_back(job);
    }
  }
}

void App::drainFinishedNodeLoads() {
  std::vector<NodeLoadPage> finished;
  {
    std::lock_guard<std::mutex> lock(nodeLoadMutex_);
    finished.swap(nodeLoadFinished_);
  }

  for (NodeLoadPage &page : finished) {
    const std::string loadedKey = page.manifestId + ":" + page.nodeId;
    if (page.last) {
      nodeLoadInFlight_.erase(loadedKey);
    }
    if (page.manifestId != state_.manifest.id) {
      continue;  // From a playlist that is no longer active.
    }

    const bool firstPage = page.pageNumber == 1;
    auto finishLoadingIndicator = [&]() {
      if (state_.channelListLoadingKey == "node:" + page.nodeId) {
        state_.channelListLoading = false;
        state_.channelListLoadingKey.clear();
      }
    };

    if (page.failed) {
      finishLoadingIndicator();
      if (nodeLoadReplayKey_ == loadedKey) nodeLoadReplayKey_.clear();
      state_.message = tr("Failed to load folder items.");
      continue;
    }

    MediaNode *node = findNodeById(page.nodeId);
    if (!node) {
      finishLoadingIndicator();
      if (nodeLoadReplayKey_ == loadedKey) nodeLoadReplayKey_.clear();
      continue;
    }

    if (!firstPage && !nodeChildrenLoaded_.count(loadedKey)) {
      // The playlist was reloaded while this folder was paging: its first page is not in this tree.
      finishLoadingIndicator();
      continue;
    }

    if (firstPage) {
      node->children.clear();
    }
    node->children.insert(
      node->children.end(),
      std::make_move_iterator(page.items.begin()),
      std::make_move_iterator(page.items.end())
    );
    node->childCount = std::max(node->childCount, static_cast<int>(node->children.size()));
    if (page.totalItems > 0) {
      node->totalItems = page.totalItems;
      if (node->totalChannels <= 0) {
        node->totalChannels = page.totalItems;
      }
    }
    // Loaded even when empty, so entering an empty folder does not reload it forever.
    node->hasChildren = !node->children.empty() || node->childCount > 0;

    if (page.last && state_.channelListLoadingKey.empty()) {
      state_.message = node->children.empty()
        ? (page.fromCache ? tr("Folder cache is empty") : tr("Folder has no items"))
        : (page.fromCache ? tr("Loaded folder from cache") : tr("Loaded folder from API"));
    }

    if (firstPage) {
      nodeChildrenLoaded_.insert(loadedKey);
      if (node->children.empty()) nodeChildrenEmpty_.insert(loadedKey);
      else nodeChildrenEmpty_.erase(loadedKey);
      finishLoadingIndicator();
      // Replay the A press only when it was the latest folder request and nothing was pressed
      // since: if the user moved on (even back to the same spot), just finish loading quietly.
      const bool replay = nodeLoadReplayKey_ == loadedKey &&
        inputCount_ == nodeLoadReplayInputCount_ &&
        state_.screen == ScreenId::Dashboard &&
        navigationSnapshot() == nodeLoadSnapshot_;
      if (nodeLoadReplayKey_ == loadedKey) nodeLoadReplayKey_.clear();
      if (replay) {
        handleDashboard(Button::Select);
      } else {
        loadVisibleEpgForChannelList();
      }
    } else {
      loadVisibleEpgForChannelList();
    }
  }
}

Channel App::channelFromNode(const MediaNode &node) const {
  Channel channel;
  channel.id = node.id;
  channel.name = node.title.empty() ? node.name : node.title;
  channel.url = node.url;
  channel.logo = node.logo;
  channel.group = node.group;
  channel.groupId = node.groupId;
  channel.tvgId = node.tvgId;
  channel.tvgName = node.tvgName;
  channel.streamId = node.streamId;
  channel.type = streamTypeFromString(node.type);
  return channel;
}

bool App::resolveNodeSelectionForChannel(const Channel &channel, NodeSelection &selection) const {
  if (!usingNodeTree()) {
    return false;
  }

  auto visibleChildIndex = [this](const MediaNode &parent, int rawIndex) {
    int visibleIndex = 0;

    for (int i = 0; i < static_cast<int>(parent.children.size()); ++i) {
      const MediaNode &child = parent.children[static_cast<std::size_t>(i)];
      if (isParentalHidden(parentalKeyForNode(child))) {
        continue;
      }

      if (i == rawIndex) {
        return visibleIndex;
      }

      ++visibleIndex;
    }

    return -1;
  };

  std::function<bool(const MediaNode &, int, std::vector<int> &)> visit =
    [&](const MediaNode &node, int selectedType, std::vector<int> &path) -> bool {
      if (channelMatchesNode(channel, node)) {
        selection.selectedType = selectedType;
        selection.nodePath = path;
        selection.selectedCategory = 0;
        selection.selectedChannel = 0;
        selection.focus = FocusColumn::Channels;
        return true;
      }

      for (int i = 0; i < static_cast<int>(node.children.size()); ++i) {
        const MediaNode &child = node.children[static_cast<std::size_t>(i)];
        if (isParentalHidden(parentalKeyForNode(child))) {
          continue;
        }

        if (channelMatchesNode(channel, child)) {
          const bool parentContainsItems = nodeChildrenAreItems(node);
          selection.selectedType = selectedType;
          selection.nodePath = path;
          selection.selectedCategory = parentContainsItems ? 0 : visibleChildIndex(node, i);
          selection.selectedChannel = parentContainsItems ? visibleChildIndex(node, i) : 0;
          selection.focus = parentContainsItems ? FocusColumn::Channels : FocusColumn::Categories;
          return true;
        }

        path.push_back(i);
        if (visit(child, selectedType, path)) {
          return true;
        }
        path.pop_back();
      }

      return false;
    };

  if (channel.type == StreamType::Favorites) {
    std::vector<int> favoritePath;
    if (visit(state_.favoritesRootNode, favoritesTypeIndex(), favoritePath)) {
      return true;
    }
  }

  int visibleTypeIndex = firstContentTypeIndex();
  for (const MediaNode &root : state_.manifest.nodes) {
    if (isParentalHidden(parentalKeyForNode(root))) {
      continue;
    }

    std::vector<int> path;
    if (visit(root, visibleTypeIndex, path)) {
      return true;
    }

    ++visibleTypeIndex;
  }

  std::vector<int> favoritePath;
  return visit(state_.favoritesRootNode, favoritesTypeIndex(), favoritePath);
}

void App::applyNodeSelection(const NodeSelection &selection) {
  state_.selectedType = selection.selectedType;
  state_.nodePath = selection.nodePath;
  state_.selectedCategory = std::max(0, selection.selectedCategory);
  state_.selectedChannel = std::max(0, selection.selectedChannel);
  state_.focus = selection.focus;
  normalizeIndexes();
  loadVisibleEpgForChannelList();
  loadSelectedEpg(false, false);
}

void App::enterNode(const MediaNode &node, int childIndex) {
  if (!usingNodeTree()) {
    return;
  }

  // Empty children are valid after pressing A: the selected parent may have
  // been loaded from the API and legitimately returned zero items. Enter it so
  // the UI can render the empty list for that parent.
  const bool enteredNodeContainsItems = nodeChildrenAreItems(node) || node.children.empty();

  int rawChildIndex = childIndex;
  if (const MediaNode *parent = currentNodeParent()) {
    for (int i = 0; i < static_cast<int>(parent->children.size()); ++i) {
      const MediaNode &candidate = parent->children[static_cast<std::size_t>(i)];
      if (&candidate == &node ||
          (!candidate.id.empty() && candidate.id == node.id) ||
          ((!candidate.title.empty() || !candidate.name.empty()) &&
           (candidate.title.empty() ? candidate.name : candidate.title) == (node.title.empty() ? node.name : node.title))) {
        rawChildIndex = i;
        break;
      }
    }
  }

  state_.nodePath.push_back(rawChildIndex);
  state_.selectedCategory = 0;
  state_.selectedChannel = 0;
  resetLoadedChannels();
  state_.focus = enteredNodeContainsItems ? FocusColumn::Channels : FocusColumn::Categories;
}

void App::playNode(const MediaNode &node) {
  if (node.url.empty()) {
    state_.message = tr("This item has no playback URL");
    return;
  }

  // Do not rewrite loadedChannels/selectedChannel here. In the dynamic tree
  // browser the selected item lives in nodePreview, and replacing the channel
  // list would make the cursor return to the top after playback.
  openChannel(channelFromNode(node));
}


void App::loadFavoritesForActivePlaylist() {
  state_.favoriteChannels.clear();
  state_.favoriteIds.clear();

  const PlaylistConfig *playlist = activePlaylist();
  if (!playlist) {
    rebuildFavoritesNode();
    return;
  }

  std::vector<Channel> loaded;
  loadFavoritesForPlaylist(playlist->id, loaded);

  for (Channel channel : loaded) {
    if (channel.url.empty()) {
      continue;
    }

    channel.id = favoriteIdForChannel(channel);
    if (channel.id.empty() || state_.favoriteIds.count(channel.id)) {
      continue;
    }

    state_.favoriteIds.insert(channel.id);
    state_.favoriteChannels.push_back(std::move(channel));
  }

  rebuildFavoritesNode();
}

namespace {

constexpr const char *kSeriesFavoriteUrlPrefix = "kbore://series/";

bool isSeriesFavoriteChannel(const Channel &channel) {
  return channel.url.rfind(kSeriesFavoriteUrlPrefix, 0) == 0;
}

// Content types in rail order, used to group Favorites and Search results.
const std::vector<std::pair<StreamType, const char *>> &virtualRootGroups() {
  static const std::vector<std::pair<StreamType, const char *>> groups = {
    {StreamType::Live, "Live TV"},
    {StreamType::Movies, "Movies"},
    {StreamType::Series, "Series"},
    {StreamType::Radio, "Radio"},
  };
  return groups;
}

MediaNode makeVirtualFolder(const std::string &id, const std::string &title, const std::string &type, std::vector<MediaNode> children) {
  MediaNode folder;
  folder.id = id;
  folder.title = title;
  folder.name = title;
  folder.type = type;
  folder.kind = "folder";
  folder.totalItems = static_cast<int>(children.size());
  folder.totalChannels = folder.totalItems;
  folder.childCount = folder.totalItems;
  folder.hasChildren = !children.empty();
  folder.playable = false;
  folder.children = std::move(children);
  return folder;
}

// "All" first, then one folder per content type that has entries (labels are translated when drawn).
std::vector<MediaNode> groupVirtualNodes(const std::string &idPrefix, const char *allTitle, const std::vector<MediaNode> &nodes) {
  std::vector<MediaNode> folders;
  if (nodes.empty()) {
    return folders;
  }
  folders.push_back(makeVirtualFolder(idPrefix + "all__", allTitle, "favorites", nodes));
  for (const auto &group : virtualRootGroups()) {
    std::vector<MediaNode> members;
    for (const MediaNode &node : nodes) {
      if (streamTypeFromString(node.type) == group.first) members.push_back(node);
    }
    if (!members.empty()) {
      folders.push_back(makeVirtualFolder(idPrefix + toString(group.first) + "__", group.second, toString(group.first), std::move(members)));
    }
  }
  return folders;
}

// Keeps folder children already loaded (e.g. a favorite series' episodes) when a virtual tree is
// rebuilt, so re-entering it does not show an empty folder.
void collectLoadedFolders(const MediaNode &node, std::map<std::string, std::vector<MediaNode>> &out) {
  for (const MediaNode &child : node.children) {
    if (!child.children.empty() && child.id.rfind("__", 0) != 0) {
      out.emplace(child.id, child.children);
    }
    collectLoadedFolders(child, out);
  }
}

void restoreLoadedFolders(MediaNode &node, const std::map<std::string, std::vector<MediaNode>> &loaded) {
  for (MediaNode &child : node.children) {
    if (child.children.empty()) {
      auto found = loaded.find(child.id);
      if (found != loaded.end()) child.children = found->second;
    }
    restoreLoadedFolders(child, loaded);
  }
}

} // namespace

MediaNode App::favoriteNodeForChannel(const Channel &channel) const {
  MediaNode item;
  item.title = channel.name;
  item.name = channel.name;
  item.type = toString(channel.type);
  item.logo = channel.logo;
  item.group = channel.group.empty() ? "Favorites" : channel.group;
  item.groupId = channel.groupId;
  if (isSeriesFavoriteChannel(channel)) {
    // A favorite series is its folder in the playlist tree: opening it loads the episodes.
    item.id = channel.streamId;
    item.kind = "folder";
    item.hasChildren = true;
    item.playable = false;
  } else {
    item.id = channel.id;
    item.kind = "item";
    item.url = channel.url;
    item.tvgId = channel.tvgId;
    item.tvgName = channel.tvgName;
    item.streamId = channel.streamId;
    item.playable = true;
  }
  return item;
}

void App::rebuildFavoritesNode() {
  home_.dirty = true;
  const int total = static_cast<int>(state_.favoriteChannels.size());

  state_.favoritesTypeGroup = TypeGroup{};
  state_.favoritesTypeGroup.id = StreamType::Favorites;
  state_.favoritesTypeGroup.label = "Favorites";
  state_.favoritesTypeGroup.totalChannels = total;

  // Legacy (non node-tree) playlists keep a single "All Favorites" category.
  Category all;
  all.id = "__favorites_all__";
  all.name = total > 0 ? "All Favorites" : "No favorites yet";
  all.totalChannels = total;
  all.type = StreamType::Favorites;
  state_.favoritesTypeGroup.categories.push_back(all);

  std::vector<MediaNode> nodes;
  nodes.reserve(state_.favoriteChannels.size());
  for (const Channel &channel : state_.favoriteChannels) {
    nodes.push_back(favoriteNodeForChannel(channel));
  }

  std::map<std::string, std::vector<MediaNode>> loaded;
  collectLoadedFolders(state_.favoritesRootNode, loaded);

  state_.favoritesRootNode = MediaNode{};
  state_.favoritesRootNode.id = "__favorites_root__";
  state_.favoritesRootNode.title = "Favorites";
  state_.favoritesRootNode.name = "Favorites";
  state_.favoritesRootNode.type = "favorites";
  state_.favoritesRootNode.kind = "folder";
  state_.favoritesRootNode.totalItems = total;
  state_.favoritesRootNode.totalChannels = total;
  state_.favoritesRootNode.hasChildren = true;
  state_.favoritesRootNode.playable = false;
  state_.favoritesRootNode.children = groupVirtualNodes("__favorites_", "All Favorites", nodes);
  if (state_.favoritesRootNode.children.empty()) {
    state_.favoritesRootNode.children.push_back(makeVirtualFolder("__favorites_all__", "No favorites yet", "favorites", {}));
  }
  state_.favoritesRootNode.childCount = static_cast<int>(state_.favoritesRootNode.children.size());
  restoreLoadedFolders(state_.favoritesRootNode, loaded);
  filteredChildrenCache_ = {};
}

bool App::canFavoriteNode(const MediaNode &node) const {
  if (node.playable || !node.url.empty()) {
    return true;
  }
  if (!nodeCanHaveChildren(node) || streamTypeFromString(node.type) != StreamType::Series || node.id.rfind("__", 0) == 0) {
    return false;
  }
  // A series folder directly under the Series root is a category, not a show.
  for (const MediaNode &root : state_.manifest.nodes) {
    for (const MediaNode &category : root.children) {
      if (category.id == node.id) return false;
    }
  }
  return true;
}

Channel App::favoriteChannelForNode(const MediaNode &node) const {
  if (node.playable || !node.url.empty() || !nodeCanHaveChildren(node)) {
    return channelFromNode(node);
  }
  Channel channel;
  channel.id = node.id;
  channel.name = node.title.empty() ? node.name : node.title;
  channel.url = std::string(kSeriesFavoriteUrlPrefix) + node.id;
  channel.logo = node.logo;
  channel.group = node.group;
  channel.groupId = node.groupId;
  channel.streamId = node.id;
  channel.type = StreamType::Series;
  return channel;
}

bool App::isFavoriteNode(const MediaNode &node) const {
  return canFavoriteNode(node) && isFavorite(favoriteChannelForNode(node));
}

// ---- Search ----------------------------------------------------------------------------------

void App::clearSearch() {
  state_.searchQuery.clear();
  state_.searchLoading = false;
  state_.searchRootNode = MediaNode{};
  state_.searchRootNode.id = "__search_root__";
  state_.searchRootNode.title = "Search";
  state_.searchRootNode.name = "Search";
  state_.searchRootNode.type = "search";
  state_.searchRootNode.kind = "folder";
  state_.searchTypeGroup = TypeGroup{};
  state_.searchTypeGroup.id = StreamType::Search;
  state_.searchTypeGroup.label = "Search";
  filteredChildrenCache_ = {};
}

void App::promptSearch() {
  if (!usingNodeTree() || !activePlaylist()) {
    state_.message = tr("No playlist loaded");
    return;
  }
  if (state_.searchLoading) {
    state_.message = tr("Searching...");
    return;
  }
  const std::string query = trimText(requestTextInput(tr("Search channels, movies and series"), state_.searchQuery, 80));
  if (query.empty()) {
    return;  // Cancelled: keep the previous results.
  }
  if (query.size() < 2) {
    state_.message = tr("Type at least 2 characters");
    return;
  }
  startSearch(query);
}

void App::startSearch(const std::string &query) {
  const PlaylistConfig *playlist = activePlaylist();
  if (!playlist) {
    return;
  }
  if (searchThread_.joinable()) {
    searchThread_.join();  // Only reached after the previous search was collected.
  }

  state_.searchQuery = query;
  state_.searchLoading = true;
  state_.message = tr("Searching...");

  const Config config = state_.config;
  const std::string sourceUrl = state_.manifest.source.empty() ? playlist->sourceUrl() : state_.manifest.source;
  const Provider provider = state_.manifest.provider;
  {
    std::lock_guard<std::mutex> lock(searchMutex_);
    searchDone_ = false;
    searchFailed_ = false;
    searchError_.clear();
    searchResults_.clear();
    searchJobQuery_ = query;
    searchJobManifestId_ = state_.manifest.id;
  }

  searchThread_ = std::thread([this, config, sourceUrl, provider, query]() {
    // One request per content type: the parser sorts results by type, so a single page would be
    // filled by live channels and movies and drop the series. Sequential, to keep network use low.
    constexpr int kPerTypeLimit = 50;
    std::vector<MediaNode> results;
    std::string error;
    int succeeded = 0;
    ParserApiClient api(config);
    for (const char *type : {"live", "radio", "movies", "series"}) {
      try {
        NodeChildrenPage page = api.searchNodes(sourceUrl, provider, query, type, 1, kPerTypeLimit);
        for (MediaNode &node : page.items) {
          if (node.type.empty()) node.type = type;
          results.push_back(std::move(node));
        }
        ++succeeded;
      } catch (const std::exception &ex) {
        error = ex.what();
        std::printf("[KBORE][SEARCH] %s failed: %s\n", type, ex.what());
      }
    }
    if (succeeded > 0) error.clear();
    std::lock_guard<std::mutex> lock(searchMutex_);
    searchResults_ = std::move(results);
    searchFailed_ = !error.empty();
    searchError_ = error;
    searchDone_ = true;
  });
}

void App::updateSearchLoad() {
  std::vector<MediaNode> results;
  std::string manifestId;
  std::string query;
  bool failed = false;
  {
    std::lock_guard<std::mutex> lock(searchMutex_);
    if (!searchDone_) {
      return;
    }
    searchDone_ = false;
    results.swap(searchResults_);
    manifestId = searchJobManifestId_;
    query = searchJobQuery_;
    failed = searchFailed_;
  }
  if (searchThread_.joinable()) {
    searchThread_.join();
  }
  state_.searchLoading = false;
  if (manifestId != state_.manifest.id || query != state_.searchQuery) {
    return;  // The playlist changed meanwhile.
  }
  if (failed) {
    state_.message = tr("Search failed");
    return;
  }
  rebuildSearchNode(results);
}

void App::rebuildSearchNode(const std::vector<MediaNode> &results) {
  // Parental control: never show results from a hidden or locked section (type root) or category.
  // Rules are keyed manifestId:type:nodeId on roots and their first-level categories; search results
  // carry those ids in parentIds. Category ids are matched regardless of type, because Xtream search
  // reports radio-like live channels as "radio/category/N" while the rule sits on "live/category/N".
  const std::string rulePrefix = state_.manifest.id + ":";
  std::set<std::string> blockedIds;
  std::set<std::string> blockedCategorySuffixes;
  for (const auto &rule : state_.config.parentalRules) {
    if (rule.second == ParentalRule::None || rule.first.rfind(rulePrefix, 0) != 0) continue;
    const std::string rest = rule.first.substr(rulePrefix.size());
    const std::size_t colon = rest.find(':');
    if (colon == std::string::npos) continue;
    const std::string id = rest.substr(colon + 1);
    blockedIds.insert(id);
    const std::size_t category = id.find("/category/");
    if (category != std::string::npos) blockedCategorySuffixes.insert(id.substr(category));
  }
  std::set<StreamType> rootTypes;
  std::set<StreamType> blockedTypes;
  for (const MediaNode &root : state_.manifest.nodes) {
    const StreamType type = streamTypeFromString(root.type);
    rootTypes.insert(type);
    if (parentalRuleForKey(parentalKeyForNode(root)) != ParentalRule::None) blockedTypes.insert(type);
  }
  auto isBlocked = [&](const MediaNode &node) {
    StreamType type = streamTypeFromString(node.type);
    if (type == StreamType::Radio && !rootTypes.count(StreamType::Radio)) type = StreamType::Live;
    if (blockedTypes.count(type)) return true;
    for (const std::string &parentId : node.parentIds) {
      if (blockedIds.count(parentId)) return true;
      const std::size_t category = parentId.find("/category/");
      if (category != std::string::npos && blockedCategorySuffixes.count(parentId.substr(category))) return true;
    }
    return false;
  };
  std::vector<MediaNode> accepted;
  accepted.reserve(results.size());
  for (const MediaNode &node : results) {
    if (!isBlocked(node)) accepted.push_back(node);
  }

  {
    const std::string query = state_.searchQuery;
    clearSearch();
    state_.searchQuery = query;
  }
  state_.searchRootNode.children = groupVirtualNodes("__search_", "All results", accepted);
  state_.searchRootNode.hasChildren = !state_.searchRootNode.children.empty();
  state_.searchRootNode.childCount = static_cast<int>(state_.searchRootNode.children.size());
  state_.searchRootNode.totalItems = static_cast<int>(accepted.size());
  state_.searchTypeGroup.totalChannels = static_cast<int>(accepted.size());

  state_.message = accepted.empty()
    ? tr("No results for ") + state_.searchQuery
    : std::to_string(accepted.size()) + tr(" results");

  if (selectedTypeIsSearch()) {
    state_.nodePath.clear();
    state_.selectedCategory = 0;
    state_.selectedChannel = 0;
    state_.focus = accepted.empty() ? FocusColumn::Types : FocusColumn::Channels;
    normalizeIndexes();
    loadVisibleEpgForChannelList();
    loadSelectedEpg(false, false);
  }
}

std::string App::favoriteIdForChannel(const Channel &channel) const {
  if (channel.url.empty()) {
    return "";
  }

  const std::string typePrefix = toString(channel.type) + "|";
  const std::string urlSuffix = "|" + channel.url;

  // Favorites are rebuilt as virtual nodes and their node id is already the
  // canonical favorite id. When pressing Y inside the Favorites list, avoid
  // wrapping that id again as: type|type|...|url|url. That was creating a
  // second favorite instead of removing the existing one.
  if (!channel.id.empty() && startsWith(channel.id, typePrefix) && endsWith(channel.id, urlSuffix)) {
    return channel.id;
  }

  std::string identity;
  if (!channel.tvgId.empty()) {
    identity = channel.tvgId;
  } else if (!channel.streamId.empty()) {
    identity = channel.streamId;
  } else if (!channel.id.empty()) {
    identity = channel.id;
  } else if (!channel.name.empty()) {
    identity = channel.name;
  } else {
    identity = channel.url;
  }

  return typePrefix + identity + urlSuffix;
}

bool App::isFavorite(const Channel &channel) const {
  const std::string id = favoriteIdForChannel(channel);
  return !id.empty() && state_.favoriteIds.count(id) > 0;
}

bool App::toggleFavorite(const Channel &input) {
  if (input.url.empty()) {
    state_.message = tr("Only playable items can be favorited");
    return false;
  }

  const PlaylistConfig *playlist = activePlaylist();
  if (!playlist) {
    state_.message = tr("No playlist loaded");
    return false;
  }

  Channel channel = input;
  channel.id = favoriteIdForChannel(channel);

  if (channel.id.empty()) {
    state_.message = tr("Could not identify this item");
    return false;
  }

  const auto existing = std::find_if(
    state_.favoriteChannels.begin(),
    state_.favoriteChannels.end(),
    [&](const Channel &favorite) { return favorite.id == channel.id; }
  );

  if (existing != state_.favoriteChannels.end()) {
    const std::string name = existing->name.empty() ? input.name : existing->name;
    state_.favoriteChannels.erase(existing);
    state_.favoriteIds.erase(channel.id);
    rebuildFavoritesNode();
    if (selectedTypeIsFavorites() && !usingNodeTree()) {
      state_.loadedChannels = state_.favoriteChannels;
      state_.loadedTotal = static_cast<int>(state_.loadedChannels.size());
      state_.loadedTotalPages = 1;
      if (state_.selectedChannel >= static_cast<int>(state_.loadedChannels.size())) {
        state_.selectedChannel = std::max(0, static_cast<int>(state_.loadedChannels.size()) - 1);
      }
    }
    saveFavoritesForPlaylist(playlist->id, state_.favoriteChannels);
    state_.message = tr("Removed favorite: ") + name;
    std::printf("[KBORE][FAVORITES] removed playlist=%s item=%s\n", playlist->id.c_str(), name.c_str());
    return true;
  }

  if (channel.name.empty()) {
    channel.name = "Untitled";
  }

  state_.favoriteChannels.push_back(channel);
  state_.favoriteIds.insert(channel.id);
  rebuildFavoritesNode();
  saveFavoritesForPlaylist(playlist->id, state_.favoriteChannels);
  state_.message = tr("Added favorite: ") + channel.name;
  std::printf("[KBORE][FAVORITES] added playlist=%s item=%s\n", playlist->id.c_str(), channel.name.c_str());
  return true;
}

bool App::selectedTypeIsFavorites() const {
  return state_.hasManifest && state_.selectedType == favoritesTypeIndex();
}

bool App::selectedTypeIsSearch() const {
  return usingNodeTree() && state_.selectedType == 1;
}

int App::favoritesTypeIndex() const {
  return usingNodeTree() ? 2 : 1;
}

int App::firstContentTypeIndex() const {
  return favoritesTypeIndex() + 1;
}

bool App::favoritesRootSelected() const {
  return usingNodeTree() && selectedTypeIsFavorites();
}

std::string App::breadcrumbText() const {
  if (!usingNodeTree()) {
    return "";
  }

  std::string out = activePlaylistName();
  const MediaNode *root = selectedRootNode();

  if (!root) {
    return out;
  }

  out += " > ";
  out += root->title.empty() ? root->name : root->title;

  const MediaNode *node = root;
  for (int index : state_.nodePath) {
    if (!node || node->children.empty()) {
      break;
    }

    int safeIndex = std::clamp(
      index,
      0,
      std::max(0, static_cast<int>(node->children.size()) - 1)
    );

    node = &node->children[static_cast<std::size_t>(safeIndex)];
    out += " > ";
    out += node->title.empty() ? node->name : node->title;
  }

  return out;
}

void App::normalizeIndexes() {
  auto types = visibleTypes();
  state_.selectedType = std::clamp(state_.selectedType, 0, std::max(0, static_cast<int>(types.size()) - 1));

  if (selectedTypeIsHome()) {
    if (state_.focus == FocusColumn::Categories || state_.focus == FocusColumn::Channels) state_.focus = FocusColumn::Types;
  } else if (state_.focus == FocusColumn::Home) {
    state_.focus = FocusColumn::Types;
  }
  // Moving back to the rail ends the visit that started on the Home.
  const bool onRail = state_.focus == FocusColumn::Types || state_.focus == FocusColumn::Playlist;
  if (onRail || state_.selectedType != home_.returnType) home_.returnType = -1;
  if (onRail || state_.selectedType != 0) home_.browsing = false;

  if (usingNodeTree()) {
    const MediaNode *root = selectedRootNode();

    if (!root) {
      state_.nodePath.clear();
      state_.selectedCategory = 0;
      state_.selectedChannel = 0;
      return;
    }

    // Clamp the stored path defensively, because different playlists may have
    // different tree depths and branch sizes.
    const MediaNode *node = root;
    std::vector<int> safePath;

    for (int index : state_.nodePath) {
      if (!node || node->children.empty()) {
        break;
      }

      int safeIndex = std::clamp(
        index,
        0,
        std::max(0, static_cast<int>(node->children.size()) - 1)
      );

      safePath.push_back(safeIndex);
      node = &node->children[static_cast<std::size_t>(safeIndex)];
    }

    state_.nodePath = safePath;

    const auto children = currentNodeChildren();
    if (currentNodeChildrenAreItems()) {
      state_.selectedCategory = 0;
    } else {
      state_.selectedCategory = std::clamp(
        state_.selectedCategory,
        0,
        std::max(0, static_cast<int>(children.size()) - 1)
      );
    }

    const auto preview = previewNodeChildren();
    state_.selectedChannel = std::clamp(
      state_.selectedChannel,
      0,
      std::max(0, static_cast<int>(preview.size()) - 1)
    );

    return;
  }

  int categories = static_cast<int>(visibleCategoriesForSelectedType().size());
  state_.selectedCategory = std::clamp(state_.selectedCategory, 0, std::max(0, categories - 1));
  state_.selectedChannel = std::clamp(state_.selectedChannel, 0, std::max(0, static_cast<int>(state_.loadedChannels.size()) - 1));
}


static int windowStart(int selected, int size, int maxRows) {
  if (size <= maxRows) return 0;
  int half = maxRows / 2;
  return std::max(0, std::min(selected - half, size - maxRows));
}

static int gridWindowStart(int selected, int size, int columns, int rows) {
  if (size <= 0 || columns <= 0 || rows <= 0) {
    return 0;
  }

  const int capacity = columns * rows;
  if (size <= capacity) {
    return 0;
  }

  const int selectedRow = std::max(0, selected) / columns;
  const int totalRows = (size + columns - 1) / columns;
  const int firstRow = std::max(0, std::min(selectedRow - rows / 2, totalRows - rows));
  return firstRow * columns;
}

void App::render() {
  // Bound decoded logo memory; safe here because no peek() pointer is held across frames.
  imageCache_.trim(240);
  updateStreamProbe();
  drainFinishedChannelLoads();
  drainFinishedNodeLoads();
  drainFinishedEpg();
  updateVodDetailsLoad();
  updateSearchLoad();
  if (state_.screen != ScreenId::Dashboard) {
    home_.dirty = true;  // Parental rules may change on the other screens.
  }
  gfx_.beginFrame();

  if (splashVisible_) {
    const long long elapsed = nowMs() - splashStartedAtMs_;

    if (elapsed < splashDurationMs_) {
      renderSplashGraphic();
      gfx_.present();
      return;
    }

    splashVisible_ = false;
  }

  switch (state_.screen) {
    case ScreenId::Dashboard: renderDashboardGraphic(); break;
    case ScreenId::AddPlaylist: renderSettingsGraphic(); break;
    case ScreenId::Player: renderPlayerGraphic(); break;
    case ScreenId::Settings: renderSettingsGraphic(); break;
    case ScreenId::Parental: renderParentalGraphic(); break;
    case ScreenId::Playlists: renderSettingsGraphic(); break;
  }

  if (state_.screen == ScreenId::Player && player_ && player_->nativeVideoActive()) {
    return;
  }

  gfx_.present();
}

void App::renderSplashGraphic() {
  gfx_.drawImageFile(
    "romfs:/logo/splash.png",
    0,
    0,
    Graphics::Width,
    Graphics::Height,
    true
  );
}

// Draws url aspect-fitted; false while it is not decoded yet (queued) or when it failed.
bool App::drawImageUrl(const std::string &url, int x, int y, int w, int h) {
  if (url.empty()) return false;
  const Bitmap *bitmap = imageCache_.peek(url);
  if (bitmap && bitmap->valid()) {
    const float scale = std::min(static_cast<float>(w) / bitmap->width, static_cast<float>(h) / bitmap->height);
    const int dw = std::max(1, static_cast<int>(bitmap->width * scale));
    const int dh = std::max(1, static_cast<int>(bitmap->height * scale));
    if (dw < w - 2 || dh < h - 2) gfx_.fillRoundRect(x, y, w, h, 10, rgb(17, 27, 49));
    gfx_.drawImage(*bitmap, x + (w - dw) / 2, y + (h - dh) / 2, dw, dh);
    return true;
  }
  // Queue logo decoding/download without blocking list navigation (no-op once failed).
  imageCache_.request(url);
  return false;
}

void App::drawLogoOrFallback(const Channel &channel, int x, int y, int w, int h, bool folder, const std::string &fallbackLogo) {
  if (drawImageUrl(channel.logo, x, y, w, h)) {
    return;
  }
  const bool ownImageUnavailable = channel.logo.empty() || imageCache_.hasFailed(channel.logo);
  if (ownImageUnavailable && fallbackLogo != channel.logo && drawImageUrl(fallbackLogo, x, y, w, h)) {
    return;
  }

  // Placeholder tile with the type (or folder) icon.
  gfx_.fillRoundRect(x, y, w, h, 10, rgb(22, 33, 58));
  const int icon = std::min(std::min(w, h) / 2, 28);
  gfx_.drawIcon(folder && channel.logo.empty() ? "folder" : dashTypeIcon(channel.type),
    x + (w - icon) / 2, y + (h - icon) / 2, icon, rgb(159, 179, 217));
}

// Cards share the settings look: solid rounded fill, accent border + halo when focused, a
// quieter border when selected in a column without focus.
void App::drawCard(int x, int y, int w, int h, int radius, bool selected, bool focused) {
  if (focused) {
    gfx_.fillRoundRect(x - 4, y - 4, w + 8, h + 8, radius + 4, rgba(0, 191, 255, 30));
    gfx_.fillRoundRect(x, y, w, h, radius, kSetRowFocus);
    gfx_.strokeRoundRect(x, y, w, h, radius, kSetAccent, 2);
  } else if (selected) {
    gfx_.fillRoundRect(x, y, w, h, radius, kSetSelected);
    gfx_.strokeRoundRect(x, y, w, h, radius, kSetSelectedBorder, 1);
  } else {
    gfx_.fillRoundRect(x, y, w, h, radius, kSetRow);
  }
}

void App::drawProgress(const Channel &ch, int x, int y, int w) {
  float progress = 0.0f;
  if (!epgProgressForChannel(ch, progress)) return;
  gfx_.fillRoundRect(x, y, w, 4, 2, rgb(30, 53, 86));
  gfx_.fillRoundRect(x, y, std::max(4, static_cast<int>(w * progress)), 4, 2, kSetAccent);
}

// Details of the selected item under the columns. detailsChannel: whose synopsis to show when it is
// not the item itself (an episode's series); null for the item.
void App::renderInfoStrip(const Channel *selectedChannel, const Channel *detailsChannel, const std::string &inheritedLogo, const std::string &position) {
  const Color text = kSetText;
  const Color textSoft = kSetSoft;
  const Color muted = kSetMuted;
  const std::string provider = providerLabel(state_.hasManifest ? state_.manifest.provider : Provider::Local);

  gfx_.fillRoundRect(kDashRailX, kDashInfoY, kDashChanX + kDashChanW - kDashRailX, kDashInfoH, 18, kSetPanel);
  gfx_.strokeRoundRect(kDashRailX, kDashInfoY, kDashChanX + kDashChanW - kDashRailX, kDashInfoH, 18, kSetPanelBorder, 1);
  if (selectedChannel) {
    const Channel &resolvedDetailsChannel = detailsChannel ? *detailsChannel : *selectedChannel;
    const bool detailsApplies = isVodType(resolvedDetailsChannel.type);
    const std::string detailsKey = detailsApplies
      ? vodDetailsKeyForChannel(resolvedDetailsChannel)
      : std::string();
    if (detailsApplies && detailsKey != state_.currentVodDetailsKey) {
      // One request runs at a time: while busy, ask again on the next frames instead of dropping it.
      if (!vodDetailsBusy()) state_.currentVodDetailsKey = detailsKey;
      if (state_.currentVodDetailsKey == detailsKey) requestVodDetailsForChannel(resolvedDetailsChannel);
    } else if (!detailsApplies) {
      state_.currentVodDetailsKey.clear();
    }
    const VodDetails *details = detailsApplies
      ? cachedVodDetailsForChannel(resolvedDetailsChannel)
      : nullptr;
    Channel displayChannel = resolvedDetailsChannel;
    if (details && !details->posterUrl.empty()) {
      displayChannel.logo = details->posterUrl;
    }

    drawLogoOrFallback(displayChannel, kDashRailX + 16, kDashInfoY + 11, 96, 56, false, inheritedLogo);
    const std::string footerTitle = details && !details->title.empty()
      ? details->title
      : resolvedDetailsChannel.name;
    const int infoX = kDashRailX + 128;
    gfx_.drawTextSize(Graphics::fitText(footerTitle, 60), infoX, kDashInfoY + 12, 17, text, true);

    std::string line1;
    std::string line2;
    if (selectedChannel->type == StreamType::Live) {
      const std::string nowNext = epgNowNextLine(*selectedChannel);
      const std::size_t newline = nowNext.find('\n');
      line1 = newline == std::string::npos ? nowNext : nowNext.substr(0, newline);
      line2 = newline == std::string::npos ? "" : nowNext.substr(newline + 1);
    } else if (details && (!details->description.empty() || !details->releaseDate.empty())) {
      line1 = details->releaseDate.empty() ? "" : formatReleaseDate(details->releaseDate);
      line2 = details->description.empty() ? tr("No description available.") : details->description;
      if (line1.empty()) { line1 = line2; line2.clear(); }
    } else if (!detailsKey.empty() && state_.vodDetailsAttemptedKeys.count(detailsKey) && !details && vodDetailsBusy()) {
      line1 = tr("Loading details...");
    } else {
      line1 = std::string(resolvedDetailsChannel.type == StreamType::Movies ? tr("Movie") :
        (resolvedDetailsChannel.type == StreamType::Series ? tr("Series") : tr("Item"))) +
        (resolvedDetailsChannel.group.empty() ? "" : " - " + resolvedDetailsChannel.group);
    }
    const std::string line1Fit = Graphics::fitText(line1, 70);
    gfx_.drawTextSize(line1Fit, infoX, kDashInfoY + 38, 14, textSoft, false);
    if (selectedChannel->type == StreamType::Live) {
      drawProgress(*selectedChannel, infoX + gfx_.textWidthSize(line1Fit, 14) + 14, kDashInfoY + 46, 140);
    }
    if (!line2.empty()) {
      gfx_.drawTextSize(Graphics::fitText(line2, 96), infoX, kDashInfoY + 56, 13, muted, false);
    }

    if (!position.empty()) {
      gfx_.drawTextSize(position, kDashChanX + kDashChanW - 20 - gfx_.textWidthSize(position, 14), kDashInfoY + 30, 14, muted, false);
    }
  } else if (state_.hasManifest) {
    gfx_.drawTextSize(Graphics::fitText(state_.manifest.name, 40), kDashRailX + 24, kDashInfoY + 16, 18, text, true);
    gfx_.drawTextSize(provider, kDashRailX + 24, kDashInfoY + 44, 14, muted, false);
  } else {
    gfx_.drawTextSize(tr("No playlist yet"), kDashRailX + 24, kDashInfoY + 16, 18, text, true);
    gfx_.drawTextSize(controlText(tr("Press + to open Settings and add an M3U playlist or Xtream account."), '+'), kDashRailX + 24, kDashInfoY + 44, 14, muted, false);
  }
}

void App::renderDashboard() {
  renderDashboardGraphic();
}

void App::renderDashboardGraphic() {
  normalizeIndexes();

  auto types = visibleTypes();
  std::vector<Category> categories;
  bool categoriesFromNodes = false;  // rows come from nodeChildren instead of `categories`
  const TypeGroup *type = selectedTypeGroup();

  std::vector<const MediaNode *> nodeChildren;
  std::vector<const MediaNode *> nodePreview;
  Channel selectedNodeChannel;
  Channel selectedNodeDetailsChannel;
  bool hasSelectedNodeChannel = false;
  bool hasSelectedNodeDetailsChannel = false;

  if (usingNodeTree()) {
    nodeChildren = currentNodeChildren();
    nodePreview = previewNodeChildren();

    if (currentNodeChildrenAreItems()) {
      const MediaNode *parent = currentNodeParent();

      if (parent) {
        Category category;
        category.id = parent->id;
        category.name = parent->title.empty() ? parent->name : parent->title;
        category.totalChannels = nodeCount(*parent);
        category.type = streamTypeFromString(parent->type);
        categories.push_back(category);
      }
    } else {
      // Folders: rows are built on demand for the visible window only (see categoryAt below).
      // Building a Category (string copies) for every child each frame lagged 10k-item folders.
      categoriesFromNodes = true;
    }

    const MediaNode *previewNode = selectedPreviewNode();
    if (previewNode && (previewNode->playable || !previewNode->url.empty())) {
      selectedNodeChannel = channelFromNode(*previewNode);
      hasSelectedNodeChannel = true;

      const MediaNode *parent = currentNodeParent();
      if (parent && currentNodeChildrenAreItems() && streamTypeFromString(parent->type) == StreamType::Series) {
        selectedNodeDetailsChannel = channelFromNode(*parent);
        selectedNodeDetailsChannel.type = StreamType::Series;
        hasSelectedNodeDetailsChannel = true;
      }
    }
  } else if (type) {
    categories = visibleCategoriesForSelectedType();
  }

  const Channel *selectedChannel = hasSelectedNodeChannel
    ? &selectedNodeChannel
    : selectedChannelPtr();
  const Channel *detailsChannel = hasSelectedNodeDetailsChannel
    ? &selectedNodeDetailsChannel
    : selectedChannel;

  const Category *selectedCategory = selectedCategoryPtr();
  const std::string provider = providerLabel(state_.hasManifest ? state_.manifest.provider : Provider::Local);

  const int listVisibleRows = kDashListRows;
  const int gridColumns = kDashGridColumns;
  const int gridRows = kDashGridRows;
  const int visibleItemCapacity = state_.channelGridView ? gridColumns * gridRows : listVisibleRows;
  std::string footerUnit = tr("CHANNELS");
  int dashboardItemLoaded = static_cast<int>(state_.loadedChannels.size());
  int dashboardItemTotal = state_.loadedTotal;
  int dashboardPage = std::max(1, state_.loadedPage);
  int dashboardTotalPages = std::max(1, state_.loadedTotalPages);

  if (usingNodeTree()) {
    dashboardItemLoaded = static_cast<int>(nodePreview.size());
    dashboardItemTotal = dashboardItemLoaded;
    footerUnit = tr("ITEMS");

    if (currentNodeChildrenAreItems()) {
      const MediaNode *parent = currentNodeParent();
      if (parent) {
        dashboardItemTotal = std::max(dashboardItemTotal, nodeCount(*parent));
      }
    } else if (const MediaNode *selectedNode = selectedCurrentNode()) {
      dashboardItemTotal = std::max(dashboardItemTotal, nodeCount(*selectedNode));
    }

    const int totalForPages = std::max(dashboardItemTotal, dashboardItemLoaded);
    dashboardTotalPages = std::max(1, (totalForPages + visibleItemCapacity - 1) / visibleItemCapacity);
    dashboardPage = totalForPages <= 0
      ? 1
      : std::clamp((state_.selectedChannel / visibleItemCapacity) + 1, 1, dashboardTotalPages);
  } else {
    if (dashboardItemTotal <= 0) {
      if (selectedCategory) {
        dashboardItemTotal = selectedCategory->totalChannels;
      } else if (type) {
        dashboardItemTotal = type->totalChannels;
      }
    }

    if (type && type->id != StreamType::Live) {
      footerUnit = tr("ITEMS");
    }
  }

  const Color text = kSetText;
  const Color textSoft = kSetSoft;
  const Color muted = kSetMuted;
  const Color accent = kSetAccent;

  // Logos and covers keep their aspect ratio inside the slot (posters are 2:3, channel logos
  // vary); folders without their own image (seasons, plain groups) show a folder icon.
  // Nearest image up the open path (season -> series -> category): episodes without an image of
  // their own, or whose image fails to load, show their series' cover instead.
  std::string inheritedLogo;
  if (usingNodeTree()) {
    const MediaNode *node = selectedRootNode();
    if (node && !node->logo.empty()) inheritedLogo = node->logo;
    for (int index : state_.nodePath) {
      if (!node || node->children.empty()) break;
      const int safeIndex = std::clamp(index, 0, static_cast<int>(node->children.size()) - 1);
      node = &node->children[static_cast<std::size_t>(safeIndex)];
      if (!node->logo.empty()) inheritedLogo = node->logo;
    }
    if (!currentNodeChildrenAreItems()) {
      if (const MediaNode *selected = selectedCurrentNode(); selected && !selected->logo.empty()) inheritedLogo = selected->logo;
    }
  }

  auto drawPanel = [&](int x, int w) {
    const int h = selectedTypeIsHome() ? kDashHomeBodyH : kDashBodyH;
    gfx_.fillRoundRect(x, kDashBodyY, w, h, 20, kSetPanel);
    gfx_.strokeRoundRect(x, kDashBodyY, w, h, 20, kSetPanelBorder, 1);
  };

  gfx_.fillRect(0, 0, Graphics::Width, Graphics::Height, rgb(6, 10, 20));

  // Header -----------------------------------------------------------------
  gfx_.drawImageFileCentered("romfs:/logo/logo-horizontal.png", kDashRailX, 18, 150, 48);

  const bool playlistFocused = state_.focus == FocusColumn::Playlist;
  drawCard(kDashPlaylistX, kDashPlaylistY, kDashPlaylistW, kDashPlaylistH, 14, false, playlistFocused);
  if (!playlistFocused) {
    gfx_.strokeRoundRect(kDashPlaylistX, kDashPlaylistY, kDashPlaylistW, kDashPlaylistH, 14, rgb(31, 43, 69), 1);
  }
  gfx_.drawIcon("playlist", kDashPlaylistX + 12, kDashPlaylistY + 12, 20, accent);
  const std::string playlistName = Graphics::fitText(activePlaylistName(), 20);
  gfx_.drawTextSize(playlistName, kDashPlaylistX + 42, kDashPlaylistY + 11, 16, text, true);
  if (state_.hasManifest) {
    gfx_.drawTextSize(provider, kDashPlaylistX + 50 + gfx_.textWidthSize(playlistName, 16, true), kDashPlaylistY + 14, 13, muted, false);
  }
  gfx_.drawIcon("chevron-down", kDashPlaylistX + kDashPlaylistW - 30, kDashPlaylistY + 13, 18, muted);

  const std::string clock = formatSystemClockTime();
  const int clockW = gfx_.textWidthSize(clock, 22, true);
  gfx_.drawTextSize(clock, kDashSettingsX - 16 - clockW, 29, 22, text, true);
  const int onlineW = gfx_.textWidthSize(tr("Online"), 16, false);
  const int onlineX = kDashSettingsX - 16 - clockW - 18 - onlineW;
  gfx_.drawTextSize(tr("Online"), onlineX, 34, 16, muted, false);
  gfx_.fillCircle(onlineX - 12, 45, 5, rgb(52, 211, 153));
  gfx_.fillCircle(kDashSettingsX + kDashSettingsSize / 2, kDashSettingsY + kDashSettingsSize / 2, kDashSettingsSize / 2, kSetPanel);
  gfx_.drawIcon("settings", kDashSettingsX + 11, kDashSettingsY + 11, 22, rgb(220, 228, 245));

  // Content type rail --------------------------------------------------------
  drawPanel(kDashRailX, kDashRailW);
  const int typeStart = windowStart(state_.selectedType, static_cast<int>(types.size()), kDashTypeRows);
  for (int row = 0; row < kDashTypeRows; ++row) {
    const int index = typeStart + row;
    if (index >= static_cast<int>(types.size())) break;
    const auto &t = types[static_cast<std::size_t>(index)];
    const bool selected = index == state_.selectedType;
    const bool focused = selected && state_.focus == FocusColumn::Types;
    const int x = kDashRailX + 12;
    const int y = kDashRailRowsY + row * kDashRailRowPitch;
    const int w = kDashRailW - 24;
    if (selected || focused) drawCard(x, y, w, kDashRailRowH, 14, selected, focused);

    const Color base = typeColor(toString(t.id));
    gfx_.fillRoundRect(x + 12, y + 11, 34, 34, 10, selected ? base : rgba(base.r, base.g, base.b, 70));
    gfx_.drawIcon(dashTypeIcon(t.id), x + 19, y + 18, 20, selected ? text : lighten(base, 90));
    gfx_.drawTextSize(Graphics::fitText(tr(t.label), 13), x + 58, y + 16, 17, selected ? text : textSoft, selected);
    if (t.totalChannels > 0) {
      const std::string count = std::to_string(t.totalChannels);
      gfx_.drawTextSize(count, x + w - 12 - gfx_.textWidthSize(count, 13, selected), y + 20, 13, selected ? textSoft : muted, selected);
    }
  }

  if (selectedTypeIsHome()) {
    renderHome();
    if (state_.loading) {
      renderLoadingOverlay(state_.loadingMessage.empty() ? tr("Loading") : state_.loadingMessage);
    }
    return;
  }

  // Categories ---------------------------------------------------------------
  drawPanel(kDashCatX, kDashCatW);
  std::string categoriesTitle = tr("Categories");
  std::string categoriesSubtitle = type ? tr(type->label) : std::string();
  if (usingNodeTree()) {
    if (const MediaNode *parent = currentNodeParent()) {
      const std::string parentName = parent->title.empty() ? parent->name : parent->title;
      if (!state_.nodePath.empty()) {
        categoriesTitle = Graphics::fitText(tr(parentName), 20);
        categoriesSubtitle.clear();
      } else {
        categoriesSubtitle = tr(parentName);
      }
    }
    if (selectedTypeIsSearch() && state_.nodePath.empty() && !state_.searchQuery.empty()) {
      categoriesSubtitle = "\"" + state_.searchQuery + "\"";
    }
  }

  const int categoryTotal = categoriesFromNodes ? static_cast<int>(nodeChildren.size()) : static_cast<int>(categories.size());
  auto categoryAt = [&](int index) -> Category {
    if (!categoriesFromNodes) {
      return categories[static_cast<std::size_t>(index)];
    }
    Category category;
    if (const MediaNode *node = nodeChildren[static_cast<std::size_t>(index)]) {
      category.id = node->id;
      category.name = node->title.empty() ? node->name : node->title;
      category.totalChannels = nodeCount(*node);
      category.type = streamTypeFromString(node->type);
    }
    return category;
  };
  gfx_.drawTextSize(categoriesTitle, kDashCatX + 20, kDashBodyY + 16, 18, text, true);
  {
    std::string meta = categoriesSubtitle;
    if (categoryTotal > 0) meta += (meta.empty() ? "" : " - ") + std::to_string(categoryTotal);
    meta = Graphics::fitText(meta, 20);
    gfx_.drawTextSize(meta, kDashCatX + kDashCatW - 20 - gfx_.textWidthSize(meta, 13), kDashBodyY + 21, 13, muted, false);
  }

  // Word-wrapped paragraph; returns the y below the last line.
  auto drawWrapped = [&](const std::string &value, int x, int y, int maxW, int size, Color color, bool bold) {
    std::string line;
    std::size_t pos = 0;
    const std::string textValue = Graphics::fitText(value, 400);
    while (pos <= textValue.size()) {
      std::size_t next = textValue.find(' ', pos);
      if (next == std::string::npos) next = textValue.size();
      const std::string word = textValue.substr(pos, next - pos);
      const std::string candidate = line.empty() ? word : line + " " + word;
      if (!line.empty() && gfx_.textWidthSize(candidate, size, bold) > maxW) {
        gfx_.drawTextSize(line, x, y, size, color, bold);
        y += size + 8;
        line = word;
      } else {
        line = candidate;
      }
      pos = next + 1;
    }
    if (!line.empty()) {
      gfx_.drawTextSize(line, x, y, size, color, bold);
      y += size + 8;
    }
    return y;
  };

  if (selectedTypeIsSearch() && categoryTotal == 0) {
    const int x = kDashCatX + 24;
    const int maxW = kDashCatW - 48;
    int y = kDashRowsY + 18;
    gfx_.fillRoundRect(x, y, 52, 52, 16, kSetRowFocus);
    gfx_.drawIcon("search", x + 14, y + 14, 24, accent);
    y += 72;
    if (state_.searchLoading) {
      y = drawWrapped(tr("Searching..."), x, y, maxW, 18, text, true);
      drawWrapped("\"" + state_.searchQuery + "\"", x, y + 4, maxW, 14, muted, false);
    } else if (state_.searchQuery.empty()) {
      y = drawWrapped(tr("Search"), x, y, maxW, 18, text, true);
      y = drawWrapped(tr("Find channels, movies and series in this playlist."), x, y + 4, maxW, 14, muted, false);
      drawWrapped(controlText(tr("Press A to type a search."), 'A'), x, y + 10, maxW, 14, textSoft, true);
    } else {
      y = drawWrapped(std::string(tr("No results for ")) + "\"" + state_.searchQuery + "\"", x, y, maxW, 18, text, true);
      drawWrapped(controlText(tr("Press A to search again."), 'A'), x, y + 6, maxW, 14, textSoft, true);
    }
  }

  const int catStart = windowStart(state_.selectedCategory, categoryTotal, kDashCatRows);
  for (int i = 0; i < kDashCatRows; ++i) {
    const int index = catStart + i;
    if (index >= categoryTotal) break;
    const Category c = categoryAt(index);
    const bool selected = index == state_.selectedCategory;
    const bool focused = selected && state_.focus == FocusColumn::Categories;
    const int x = kDashCatX + 12;
    const int y = kDashRowsY + i * kDashCatRowPitch;
    const int w = kDashCatW - 24;
    drawCard(x, y, w, kDashCatRowH, 12, selected, focused);
    gfx_.drawTextSize(Graphics::fitText(tr(c.name), 26), x + 14, y + 11, 16, selected ? text : textSoft, selected);
    const std::string count = std::to_string(c.totalChannels);
    gfx_.drawTextSize(count, x + w - 14 - gfx_.textWidthSize(count, 13, selected), y + 13, 13, selected ? textSoft : muted, selected);
  }
  if (categoryTotal > kDashCatRows) {
    const int trackH = kDashCatRows * kDashCatRowPitch - (kDashCatRowPitch - kDashCatRowH);
    const int thumbH = std::max(20, trackH * kDashCatRows / categoryTotal);
    const int thumbY = kDashRowsY + (trackH - thumbH) * catStart / std::max(1, categoryTotal - kDashCatRows);
    gfx_.fillRoundRect(kDashCatX + kDashCatW - 8, kDashRowsY, 3, trackH, 1, rgb(22, 33, 58));
    gfx_.fillRoundRect(kDashCatX + kDashCatW - 8, thumbY, 3, thumbH, 1, rgb(59, 76, 112));
  }

  // Channels / items ---------------------------------------------------------
  drawPanel(kDashChanX, kDashChanW);
  std::string channelsTitle = tr("Channels");
  if (usingNodeTree()) {
    if (currentNodeChildrenAreItems()) {
      if (const MediaNode *parent = currentNodeParent()) channelsTitle = parent->title.empty() ? parent->name : parent->title;
    } else if (const MediaNode *node = selectedCurrentNode()) {
      channelsTitle = node->title.empty() ? node->name : node->title;
    }
  } else if (selectedCategory) {
    channelsTitle = selectedCategory->name;
  }
  std::string unit = footerUnit;
  for (char &c : unit) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
  const std::string channelsMeta = std::to_string(dashboardItemTotal) + " " + unit;
  const std::string channelsTitleFit = Graphics::fitText(tr(channelsTitle), 30);
  gfx_.drawTextSize(channelsTitleFit, kDashChanX + 20, kDashBodyY + 16, 18, text, true);
  gfx_.drawTextSize(channelsMeta, kDashChanX + 30 + gfx_.textWidthSize(channelsTitleFit, 18, true), kDashBodyY + 21, 13, muted, false);

  // List / grid toggle (X).
  {
    const int tx = kDashChanX + kDashChanW - 20 - 80;
    const int ty = kDashBodyY + 12;
    gfx_.fillRoundRect(tx, ty, 80, 34, 12, kSetRow);
    gfx_.strokeRoundRect(tx, ty, 80, 34, 12, rgb(31, 43, 69), 1);
    gfx_.fillRoundRect(state_.channelGridView ? tx + 42 : tx + 4, ty + 3, 34, 28, 9, kSetSelected);
    gfx_.drawIcon("layout-list", tx + 12, ty + 8, 18, state_.channelGridView ? muted : accent);
    gfx_.drawIcon("layout-grid", tx + 50, ty + 8, 18, state_.channelGridView ? accent : muted);
  }

  const bool channelPanelLoading =
    state_.channelListLoading &&
    !state_.loadedCategoryKey.empty() &&
    state_.channelListLoadingKey == state_.loadedCategoryKey;

  struct ItemView {
    Channel channel;
    std::string name;
    std::string quality;
    std::string subtitle;
    bool folder = false;
    bool favorite = false;
    bool live = false;
    bool poster = false;  // movies/series: portrait cover art, no guide data
  };
  auto makeItemView = [&](const Channel &ch, bool folder, int childCount, bool playable) {
    ItemView view;
    view.channel = ch;
    view.folder = folder;
    view.name = splitQualityTag(ch.name, view.quality);
    view.live = ch.type == StreamType::Live && !folder;
    view.poster = ch.type == StreamType::Movies || ch.type == StreamType::Series;
    if (folder && childCount <= 0) {
      // Not opened yet (e.g. a series from Search or Favorites): the size is unknown.
      view.subtitle = ch.type == StreamType::Series ? tr("Series") : tr("Folder");
    } else if (folder) {
      view.subtitle = tr("Folder - ") + std::to_string(childCount) + tr(" items");
    } else if (!playable) {
      view.subtitle = tr("Empty");
    } else if (ch.type == StreamType::Live) {
      const std::string epg = epgLineForChannel(ch);
      view.subtitle = (epg == tr("EPG not loaded") || epg == tr("EPG unavailable")) ? tr("No guide data") : tr("Now - ") + epg;
    }
    view.favorite = !folder && isFavorite(ch);
    return view;
  };

  auto drawQualityChip = [&](const std::string &quality, int x, int y) -> int {
    if (quality.empty()) return 0;
    const int w = gfx_.textWidthSize(quality, 11, true) + 12;
    const bool high = quality != "SD";
    gfx_.fillRoundRect(x, y, w, 18, 6, high ? rgb(18, 48, 90) : rgb(26, 36, 64));
    gfx_.drawTextSize(quality, x + 6, y + 2, 11, high ? rgb(165, 216, 255) : textSoft, true);
    return w;
  };

  const bool channelsFocused = state_.focus == FocusColumn::Channels;
  auto drawListRow = [&](const ItemView &view, int index, int y, bool selected) {
    const bool focused = selected && channelsFocused;
    const int x = kDashChanX + 14;
    const int w = kDashChanW - 28;
    drawCard(x, y, w, kDashChanRowH, 14, false, focused);
    if (selected && !focused) gfx_.strokeRoundRect(x, y, w, kDashChanRowH, 14, kSetSelectedBorder, 1);

    char number[12];
    std::snprintf(number, sizeof(number), "%03d", index + 1);
    gfx_.drawTextSize(number, x + 10, y + 22, 13, focused ? rgb(185, 198, 224) : rgb(127, 141, 176), false);
    if (view.poster) {
      drawLogoOrFallback(view.channel, x + 50, y + 6, 54, 50, view.folder, inheritedLogo);
    } else {
      drawLogoOrFallback(view.channel, x + 50, y + 11, 54, 40, view.folder, inheritedLogo);
    }

    const int textX = x + 118;
    const std::string name = Graphics::fitText(view.name, 34);
    gfx_.drawTextSize(name, textX, y + 9, 16, text, focused);
    drawQualityChip(view.quality, textX + gfx_.textWidthSize(name, 16, focused) + 8, y + 12);
    const std::string subtitle = Graphics::fitText(view.subtitle, 52);
    gfx_.drawTextSize(subtitle, textX, y + 35, 13, focused ? rgb(185, 198, 224) : muted, false);
    if (focused && view.live) {
      drawProgress(view.channel, textX + gfx_.textWidthSize(subtitle, 13) + 12, y + 42, 120);
    }
    if (view.favorite) {
      gfx_.drawIcon("heart-filled", x + w - 34, y + 21, 20, rgb(244, 114, 182));
    } else if (view.folder) {
      gfx_.drawIcon("chevron-right", x + w - 36, y + 19, 24, muted);
    }
  };

  auto drawGridCard = [&](const ItemView &view, int x, int y, bool selected) {
    const bool focused = selected && channelsFocused;
    drawCard(x, y, kDashGridCardW, kDashGridCardH, 16, false, focused);
    if (selected && !focused) gfx_.strokeRoundRect(x, y, kDashGridCardW, kDashGridCardH, 16, kSetSelectedBorder, 1);
    if (view.poster) {
      // Cover art takes the full card height; title wraps to two lines beside it.
      constexpr int kPad = 10;
      const int posterH = kDashGridCardH - kPad * 2;
      const int posterW = posterH * 2 / 3;
      drawLogoOrFallback(view.channel, x + kPad, y + kPad, posterW, posterH, view.folder, inheritedLogo);
      const int textX = x + kPad + posterW + 14;
      const int textW = x + kDashGridCardW - 40 - textX;
      std::string line1, line2;
      {
        const std::string rest = Graphics::fitText(view.name, 200);
        std::size_t pos = 0;
        while (pos < rest.size()) {
          std::size_t next = rest.find(' ', pos);
          if (next == std::string::npos) next = rest.size();
          const std::string candidate = line1.empty() ? rest.substr(pos, next - pos) : line1 + " " + rest.substr(pos, next - pos);
          if (!line1.empty() && gfx_.textWidthSize(candidate, 16, focused) > textW) break;
          line1 = candidate;
          pos = next + 1;
        }
        if (pos < rest.size()) {
          line2 = rest.substr(pos);
          while (line2.size() > 1 && gfx_.textWidthSize(line2 + "...", 16, focused) > textW) {
            line2.pop_back();
            while (!line2.empty() && (static_cast<unsigned char>(line2.back()) & 0xC0) == 0x80) line2.pop_back();
            if (!line2.empty() && (static_cast<unsigned char>(line2.back()) & 0xC0) == 0xC0) line2.pop_back();
          }
          if (line2 != rest.substr(pos)) line2 += "...";
        }
        while (line1.size() > 1 && gfx_.textWidthSize(line1, 16, focused) > textW) line1 = Graphics::fitText(line1, static_cast<int>(line1.size()) - 2);
      }
      gfx_.drawTextSize(line1, textX, y + 14, 16, text, focused);
      int nextY = y + 36;
      if (!line2.empty()) {
        gfx_.drawTextSize(line2, textX, nextY, 16, text, focused);
        nextY += 24;
      }
      if (!view.quality.empty()) drawQualityChip(view.quality, textX, nextY + 2);
      const std::string subtitle = Graphics::fitText(view.subtitle, 24);
      gfx_.drawTextSize(subtitle, textX, y + kDashGridCardH - 30, 13, focused ? rgb(185, 198, 224) : muted, false);
      if (view.favorite) gfx_.drawIcon("heart-filled", x + kDashGridCardW - 34, y + 14, 20, rgb(244, 114, 182));
      return;
    }
    drawLogoOrFallback(view.channel, x + 14, y + 14, 80, 56, view.folder, inheritedLogo);
    const std::string name = Graphics::fitText(view.name, 18);
    gfx_.drawTextSize(name, x + 106, y + 16, 16, text, focused);
    drawQualityChip(view.quality, x + 106, y + 44);
    const std::string subtitle = Graphics::fitText(view.subtitle, 40);
    gfx_.drawTextSize(subtitle, x + 14, y + 82, 13, focused ? rgb(185, 198, 224) : muted, false);
    if (focused && view.live) drawProgress(view.channel, x + 14, y + 106, kDashGridCardW - 28);
    if (view.favorite) gfx_.drawIcon("heart-filled", x + kDashGridCardW - 34, y + 14, 20, rgb(244, 114, 182));
  };

  const int itemCount = usingNodeTree() ? static_cast<int>(nodePreview.size()) : static_cast<int>(state_.loadedChannels.size());
  auto itemViewAt = [&](int index) -> ItemView {
    if (usingNodeTree()) {
      const MediaNode *node = nodePreview[static_cast<std::size_t>(index)];
      const bool folder = nodeCanHaveChildren(*node);
      ItemView view = makeItemView(channelFromNode(*node), folder, nodeCount(*node), node->playable || !node->url.empty());
      view.favorite = isFavoriteNode(*node);
      return view;
    }
    return makeItemView(state_.loadedChannels[static_cast<std::size_t>(index)], false, 0, true);
  };

  if (state_.channelGridView) {
    const int start = gridWindowStart(state_.selectedChannel, itemCount, kDashGridColumns, kDashGridRows);
    for (int row = 0; row < kDashGridRows; ++row) {
      for (int col = 0; col < kDashGridColumns; ++col) {
        const int index = start + row * kDashGridColumns + col;
        if (index >= itemCount) break;
        if (usingNodeTree() && !nodePreview[static_cast<std::size_t>(index)]) continue;
        drawGridCard(itemViewAt(index),
          kDashChanX + 14 + col * (kDashGridCardW + kDashGridGap),
          kDashRowsY + row * (kDashGridCardH + kDashGridGap),
          index == state_.selectedChannel);
      }
    }
  } else {
    const int start = windowStart(state_.selectedChannel, itemCount, kDashListRows);
    for (int i = 0; i < kDashListRows; ++i) {
      const int index = start + i;
      if (index >= itemCount) break;
      if (usingNodeTree() && !nodePreview[static_cast<std::size_t>(index)]) continue;
      drawListRow(itemViewAt(index), index, kDashRowsY + i * kDashChanRowPitch, index == state_.selectedChannel);
    }
  }

  if (itemCount == 0 && !(selectedTypeIsSearch() && categoryTotal == 0)) {
    gfx_.drawTextSize(usingNodeTree() ? tr("Select a folder or item") : tr("Select a category"), kDashChanX + 40, kDashBodyY + 190, 20, textSoft, true);
    gfx_.drawTextSize(controlText(tr("Press A to open it"), 'A'), kDashChanX + 40, kDashBodyY + 222, 15, muted, false);
  }

  const bool itemListLoading = (state_.channelListLoading && (usingNodeTree() || channelPanelLoading)) || state_.searchLoading;
  if (itemListLoading) {
    const char spinnerChars[4] = {'|', '/', '-', '\\'};
    std::string spinner(1, spinnerChars[static_cast<int>((nowMs() / 140) % 4)]);
    const int badgeW = 170;
    const int badgeX = kDashChanX + kDashChanW - badgeW - 20;
    const int badgeY = kDashBodyY + kDashBodyH - 34 - 14;
    gfx_.fillRoundRect(badgeX, badgeY, badgeW, 34, 17, rgb(17, 27, 49));
    gfx_.strokeRoundRect(badgeX, badgeY, badgeW, 34, 17, rgba(0, 191, 255, 115), 1);
    gfx_.drawTextSize(spinner, badgeX + 16, badgeY + 7, 16, accent, true);
    gfx_.drawTextSize(state_.searchLoading ? tr("Searching...") : tr("Loading items"), badgeX + 40, badgeY + 8, 14, text, true);
  }

  std::string position;
  if (dashboardItemTotal > 0 && state_.focus == FocusColumn::Channels) {
    position = std::to_string(state_.selectedChannel + 1) + tr(" of ") + std::to_string(dashboardItemTotal);
  }
  renderInfoStrip(selectedChannel, detailsChannel, inheritedLogo, position);

  // Controller hints ----------------------------------------------------------
  std::vector<std::pair<std::string, std::string>> hints;
  switch (state_.focus) {
    case FocusColumn::Playlist:
      hints = {{"A", tr("Switch playlist")}, {"+", tr("Settings")}};
      break;
    case FocusColumn::Home:  // normalizeIndexes() keeps this focus on the Home only
    case FocusColumn::Types:
      hints = {{"A", selectedTypeIsSearch() ? tr("Search") : tr("Open")}, {"+", tr("Settings")}};
      break;
    case FocusColumn::Categories:
      hints = {{"A", tr("Open")}, {"+", tr("Settings")}};
      if (usingNodeTree() && !state_.nodePath.empty()) hints.push_back({"B", tr("Back")});
      break;
    case FocusColumn::Channels: {
      bool folderFocused = false;
      bool favoritable = !usingNodeTree();
      if (usingNodeTree() && state_.selectedChannel >= 0 && state_.selectedChannel < itemCount) {
        if (const MediaNode *node = nodePreview[static_cast<std::size_t>(state_.selectedChannel)]) {
          folderFocused = nodeCanHaveChildren(*node);
          favoritable = canFavoriteNode(*node);
        }
      }
      hints = {{"A", folderFocused ? tr("Open") : tr("Watch")}};
      if (favoritable) hints.push_back({"Y", tr("Favorite")});
      hints.push_back({"X", state_.channelGridView ? tr("List view") : tr("Grid view")});
      hints.push_back({"LRS", tr("Skip 10")});
      hints.push_back({"+", tr("Settings")});
      hints.push_back({"B", tr("Back")});
      break;
    }
  }
  renderFooterHints(hints, "", kDashFooterY);

  if (state_.loading) {
    renderLoadingOverlay(state_.loadingMessage.empty() ? tr("Loading") : state_.loadingMessage);
  }
}


void App::renderLoadingOverlay(const std::string &message) {
  const Color text = rgb(248, 250, 252);
  const Color muted = rgb(148, 163, 184);
  const Color blue = rgb(0, 191, 255);

  gfx_.fillRoundRect(
    0,
    0,
    Graphics::Width,
    Graphics::Height,
    0,
    rgba(2, 6, 18, 180)
  );

  const int cx = Graphics::Width / 2;
  const int cy = Graphics::Height / 2 - 18;

  const char spinnerChars[4] = {'|', '/', '-', '\\'};
  const int index = static_cast<int>((nowMs() / 140) % 4);
  std::string spinner(1, spinnerChars[index]);

  gfx_.fillRoundRect(cx - 170, cy - 74, 340, 170, 22, rgba(15, 23, 42, 235));
  gfx_.strokeRoundRect(cx - 170, cy - 74, 340, 170, 22, rgba(72, 92, 128, 70), 1);

  gfx_.drawText(spinner, cx - 10, cy - 36, 5, blue, true);
  gfx_.drawText(message.empty() ? tr("Loading") : message, cx - 58, cy + 22, 3, text, true);
  gfx_.drawText(tr("Please wait"), cx - 56, cy + 56, 1, muted, false);
}

void App::renderPlayerGraphic() {
  const Channel *channel = state_.hasPlaybackChannel ? &state_.playbackChannel : selectedChannelPtr();

  bool hasFrame = false;
  const bool isOpen = player_ && player_->isOpen();
  const bool isPaused = player_ && player_->isPaused();
  const bool isAudioOnly = isOpen && player_ && player_->isAudioOnly();
  const bool sleepWarningActive = !playbackSleepWarningText(true).empty();
  const bool overlayRequested =
    !state_.playerFrameSeen ||
    nowMs() < state_.playerOverlayUntilMs ||
    isPaused ||
    !isOpen ||
    sleepWarningActive;

  if (isOpen) {
    std::string status;

    if (isPaused) {
      status = tr("PAUSED");
    } else if (isAudioOnly) {
      status = tr("PLAYING AUDIO");
    } else if (player_ && player_->hasFrame()) {
      status = tr("PLAYING");
    } else {
      status = tr("LOADING");
    }

    const bool vodPlayback = channel && isVodType(channel->type) && player_->canSeek();
    const int64_t vodDurationMs = vodPlayback ? player_->durationMs() : 0;
    const int64_t vodPositionMs = vodPlayback ? player_->positionMs() : 0;
    const std::string vodCounter = vodPlayback
      ? ("  " + formatPlaybackTime(vodPositionMs))
      : "";
    std::string controls = vodPlayback
      ? tr("SWIPE RIGHT FROM LEFT EDGE: EXIT | -30 -10 PAUSE +10 +30 | DRAG TIMELINE")
      : tr("SWIPE RIGHT FROM LEFT EDGE: EXIT | TAP CENTER: PAUSE");
    const std::string sleepWarningCompact = playbackSleepWarningText(true);
    if (!sleepWarningCompact.empty()) {
      controls = Graphics::fitText(sleepWarningCompact, 92);
    }

    player_->setOverlayInfo(
      channel ? Graphics::fitText(channel->name, 58) : "",
      channel && channel->type == StreamType::Live ? Graphics::fitText(epgNowNextLine(*channel), 98) : "",
      status + vodCounter,
      controls
    );
    player_->setOverlayProgress(vodPositionMs, vodDurationMs, vodPlayback && vodDurationMs > 0);

    if (isAudioOnly) {
      if (gfx_.isSuspendedForNativeVideo()) {
        gfx_.resumeAfterNativeVideo();
      }

      player_->setNativeVideoAllowed(false);
      player_->setOverlayVisible(false);
    } else if (player_->nativeVideoActive() || gfx_.isSuspendedForNativeVideo()) {
      player_->setOverlayVisible(overlayRequested);
      player_->setNativeVideoAllowed(true);
    } else {
      gfx_.suspendForNativeVideo();
      player_->setOverlayVisible(overlayRequested);
      player_->setNativeVideoAllowed(true);
    }

    player_->update();

    if (!isAudioOnly && player_->nativeVideoActive()) {
      hasFrame = true;

      if (!state_.playerFrameSeen) {
        state_.playerFrameSeen = true;
        state_.playerOverlayUntilMs = nowMs() + 5000;
      }
      return;
    }

    if (!isAudioOnly && gfx_.isSuspendedForNativeVideo()) {
      gfx_.resumeAfterNativeVideo();
    }
  }

  gfx_.fillRect(0, 0, Graphics::Width, Graphics::Height, rgb(0, 0, 0));

  if (isOpen) {
    if (isAudioOnly) {
      hasFrame = true;

      gfx_.fillVerticalGradient(
        0,
        0,
        Graphics::Width,
        Graphics::Height,
        rgb(6, 12, 28),
        rgb(1, 5, 12)
      );
      gfx_.drawImageFile("romfs:/images/radio-bg.png", 0, 0, Graphics::Width, Graphics::Height, true);

      if (!state_.playerFrameSeen) {
        state_.playerFrameSeen = true;
        state_.playerOverlayUntilMs = nowMs() + 5000;
      }
    } else if (player_->yuvFrame().valid()) {
      hasFrame = true;

      gfx_.drawYuvFrame(
        player_->yuvFrame(),
        0,
        0,
        Graphics::Width,
        Graphics::Height
      );

      if (!state_.playerFrameSeen) {
        state_.playerFrameSeen = true;
        state_.playerOverlayUntilMs = nowMs() + 5000;
      }
    } else if (player_->frame().valid()) {
      hasFrame = true;

      gfx_.drawImage(
        player_->frame(),
        0,
        0,
        Graphics::Width,
        Graphics::Height
      );

      if (!state_.playerFrameSeen) {
        state_.playerFrameSeen = true;
        state_.playerOverlayUntilMs = nowMs() + 5000;
      }
    } else {
      gfx_.drawText(tr("Loading..."), 80, 320, 3, rgb(248, 250, 252), true);
    }
  } else {
    gfx_.fillVerticalGradient(
      0,
      0,
      Graphics::Width,
      Graphics::Height,
      rgb(7, 11, 22),
      rgb(2, 5, 11)
    );

    const int boxW = 520;
    const int boxH = 190;
    const int boxX = (Graphics::Width - boxW) / 2;
    const int boxY = (Graphics::Height - boxH) / 2;

    gfx_.fillRoundRect(
      boxX,
      boxY,
      boxW,
      boxH,
      24,
      rgba(15, 23, 42, 232)
    );

    gfx_.strokeRoundRect(
      boxX,
      boxY,
      boxW,
      boxH,
      24,
      state_.playerLoadFailed ? rgba(248, 113, 113, 120) : rgba(72, 92, 128, 70),
      1
    );

    if (state_.playerLoadFailed) {
      gfx_.drawText(
        tr("Failed to load stream"),
        boxX + 82,
        boxY + 58,
        3,
        rgb(248, 113, 113),
        true
      );

      const std::string returnHint = controlText(tr("Touch BACK or press B to return"), 'B');
      gfx_.drawText(
        returnHint,
        boxX + (boxW - gfx_.textWidth(returnHint, 1)) / 2,
        boxY + 104,
        1,
        rgb(203, 213, 225),
        false
      );

      if (!state_.playerErrorMessage.empty()) {
        // Tell the user why, in short form (full detail stays in the log).
        const std::string reason = Graphics::fitText(state_.playerErrorMessage, 60);
        gfx_.drawText(reason, boxX + (boxW - gfx_.textWidth(reason, 1)) / 2, boxY + 140, 1, rgb(252, 165, 165), false);
      }
    } else {
      const char spinnerChars[4] = {'|', '/', '-', '\\'};
      const int index = static_cast<int>((nowMs() / 140) % 4);
      std::string spinner(1, spinnerChars[index]);

      gfx_.drawText(
        spinner,
        boxX + 244,
        boxY + 40,
        5,
        rgb(0, 191, 255),
        true
      );

      gfx_.drawText(
        tr("Loading stream"),
        boxX + 138,
        boxY + 106,
        3,
        rgb(248, 250, 252),
        true
      );

      // Who is loading, retry progress and how to leave: the screen used to freeze silently.
      auto drawCentered = [&](const std::string &text, int y, Color color) {
        gfx_.drawText(text, boxX + (boxW - gfx_.textWidth(text, 1)) / 2, y, 1, color, false);
      };
      if (channel) {
        drawCentered(Graphics::fitText(channel->name, 48), boxY + 144, rgb(148, 163, 184));
      }
      const std::string hint = streamProbeAttempt_ > 1
        ? tr("No answer yet, retrying (attempt ") + std::to_string(streamProbeAttempt_) + tr(" of ") +
            std::to_string(kStreamProbeMaxAttempts) + controlText(tr(")  |  B: cancel"), 'B')
        : (streamProbeRetryAtMs_ > 0 ? controlText(tr("No answer, retrying...  |  B: cancel"), 'B') : controlText(tr("B: cancel"), 'B'));
      drawCentered(hint, boxY + 164, rgb(203, 213, 225));
    }
  }

  const bool showOverlay =
    !state_.playerFrameSeen ||
    nowMs() < state_.playerOverlayUntilMs ||
    isPaused ||
    !isOpen ||
    !playbackSleepWarningText(true).empty();

  if (showOverlay && isOpen) {
    const bool vodPlayback = channel && isVodType(channel->type) && player_ && player_->canSeek();
    const int64_t vodDurationMs = vodPlayback ? player_->durationMs() : 0;
    const int64_t vodPositionMs = vodPlayback ? player_->positionMs() : 0;
    std::string controls = vodPlayback
      ? tr("SWIPE RIGHT FROM LEFT EDGE: EXIT | -30 -10 PAUSE +10 +30 | DRAG TIMELINE")
      : tr("SWIPE RIGHT FROM LEFT EDGE: EXIT | TAP CENTER: PAUSE");

    auto drawTouchButton = [&](const std::string &label, int x, int width, Color color) {
      gfx_.fillRoundRect(x, 548, width, 48, 13, rgba(8, 15, 30, 220));
      gfx_.strokeRoundRect(x, 548, width, 48, 13, color, 2);
      const int labelWidth = gfx_.textWidth(label, 2);
      gfx_.drawText(label, x + std::max(10, (width - labelWidth) / 2), 565, 2, rgb(248, 250, 252), true);
    };

    drawTouchButton(tr("BACK"), 24, 126, rgb(248, 113, 113));
    if (vodPlayback) {
      drawTouchButton("-30", 278, 136, rgb(0, 191, 255));
      drawTouchButton("-10", 430, 114, rgb(0, 191, 255));
      drawTouchButton(isPaused ? tr("PLAY") : tr("PAUSE"), 560, 144, rgb(57, 220, 35));
      drawTouchButton("+10", 720, 114, rgb(0, 191, 255));
      drawTouchButton("+30", 850, 154, rgb(0, 191, 255));
    } else {
      drawTouchButton(isPaused ? tr("PLAY") : tr("PAUSE"), 560, 160, rgb(57, 220, 35));
    }

    gfx_.fillHorizontalGradient(
      0,
      Graphics::Height - 104,
      Graphics::Width,
      104,
      rgba(0, 0, 0, 80),
      rgba(0, 0, 0, 220)
    );

    if (channel) {
      const int logoX = 28;
      const int logoY = Graphics::Height - 88;
      const int logoW = 76;
      const int logoH = 58;
      if (!channel->logo.empty()) {
        const Bitmap *bitmap = imageCache_.peek(channel->logo);
        if (bitmap && bitmap->valid()) {
          gfx_.drawImage(*bitmap, logoX, logoY, logoW, logoH);
        } else {
          imageCache_.request(channel->logo);
          gfx_.drawLogoFallback(channel->name, logoX, logoY, logoW, logoH, 2);
        }
      } else {
        gfx_.drawLogoFallback(channel->name, logoX, logoY, logoW, logoH, 2);
      }

      gfx_.drawText(
        Graphics::fitText(channel->name, 58),
        122,
        Graphics::Height - 84,
        2,
        rgb(248, 250, 252),
        true
      );

      if (channel->type == StreamType::Live) {
        drawWrappedText(
          gfx_,
          epgNowNextLine(*channel),
          122,
          Graphics::Height - 58,
          2,
          98,
          1,
          rgb(150, 163, 190),
          false
        );
      }

      std::string status;

      if (isPaused) {
        status = tr("PAUSED");
      } else if (isAudioOnly) {
        status = tr("PLAYING AUDIO");
      } else if (isOpen && hasFrame) {
        status = tr("PLAYING");
      } else if (isOpen) {
        status = tr("LOADING");
      } else {
        status = tr("ERROR");
      }

      if (vodPlayback && vodDurationMs > 0) {
        status += "  " + formatPlaybackTime(vodPositionMs);
      }

      gfx_.drawText(
        status,
        122,
        Graphics::Height - 32,
        1,
        isOpen ? rgb(57, 220, 35) : rgb(248, 113, 113),
        true
      );

      if (vodPlayback && vodDurationMs > 0) {
        const int barX = 188;
        const int barY = Graphics::Height - 18;
        const int barW = Graphics::Width - 376;
        const int barH = 5;
        const int64_t clamped = std::max<int64_t>(0, std::min<int64_t>(vodPositionMs, vodDurationMs));
        const int filled = static_cast<int>((clamped * barW) / vodDurationMs);

        gfx_.drawText("0:00", 122, Graphics::Height - 24, 1, rgb(203, 213, 225), false);
        gfx_.drawTextRight(formatPlaybackTime(vodDurationMs), Graphics::Width - 28, Graphics::Height - 24, 1, rgb(203, 213, 225), false);
        gfx_.fillRect(barX, barY, barW, barH, rgba(51, 65, 85, 230));

        if (filled > 0) {
          gfx_.fillRect(barX, barY, std::min(barW, filled), barH, rgb(0, 191, 255));
        }
      }
    }

    const std::string sleepWarning = playbackSleepWarningText(false);
    if (!sleepWarning.empty()) {
      const int warnW = 560;
      const int warnH = 88;
      const int warnX = (Graphics::Width - warnW) / 2;
      const int warnY = Graphics::Height - 210;
      gfx_.fillRoundRect(warnX, warnY, warnW, warnH, 18, rgba(15, 23, 42, 238));
      gfx_.strokeRoundRect(warnX, warnY, warnW, warnH, 18, rgba(0, 191, 255, 135), 2);

      std::istringstream lines(sleepWarning);
      std::string line;
      int lineY = warnY + 18;
      int lineIndex = 0;
      while (std::getline(lines, line)) {
        gfx_.drawText(
          Graphics::fitText(line, 62),
          warnX + 30,
          lineY,
          lineIndex == 0 ? 2 : 1,
          lineIndex == 0 ? rgb(248, 250, 252) : rgb(203, 213, 225),
          lineIndex == 0
        );
        lineY += lineIndex == 0 ? 26 : 20;
        ++lineIndex;
      }

      controls = controlText(tr("Press any button to keep watching    B BACK"), 'B');
    }

    gfx_.drawTextRight(
      controls,
      Graphics::Width - 28,
      Graphics::Height - 50,
      1,
      rgb(248, 250, 252),
      true
    );
  }
}

void App::renderParentalGraphic() {
  const std::vector<StreamType> streamTypes{StreamType::Live, StreamType::Movies, StreamType::Series, StreamType::Radio};
  state_.selectedParentalType = std::clamp(state_.selectedParentalType, 0, static_cast<int>(streamTypes.size()) - 1);
  const StreamType activeType = streamTypes[static_cast<std::size_t>(state_.selectedParentalType)];
  const std::vector<Category> categories = parentalCategoriesForType(activeType);
  state_.selectedParentalCategory = std::clamp(state_.selectedParentalCategory, 0, std::max(0, static_cast<int>(categories.size()) - 1));

  renderSettingsShell(kSectionParental, false);

  gfx_.drawTextSize(tr("Parental control"), kSettingsInnerX, 116, 24, kSetText, true);
  gfx_.drawTextSize(tr("Hide categories or require the PIN to open them."), kSettingsInnerX, 152, 15, kSetMuted, false);

  // "Change PIN" (X) button.
  gfx_.fillRoundRect(kParentalPinX, kParentalPinY, kParentalPinW, kParentalPinH, 12, rgb(17, 27, 49));
  gfx_.strokeRoundRect(kParentalPinX, kParentalPinY, kParentalPinW, kParentalPinH, 12, rgb(42, 58, 92), 1);
  gfx_.drawIcon("key", kParentalPinX + 16, kParentalPinY + 11, 20, rgb(220, 228, 245));
  gfx_.drawTextSize(tr("Change PIN"), kParentalPinX + 46, kParentalPinY + 10, 15, rgb(220, 228, 245), true);
  gfx_.fillCircle(kParentalPinX + kParentalPinW - 22, kParentalPinY + 21, 11, kSetText);
  gfx_.drawTextSize("X", kParentalPinX + kParentalPinW - 26, kParentalPinY + 12, 13, rgb(6, 10, 20), true);

  int tabX = kSettingsInnerX;
  for (int i = 0; i < static_cast<int>(streamTypes.size()); ++i) {
    const StreamType type = streamTypes[static_cast<std::size_t>(i)];
    const bool selected = i == state_.selectedParentalType;
    const int tabW = parentalTabWidth(gfx_, type);
    gfx_.fillRoundRect(tabX, kParentalTabsY, tabW, kParentalTabH, kParentalTabH / 2, selected ? kSetSelected : kSetRow);
    gfx_.strokeRoundRect(tabX, kParentalTabsY, tabW, kParentalTabH, kParentalTabH / 2, selected ? kSetSelectedBorder : rgb(31, 43, 69), 1);
    gfx_.drawIcon(parentalTypeIcon(type), tabX + 18, kParentalTabsY + 12, 20, selected ? kSetAccent : kSetSoft);
    gfx_.drawTextSize(parentalTypeTitle(type), tabX + 47, kParentalTabsY + 11, 16, selected ? kSetText : kSetSoft, true);
    tabX += tabW + 10;
  }

  const int rowsRight = kSettingsInnerRight - 18;
  if (categories.empty()) {
    gfx_.drawTextSize(tr("No categories loaded for this type."), kSettingsInnerX, kParentalRowsY + 20, 20, kSetSoft, true);
    gfx_.drawTextSize(tr("Load a playlist first, then come back to protect its categories."), kSettingsInnerX, kParentalRowsY + 54, 15, kSetMuted, false);
  } else {
    const int count = static_cast<int>(categories.size());
    const int start = windowStart(state_.selectedParentalCategory, count, kParentalVisibleRows);
    for (int i = 0; i < kParentalVisibleRows; ++i) {
      const int index = start + i;
      if (index >= count) break;
      const Category &category = categories[static_cast<std::size_t>(index)];
      const bool focused = index == state_.selectedParentalCategory;
      const ParentalRule rule = parentalRuleForKey(parentalKeyForCategory(category));
      const int x = kSettingsInnerX;
      const int y = kParentalRowsY + i * kParentalRowPitch;
      const int w = rowsRight - x;

      if (focused) {
        gfx_.fillRoundRect(x - 4, y - 4, w + 8, kParentalRowH + 8, 18, rgba(0, 191, 255, 30));
        gfx_.fillRoundRect(x, y, w, kParentalRowH, 14, kSetRowFocus);
        gfx_.strokeRoundRect(x, y, w, kParentalRowH, 14, kSetAccent, 2);
      } else {
        gfx_.fillRoundRect(x, y, w, kParentalRowH, 14, kSetRow);
      }

      const bool hidden = rule == ParentalRule::Hidden;
      gfx_.drawTextSize(Graphics::fitText(category.name, 44), x + 18, y + 17, 17, hidden ? kSetMuted : kSetText, focused);

      const int chipW = 132;
      const int chipX = x + w - 16 - chipW;
      const std::string countLabel = std::to_string(category.totalChannels) + tr(" items");
      gfx_.drawTextSize(countLabel, chipX - 16 - gfx_.textWidthSize(countLabel, 14), y + 20, 14, kSetMuted, false);

      Color chipBg = rgb(22, 33, 58);
      Color chipFg = kSetSoft;
      const char *chipIcon = "eye";
      const char *chipLabel = tr("Visible");
      if (rule == ParentalRule::Locked) {
        chipBg = rgb(14, 58, 99);
        chipFg = rgb(165, 216, 255);
        chipIcon = "lock";
        chipLabel = tr("Locked");
      } else if (hidden) {
        chipBg = rgb(58, 36, 16);
        chipFg = rgb(253, 186, 116);
        chipIcon = "eye-off";
        chipLabel = tr("Hidden");
      }
      gfx_.fillRoundRect(chipX, y + 12, chipW, 34, 17, chipBg);
      const int labelW = gfx_.textWidthSize(chipLabel, 14, true);
      const int contentW = 18 + 7 + labelW;
      const int cx = chipX + (chipW - contentW) / 2;
      gfx_.drawIcon(chipIcon, cx, y + 20, 18, chipFg);
      gfx_.drawTextSize(chipLabel, cx + 25, y + 19, 14, chipFg, true);
    }

    // Scroll position.
    const int trackY = kParentalRowsY;
    const int trackH = kParentalVisibleRows * kParentalRowPitch - (kParentalRowPitch - kParentalRowH);
    gfx_.fillRoundRect(kSettingsInnerRight - 4, trackY, 4, trackH, 2, rgb(22, 33, 58));
    if (count > kParentalVisibleRows) {
      const int thumbH = std::max(24, trackH * kParentalVisibleRows / count);
      const int thumbY = trackY + (trackH - thumbH) * start / std::max(1, count - kParentalVisibleRows);
      gfx_.fillRoundRect(kSettingsInnerRight - 4, thumbY, 4, thumbH, 2, rgb(59, 76, 112));
    } else {
      gfx_.fillRoundRect(kSettingsInnerRight - 4, trackY, 4, trackH, 2, rgb(59, 76, 112));
    }
  }

  renderFooterHints(
    {{"A", tr("Change state")}, {"X", tr("Change PIN")}, {"LR", tr("Type")}, {"B", tr("Back")}},
    controlText(tr("A cycles: Visible -> Hidden -> Locked"), 'A')
  );
}

void App::openSettingsScreen(int section, bool focusOptions) {
  state_.screen = ScreenId::Settings;
  state_.settingsSection = section;
  state_.settingsScroll = 0;
  state_.pendingDeletePlaylist = -1;
  const std::vector<int> options = settingsSectionOptions(section);
  state_.settingsInSections = !focusOptions || options.empty();
  state_.selectedSettingsOption = options.empty() ? 0 : options.front();
  if (section == kSectionPlaylists) {
    // Start on the active playlist.
    for (std::size_t i = 0; i < state_.config.playlists.size(); ++i) {
      if (state_.config.playlists[i].id == state_.config.activePlaylistId) {
        state_.selectedSettingsOption = kOptionPlaylistBase + static_cast<int>(i);
      }
    }
  }
}

std::vector<int> App::settingsSectionOptions(int section) const {
  if (section == kSectionPlaylists) {
    std::vector<int> options;
    for (std::size_t i = 0; i < state_.config.playlists.size(); ++i) {
      options.push_back(kOptionPlaylistBase + static_cast<int>(i));
    }
    options.push_back(kOptionAddM3u);
    options.push_back(kOptionAddXtream);
    return options;
  }
  const auto &sections = settingsSections();
  if (section < 0 || section >= static_cast<int>(sections.size())) return {};
  return sections[static_cast<std::size_t>(section)].options;
}

// Background, header, section list and the empty content panel shared by Settings and Parental.
void App::renderSettingsShell(int activeSection, bool sectionListFocused) {
  gfx_.fillRect(0, 0, Graphics::Width, Graphics::Height, rgb(6, 10, 20));

  gfx_.drawImageFileCentered("romfs:/logo/logo-horizontal.png", kSettingsNavX, 22, 150, 48);
  gfx_.fillRect(kSettingsNavX + 168, 32, 1, 28, rgb(35, 49, 79));
  gfx_.drawTextSize(tr("Settings"), kSettingsNavX + 186, 28, 26, kSetText, true);
  gfx_.fillCircle(1078, 47, 5, rgb(52, 211, 153));
  gfx_.drawTextSize(tr("Online"), 1090, 36, 16, kSetMuted, false);
  const std::string clock = formatSystemClockTime();
  gfx_.drawTextSize(clock, kSettingsInnerRight + 30 - gfx_.textWidthSize(clock, 22, true), 31, 22, kSetText, true);

  gfx_.fillRoundRect(kSettingsNavX, kSettingsNavY, kSettingsNavW, kSettingsPanelH, 20, kSetPanel);
  gfx_.strokeRoundRect(kSettingsNavX, kSettingsNavY, kSettingsNavW, kSettingsPanelH, 20, kSetPanelBorder, 1);

  const auto &sections = settingsSections();
  const int count = static_cast<int>(sections.size());
  for (int i = 0; i < count; ++i) {
    const int x = kSettingsNavX + 14;
    const int y = settingsNavItemY(i, count);
    const int w = kSettingsNavW - 28;
    const bool active = i == activeSection;
    if (active) {
      gfx_.fillRoundRect(x, y, w, kSettingsNavItemH, 14, kSetSelected);
      if (sectionListFocused) {
        gfx_.strokeRoundRect(x, y, w, kSettingsNavItemH, 14, kSetAccent, 2);
      } else {
        gfx_.strokeRoundRect(x, y, w, kSettingsNavItemH, 14, kSetSelectedBorder, 1);
      }
    }
    gfx_.drawIcon(sections[static_cast<std::size_t>(i)].icon, x + 16, y + 16, 22, active ? kSetAccent : kSetSoft);
    gfx_.drawTextSize(tr(sections[static_cast<std::size_t>(i)].title), x + 52, y + 15, 17, active ? kSetText : kSetSoft, active);
  }

  gfx_.fillRoundRect(kSettingsContentX, kSettingsNavY, kSettingsContentW, kSettingsPanelH, 20, kSetPanel);
  gfx_.strokeRoundRect(kSettingsContentX, kSettingsNavY, kSettingsContentW, kSettingsPanelH, 20, kSetPanelBorder, 1);
}

// Controller hints, right-aligned in the footer: {glyph, label}. Glyph "A"/"B"/"X"/"Y" draws a
// Switch-style button; "LR" draws the left/right D-pad icon and "LRS" the two skip buttons.
// With a single Joy-Con they show the buttons that side has (see ControllerMapper).
void App::renderFooterHints(const std::vector<std::pair<std::string, std::string>> &hints, const std::string &leftNote, int footerY) {
  if (footerY < 0) footerY = kSettingsFooterY;
  if (!leftNote.empty()) {
    gfx_.drawTextSize(leftNote, kSettingsNavX, footerY + 27, 15, kSetMuted, false);
  }
  const ControllerSide side = controllerSide();
  int x = kSettingsInnerRight + 30;
  for (auto it = hints.rbegin(); it != hints.rend(); ++it) {
    const int labelW = gfx_.textWidthSize(it->second, 16, true);
    x -= labelW;
    gfx_.drawTextSize(it->second, x, footerY + 26, 16, kSetSoft, true);
    x -= 9 + 30;
    const int cy = footerY + 38;
    if (it->first == "LRS") {
      // Shoulder buttons, back then forward: two small pills.
      const char *pills[2] = {side == ControllerSide::RightOnly ? "ZR" : "L", side == ControllerSide::LeftOnly ? "ZL" : "R"};
      const int pillW[2] = {side == ControllerSide::RightOnly ? 32 : 24, side == ControllerSide::LeftOnly ? 32 : 24};
      x -= pillW[0] + 6 + pillW[1] - 28;
      for (int i = 0, pillX = x; i < 2; pillX += pillW[i] + 6, ++i) {
        gfx_.fillRoundRect(pillX, cy - 12, pillW[i], 24, 7, kSetText);
        gfx_.drawTextSize(pills[i], pillX + (pillW[i] - gfx_.textWidthSize(pills[i], 14, true)) / 2, cy - 10, 14, rgb(6, 10, 20), true);
      }
    } else if (it->first == "LR") {
      gfx_.fillRoundRect(x, cy - 15, 30, 30, 8, rgb(26, 36, 64));
      gfx_.drawIcon("arrows-horizontal", x + 5, cy - 10, 20, kSetText);
    } else {
      gfx_.fillCircle(x + 15, cy, 15, kSetText);
      const char *arrow = nullptr;
      std::string glyph = it->first;
      if (side == ControllerSide::LeftOnly) {
        if (glyph == "A") arrow = "chevron-left";
        else if (glyph == "B") arrow = "chevron-down";
        else if (glyph == "X") arrow = "chevron-up";
        else if (glyph == "Y") arrow = "chevron-right";
        else if (glyph == "+") glyph = "-";
      }
      if (arrow) {
        gfx_.drawIcon(arrow, x + 5, cy - 10, 20, rgb(6, 10, 20));
      } else {
        const int glyphW = gfx_.textWidthSize(glyph, 15, true);
        gfx_.drawTextSize(glyph, x + 15 - glyphW / 2, cy - 11, 15, rgb(6, 10, 20), true);
      }
    }
    x -= 28;
  }
}

void App::renderSettingsGraphic() {
  const auto &sections = settingsSections();
  state_.settingsSection = std::clamp(state_.settingsSection, 0, static_cast<int>(sections.size()) - 1);
  const SettingsSectionDef &section = sections[static_cast<std::size_t>(state_.settingsSection)];

  renderSettingsShell(state_.settingsSection, state_.settingsInSections);

  gfx_.drawTextSize(tr(section.title), kSettingsInnerX, 116, 24, kSetText, true);
  if (section.subtitle[0] != '\0') {
    gfx_.drawTextSize(tr(section.subtitle), kSettingsInnerX, 152, 15, kSetMuted, false);
  }

  const PlaylistConfig *playlist = activePlaylist();
  const int epgOffset = playlist ? playlist->epgOffsetMinutes : 0;
  struct OptionView {
    const char *icon;
    std::string title;
    std::string description;
    std::string value;
    bool opensScreen;
  };
  auto optionView = [&](int option) -> OptionView {
    switch (option) {
      case 0: return {"clock", tr("Time offset"), skipControlText(tr("Per playlist. L/R changes by 1 hour.")), formatEpgOffsetMinutes(epgOffset), false};
      case 1: return {"moon", tr("Keep awake while playing"), tr("Prevents the console from sleeping while something plays."),
        playbackSleepBehaviorLabel(state_.config.playbackSleepBehavior), false};
      case 2: return {"clock", tr("Docked sleep timer"), tr("Stops playback after the chosen time. Any button resets it."),
        formatMinutesOption(state_.config.dockedSleepTimerMinutes), false};
      case 3: return {"battery", tr("Battery warning"), tr("In handheld mode, warns before the console goes to sleep."),
        tr("After ") + std::to_string(state_.config.batterySleepTimeoutMinutes) + tr(" min"), false};
      case 4: return {"bell", tr("Warning lead time"), tr("How long before sleep the warning appears."),
        std::to_string(state_.config.sleepWarningSeconds) + tr(" seconds"), false};
      case 5: {
        const std::size_t protectedCount = state_.config.parentalRules.size();
        return {"shield-lock", tr("Manage categories"), tr("Choose which categories are hidden or need the PIN."),
          std::to_string(protectedCount) + (protectedCount == 1 ? tr(" protected") : tr(" protected")), true};
      }
      case 6: return {"playlist", tr("Playlist refresh"), tr("Playlists load from cache until this interval expires."),
        formatHoursOption(state_.config.manifestRefreshHours), false};
      case 7: return {"refresh", tr("Guide refresh"), tr("Guide data stays cached for this long."),
        formatHoursOption(state_.config.epgRefreshHours), false};
      case 8: return {"language", tr("Interface language"),
        state_.config.uiLanguage.empty() ? tr("Follows the console language until you pick one.") : tr("Language used by the interface."),
        uiLanguageLabel(uiLanguage()), false};
      case 9: return {"device-tv", tr("Dynamic streaming"),
        state_.config.dynamicStreaming
          ? tr("Quality follows the connection while a channel plays.")
          : tr("Opens the best quality the connection allows and keeps it."),
        state_.config.dynamicStreaming ? tr("On") : tr("Off"), false};
      case 10: return {"clock", tr("Audio sync"),
        controlText(tr("Speech after the lips: raise. Before the lips: lower. Y resets."), 'Y'),
        formatAudioDelay(state_.config.audioDelayMs), false};
      case kOptionAddM3u: return {"plus", tr("Add M3U playlist"), tr("Type or paste an M3U link with the Switch keyboard."), "", true};
      case kOptionAddXtream: return {"plus", tr("Add Xtream account"), tr("Server, username and password from your provider."), "", true};
      default:
        if (option >= kOptionPlaylistBase) {
          const std::size_t index = static_cast<std::size_t>(option - kOptionPlaylistBase);
          if (index < state_.config.playlists.size()) {
            const PlaylistConfig &item = state_.config.playlists[index];
            const bool active = item.id == state_.config.activePlaylistId;
            const std::string kind = item.provider == Provider::Xtream ? tr("Xtream account") : tr("M3U playlist");
            const bool deletePending = state_.pendingDeletePlaylist == static_cast<int>(index) &&
              nowMs() - state_.pendingDeleteAtMs <= kDeleteConfirmMs;
            return {"playlist", item.name,
              deletePending ? controlText(tr("Press X again to delete this playlist."), 'X') : kind,
              active ? tr("Active") : "", false};
          }
        }
        return {"info-circle", "", "", "", false};
    }
  };

  if (state_.settingsSection == kSectionAbout) {
    int y = 172;
    gfx_.drawTextSize(tr("Kbore is an IPTV and VOD player for user-provided playlists."), kSettingsInnerX, y, 17, kSetSoft, false); y += 32;
    gfx_.drawTextSize(tr("It does not provide playlists, channels, movies, series or servers."), kSettingsInnerX, y, 17, kSetSoft, false); y += 32;
    gfx_.drawTextSize(tr("Playlist URLs, credentials and playback sources are the user's responsibility."), kSettingsInnerX, y, 17, kSetSoft, false); y += 52;
    gfx_.drawTextSize(tr("Built with devkitPro/libnx, FFmpeg, Deko3D, SDL, cURL and Tabler Icons."), kSettingsInnerX, y, 15, kSetMuted, false); y += 30;
    gfx_.drawTextSize(tr("Developed by Gilson Santos"), kSettingsInnerX, y, 16, kSetText, true); y += 28;
    gfx_.drawTextSize("github.com/devgsantos", kSettingsInnerX, y, 16, kSetAccent, true); y += 52;
    gfx_.drawTextSize(tr("Config file: ") + Graphics::fitText(configPath(), 70), kSettingsInnerX, y, 13, kSetMuted, false);
  }

  const std::vector<int> options = settingsSectionOptions(state_.settingsSection);
  const int optionCount = static_cast<int>(options.size());
  int focusedPosition = 0;
  for (int j = 0; j < optionCount; ++j) {
    if (options[static_cast<std::size_t>(j)] == state_.selectedSettingsOption) focusedPosition = j;
  }
  const int firstRow = state_.settingsInSections ? 0 : windowStart(focusedPosition, optionCount, kSettingsVisibleRows);

  for (int row = 0; row < kSettingsVisibleRows && firstRow + row < optionCount; ++row) {
    const int option = options[static_cast<std::size_t>(firstRow + row)];
    const OptionView view = optionView(option);
    const bool focused = !state_.settingsInSections && state_.selectedSettingsOption == option;
    const int x = kSettingsInnerX;
    const int y = kSettingsRowsY + row * kSettingsRowPitch;
    const int w = kSettingsInnerRight - kSettingsInnerX;

    if (focused) {
      gfx_.fillRoundRect(x - 4, y - 4, w + 8, kSettingsRowH + 8, 20, rgba(0, 191, 255, 30));
      gfx_.fillRoundRect(x, y, w, kSettingsRowH, 16, kSetRowFocus);
      gfx_.strokeRoundRect(x, y, w, kSettingsRowH, 16, kSetAccent, 2);
    } else {
      gfx_.fillRoundRect(x, y, w, kSettingsRowH, 16, kSetRow);
    }

    gfx_.fillRoundRect(x + 18, y + 19, 46, 46, 13, focused ? rgb(15, 60, 102) : rgb(20, 32, 57));
    gfx_.drawIcon(view.icon, x + 29, y + 30, 24, focused ? rgb(127, 219, 255) : rgb(159, 179, 217));
    gfx_.drawTextSize(view.title, x + 80, y + 15, 18, kSetText, focused);
    const bool deleteWarning = option >= kOptionPlaylistBase &&
      state_.pendingDeletePlaylist == option - kOptionPlaylistBase &&
      nowMs() - state_.pendingDeleteAtMs <= kDeleteConfirmMs;
    gfx_.drawTextSize(Graphics::fitText(view.description, 64), x + 80, y + 44, 14,
      deleteWarning ? rgb(253, 186, 116) : (focused ? rgb(185, 198, 224) : kSetMuted), deleteWarning);

    if (option >= kOptionPlaylistBase) {
      if (view.value == tr("Active")) {
        // Active playlist chip.
        const int chipW = 112;
        const int chipX = kSettingsInnerRight - 18 - chipW;
        gfx_.fillRoundRect(chipX, y + 25, chipW, 34, 17, rgb(14, 58, 52));
        gfx_.drawIcon("circle-check", chipX + 14, y + 33, 18, rgb(110, 231, 183));
        gfx_.drawTextSize(tr("Active"), chipX + 39, y + 32, 14, rgb(110, 231, 183), true);
      }
    } else if (view.opensScreen) {
      const int valueW = gfx_.textWidthSize(view.value, 16, false);
      gfx_.drawTextSize(view.value, kSettingsInnerRight - 54 - valueW, y + 31, 16, kSetMuted, false);
      gfx_.drawIcon("chevron-right", kSettingsInnerRight - 46, y + 28, 28, focused ? kSetText : rgb(159, 179, 217));
    } else {
      const Color buttonBg = focused ? rgb(26, 61, 102) : rgb(22, 35, 63);
      const Color arrow = focused ? kSetText : rgb(159, 179, 217);
      const int by = y + (kSettingsRowH - kStepperButton) / 2;
      gfx_.fillCircle(kStepperLeftX + kStepperButton / 2, by + kStepperButton / 2, kStepperButton / 2, buttonBg);
      gfx_.drawIcon("chevron-left", kStepperLeftX + 9, by + 9, 20, arrow);
      gfx_.fillCircle(kStepperRightX + kStepperButton / 2, by + kStepperButton / 2, kStepperButton / 2, buttonBg);
      gfx_.drawIcon("chevron-right", kStepperRightX + 9, by + 9, 20, arrow);
      const std::string value = Graphics::fitText(view.value, 20);
      const int valueW = gfx_.textWidthSize(value, 17, true);
      gfx_.drawTextSize(value, kStepperValueX + (kStepperValueW - valueW) / 2, y + 29, 17,
        focused ? kSetText : rgb(220, 228, 245), focused);
    }
  }

  if (optionCount > kSettingsVisibleRows) {
    const int trackX = kSettingsContentX + kSettingsContentW - 14;
    const int trackH = kSettingsVisibleRows * kSettingsRowPitch - (kSettingsRowPitch - kSettingsRowH);
    const int thumbH = std::max(24, trackH * kSettingsVisibleRows / optionCount);
    const int thumbY = kSettingsRowsY + (trackH - thumbH) * firstRow / std::max(1, optionCount - kSettingsVisibleRows);
    gfx_.fillRoundRect(trackX, kSettingsRowsY, 4, trackH, 2, rgb(22, 33, 58));
    gfx_.fillRoundRect(trackX, thumbY, 4, thumbH, 2, rgb(59, 76, 112));
  }

  if (state_.settingsInSections) {
    renderFooterHints(options.empty()
      ? std::vector<std::pair<std::string, std::string>>{{"B", tr("Back")}}
      : std::vector<std::pair<std::string, std::string>>{{"A", tr("Open")}, {"B", tr("Back")}});
  } else if (state_.selectedSettingsOption >= kOptionPlaylistBase) {
    renderFooterHints({{"A", tr("Use this list")}, {"X", tr("Delete")}, {"B", tr("Back")}});
  } else if (settingsOptionActs(state_.selectedSettingsOption)) {
    renderFooterHints({{"A", tr("Open")}, {"B", tr("Back")}});
  } else {
    renderFooterHints({{"LR", tr("Change")}, {"Y", tr("Default")}, {"B", tr("Back")}});
  }
}


template <typename T, typename LabelFn>
std::vector<std::string> App::buildWindowRows(
  const std::vector<T> &items,
  int selected,
  int width,
  int maxRows,
  LabelFn labelFn
) const {
  std::vector<std::string> rows;

  if (items.empty()) {
    rows.push_back(tr("  No items"));
    return rows;
  }

  int half = maxRows / 2;
  int start = std::max(
    0,
    std::min(
      selected - half,
      std::max(0, static_cast<int>(items.size()) - maxRows)
    )
  );

  int end = std::min(static_cast<int>(items.size()), start + maxRows);

  for (int i = start; i < end; ++i) {
    std::string prefix = (i == selected ? "> " : "  ");
    rows.push_back(crop(prefix + labelFn(items[i]), width));
  }

  return rows;
}

template <typename T, typename LabelFn>
void App::printWindow(const std::string &title, const std::vector<T> &items, int selected, int width, LabelFn labelFn) const {
  std::cout << "\n" << title << "\n";
  if (items.empty()) {
    std::cout << "  No items\n";
    return;
  }
  const int maxRows = 10;
  int half = maxRows / 2;
  int start = std::max(0, std::min(selected - half, std::max(0, static_cast<int>(items.size()) - maxRows)));
  int end = std::min(static_cast<int>(items.size()), start + maxRows);
  for (int i = start; i < end; ++i) {
    std::string label = crop(labelFn(items[i]), width);
    std::cout << (i == selected ? "> " : "  ") << label << "\n";
  }
}

std::string App::crop(const std::string &value, std::size_t max) {
  if (max == 0) return "";

  std::string output;
  output.reserve(std::min(value.size(), max));

  std::size_t visible = 0;
  for (std::size_t i = 0; i < value.size();) {
    unsigned char c = static_cast<unsigned char>(value[i]);

    if (c < 0x20 && value[i] != '\n' && value[i] != '\t') {
      ++i;
      continue;
    }

    std::size_t charLen = 1;
    if ((c & 0x80) == 0x00) charLen = 1;
    else if ((c & 0xE0) == 0xC0) charLen = 2;
    else if ((c & 0xF0) == 0xE0) charLen = 3;
    else if ((c & 0xF8) == 0xF0) charLen = 4;

    if (i + charLen > value.size()) break;

    const bool needsEllipsis = visible + 1 > max;
    if (needsEllipsis) break;

    output.append(value, i, charLen);
    i += charLen;
    ++visible;
  }

  if (output.size() < value.size() && max > 3) {
    while (!output.empty()) {
      unsigned char last = static_cast<unsigned char>(output.back());
      if ((last & 0xC0) != 0x80) break;
      output.pop_back();
    }
    return output + "...";
  }

  return output;
}

std::string App::typeIcon(StreamType type, bool unicodeIcons) {
  if (unicodeIcons) {
    switch (type) {
      case StreamType::Live: return "📺";
      case StreamType::Movies: return "🎬";
      case StreamType::Series: return "▣";
      case StreamType::Radio: return "♪";
      case StreamType::Favorites: return "★";
      case StreamType::Search: return "?";
      case StreamType::Home: return "⌂";
    }
  }

  switch (type) {
    case StreamType::Live: return "[TV]";
    case StreamType::Movies: return "[MOV]";
    case StreamType::Series: return "[SER]";
    case StreamType::Radio: return "[RAD]";
    case StreamType::Favorites: return "[*]";
    case StreamType::Search: return "[?]";
    case StreamType::Home: return "[H]";
  }
  return "[ ]";
}

std::string App::categoryIcon(const Category &category, bool unicodeIcons) {
  return typeIcon(category.type, unicodeIcons);
}

std::string App::channelIcon(const Channel &channel, bool unicodeIcons) {
  if (!channel.logo.empty()) {
    return unicodeIcons ? "🖼" : "[IMG]";
  }

  return typeIcon(channel.type, unicodeIcons);
}

std::string App::providerLabel(Provider provider) {
  switch (provider) {
    case Provider::M3u: return "M3U";
    case Provider::Xtream: return tr("Xtream API");
    case Provider::Local: return tr("Local");
  }
  return tr("Local");
}

std::string App::screenTitle(ScreenId screen) {
  switch (screen) {
    case ScreenId::Dashboard: return tr("Dashboard");
    case ScreenId::Playlists: return tr("Playlists");
    case ScreenId::AddPlaylist: return tr("Add Playlist");
    case ScreenId::Player: return tr("Player");
    case ScreenId::Settings: return tr("Settings");
    case ScreenId::Parental: return tr("Parental Control");
  }
  return "NSTV";
}

} // namespace nstv
