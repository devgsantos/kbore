#include "nstv/xtream_direct_client.hpp"

#include "nstv/i18n.hpp"
#include "nstv/log.hpp"
#include "nstv/storage.hpp"

#include <algorithm>
#include <cctype>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <dirent.h>
#include <fstream>
#include <iterator>
#include <map>
#include <mutex>
#include <set>
#include <stdexcept>
#include <sys/stat.h>
#include <unistd.h>
#include <thread>
#include <utility>

namespace nstv {

namespace {

constexpr const char *kUserAgent = "VLC/3.0.18 LibVLC/3.0.18";
constexpr const char *kCategoryFileTag = "#kbore-category-1";
constexpr const char *kIndexFileTag = "#kbore-index-1";
constexpr const char *kRecentFileTag = "#kbore-recent-1";
constexpr const char *kRecentFile = "recent.tsv";
constexpr std::size_t kRecentLimit = 40;
const char *const kRecentTypes[] = {"movies", "series"};
const char *const kTypes[] = {"live", "movies", "series"};

// Catalog files are read by the folder and search threads while a reload may be writing them.
std::mutex &storeMutex() {
  static std::mutex mutex;
  return mutex;
}

// The last opened category: the app asks for it page by page.
struct LastCategory {
  std::string path;
  std::shared_ptr<const std::vector<XtreamDirectClient::Stream>> streams;
};
LastCategory lastCategory;  // guarded by storeMutex()

std::string trim(const std::string &value) {
  std::size_t start = 0;
  std::size_t end = value.size();
  while (start < end && std::isspace(static_cast<unsigned char>(value[start]))) ++start;
  while (end > start && std::isspace(static_cast<unsigned char>(value[end - 1]))) --end;
  return value.substr(start, end - start);
}

std::string text(const Json &item, const char *key) {
  const Json &value = item[key];
  if (value.isString()) {
    const std::string &content = value.asString();
    return trim(content.compare(0, 3, "\xEF\xBB\xBF") == 0 ? content.substr(3) : content);  // UTF-8 BOM
  }
  if (value.isNumber()) {
    char buffer[64] = {};
    std::snprintf(buffer, sizeof(buffer), "%.0f", value.asNumber());
    return buffer;
  }
  return {};
}

std::string firstText(const Json &item, std::initializer_list<const char *> keys) {
  for (const char *key : keys) {
    std::string value = text(item, key);
    if (!value.empty()) return value;
  }
  return {};
}

bool allDigits(const std::string &value) {
  return !value.empty() && std::all_of(value.begin(), value.end(), [](unsigned char ch) { return std::isdigit(ch); });
}

std::string urlEncode(const std::string &value) {
  static const char *hex = "0123456789ABCDEF";
  std::string out;
  for (unsigned char ch : value) {
    if (std::isalnum(ch) || ch == '-' || ch == '_' || ch == '.' || ch == '~') {
      out.push_back(static_cast<char>(ch));
    } else {
      out.push_back('%');
      out.push_back(hex[ch >> 4]);
      out.push_back(hex[ch & 15]);
    }
  }
  return out;
}

std::string urlDecode(const std::string &value) {
  std::string out;
  for (std::size_t i = 0; i < value.size(); ++i) {
    if (value[i] == '%' && i + 2 < value.size() &&
        std::isxdigit(static_cast<unsigned char>(value[i + 1])) &&
        std::isxdigit(static_cast<unsigned char>(value[i + 2]))) {
      out.push_back(static_cast<char>(std::strtol(value.substr(i + 1, 2).c_str(), nullptr, 16)));
      i += 2;
    } else {
      out.push_back(value[i] == '+' ? ' ' : value[i]);
    }
  }
  return out;
}

std::string queryParameter(const std::string &url, const std::string &name) {
  std::size_t pos = url.find('?');
  while (pos != std::string::npos && pos + 1 < url.size()) {
    const std::size_t start = pos + 1;
    pos = url.find('&', start);
    const std::string pair = url.substr(start, pos == std::string::npos ? std::string::npos : pos - start);
    const std::size_t equals = pair.find('=');
    if (equals != std::string::npos && pair.substr(0, equals) == name) return urlDecode(pair.substr(equals + 1));
  }
  return {};
}

// "scheme://host[:port]" with a lower-case host and no default port, as the parser builds it.
std::string originOf(const std::string &url) {
  std::string value = trim(url);
  std::size_t schemeEnd = value.find("://");
  if (schemeEnd == std::string::npos) {
    value = "http://" + value;
    schemeEnd = 4;
  }
  const std::size_t hostStart = schemeEnd + 3;
  const std::size_t hostEnd = value.find_first_of("/?#", hostStart);
  std::string scheme = value.substr(0, schemeEnd);
  std::string host = value.substr(hostStart, hostEnd == std::string::npos ? std::string::npos : hostEnd - hostStart);
  auto lower = [](std::string &s) {
    std::transform(s.begin(), s.end(), s.begin(), [](unsigned char ch) { return static_cast<char>(std::tolower(ch)); });
  };
  lower(scheme);
  lower(host);
  if (host.empty()) return {};
  const std::string defaultPort = scheme == "https" ? ":443" : ":80";
  if (host.size() > defaultPort.size() &&
      host.compare(host.size() - defaultPort.size(), defaultPort.size(), defaultPort) == 0) {
    host.erase(host.size() - defaultPort.size());
  }
  return scheme + "://" + host;
}

std::string hashHex(const std::string &value) {
  std::uint64_t hash = 1469598103934665603ULL;  // FNV-1a
  for (unsigned char ch : value) {
    hash ^= ch;
    hash *= 1099511628211ULL;
  }
  char buffer[24] = {};
  std::snprintf(buffer, sizeof(buffer), "%016llx", static_cast<unsigned long long>(hash));
  return buffer;
}

std::string catalogRoot() {
  return cacheDir() + "/xtream";
}

std::string catalogDirFor(const std::string &baseUrl, const std::string &username, const std::string &password) {
  return catalogRoot() + "/" + hashHex(baseUrl + "|" + username + "|" + password);
}

std::string categoryFileName(const std::string &categoryId) {
  const bool safe = !categoryId.empty() && categoryId.size() <= 40 &&
    std::all_of(categoryId.begin(), categoryId.end(), [](unsigned char ch) { return std::isdigit(ch); });
  return safe ? "c" + categoryId + ".tsv" : "x" + hashHex(categoryId) + ".tsv";
}

std::string listAction(const std::string &type) {
  if (type == "movies") return "get_vod_categories";
  return type == "series" ? "get_series_categories" : "get_live_categories";
}

std::string streamsAction(const std::string &type) {
  if (type == "movies") return "get_vod_streams";
  return type == "series" ? "get_series" : "get_live_streams";
}

std::string typeLabel(const std::string &type) {
  if (type == "movies") return "Movies";
  return type == "series" ? "Series" : "Live TV";
}

// One stored field: tabs and line breaks separate fields and items.
std::string field(std::string value) {
  for (char &ch : value) {
    if (static_cast<unsigned char>(ch) < 0x20) ch = ' ';
  }
  return value;
}

std::vector<std::string> splitTabs(const std::string &line) {
  std::vector<std::string> parts;
  std::size_t start = 0;
  while (true) {
    const std::size_t tab = line.find('\t', start);
    parts.push_back(line.substr(start, tab == std::string::npos ? std::string::npos : tab - start));
    if (tab == std::string::npos) return parts;
    start = tab + 1;
  }
}

// Reads "tag<TAB>count" and then exactly count lines. A file cut short by a crash or a full SD
// card has fewer, and counts as not stored.
bool readLines(const std::string &path, const std::string &tag, std::vector<std::string> &lines) {
  std::ifstream file(path, std::ios::binary);
  if (!file) return false;
  std::string content((std::istreambuf_iterator<char>(file)), std::istreambuf_iterator<char>());

  lines.clear();
  std::size_t start = 0;
  while (start < content.size()) {
    const std::size_t end = content.find('\n', start);
    if (end == std::string::npos) return false;
    lines.push_back(content.substr(start, end - start));
    start = end + 1;
  }
  if (lines.empty()) return false;
  const std::vector<std::string> header = splitTabs(lines.front());
  if (header.size() != 2 || header[0] != tag || header[1] != std::to_string(lines.size() - 1)) return false;
  lines.erase(lines.begin());
  return true;
}

bool writeLines(const std::string &path, const std::string &tag, const std::vector<std::string> &lines) {
  std::string content = tag + "\t" + std::to_string(lines.size()) + "\n";
  std::size_t size = content.size();
  for (const std::string &line : lines) size += line.size() + 1;
  content.reserve(size);
  for (const std::string &line : lines) {
    content += line;
    content.push_back('\n');
  }
  std::ofstream file(path, std::ios::binary | std::ios::trunc);
  if (!file) return false;
  file.write(content.data(), static_cast<std::streamsize>(content.size()));
  file.close();
  return !file.fail();
}

std::vector<std::string> listFiles(const std::string &dir) {
  std::vector<std::string> names;
  DIR *handle = opendir(dir.c_str());
  if (!handle) return names;
  while (const dirent *entry = readdir(handle)) {
    const std::string name = entry->d_name;
    if (name != "." && name != "..") names.push_back(name);
  }
  closedir(handle);
  return names;
}

void makeDirs(const std::string &accountDir, const std::string &typeDir) {
#ifdef __SWITCH__
  mkdir("sdmc:/switch", 0777);
#endif
  mkdir(dataDir().c_str(), 0777);
  mkdir(cacheDir().c_str(), 0777);
  mkdir(catalogRoot().c_str(), 0777);
  mkdir(accountDir.c_str(), 0777);
  mkdir(typeDir.c_str(), 0777);
}

std::string streamLine(const XtreamDirectClient::Stream &stream) {
  return field(stream.id) + "\t" + field(stream.name) + "\t" + field(stream.logo) + "\t" +
    field(stream.extension) + "\t" + (stream.radio ? "r" : "");
}

bool streamFromLine(const std::string &line, XtreamDirectClient::Stream &stream) {
  std::vector<std::string> parts = splitTabs(line);
  if (parts.size() < 5) return false;
  stream.id = std::move(parts[0]);
  stream.name = std::move(parts[1]);
  stream.logo = std::move(parts[2]);
  stream.extension = std::move(parts[3]);
  stream.radio = parts[4] == "r";
  return true;
}

// Sort key close to the parser's localeCompare: symbols, then digits, then letters.
std::string sortKey(const std::string &value) {
  std::string key = foldText(value);
  for (char &ch : key) {
    const unsigned char c = static_cast<unsigned char>(ch);
    if (c < 0x80 && !std::isalnum(c)) ch = c == ' ' ? '\x01' : '\x02';
  }
  return key;
}

void sortByName(std::vector<XtreamDirectClient::Stream> &streams) {
  std::vector<std::pair<std::string, std::size_t>> order;
  order.reserve(streams.size());
  for (std::size_t i = 0; i < streams.size(); ++i) order.emplace_back(sortKey(streams[i].name), i);
  std::sort(order.begin(), order.end());
  std::vector<XtreamDirectClient::Stream> sorted;
  sorted.reserve(streams.size());
  for (const auto &entry : order) sorted.push_back(std::move(streams[entry.second]));
  streams = std::move(sorted);
}

std::vector<std::string> searchWords(const std::string &value) {
  std::vector<std::string> words;
  std::string word;
  for (char ch : foldText(value)) {
    const unsigned char c = static_cast<unsigned char>(ch);
    if (c < 0x80 && std::isalnum(c)) {
      word.push_back(ch);
    } else if (!word.empty()) {
      words.push_back(std::move(word));
      word.clear();
    }
  }
  if (!word.empty()) words.push_back(std::move(word));
  return words;
}

std::string join(const std::vector<std::string> &words, const char *separator) {
  std::string out;
  for (const std::string &word : words) {
    if (!out.empty()) out += separator;
    out += word;
  }
  return out;
}

bool startsWith(const std::string &value, const std::string &prefix) {
  return value.compare(0, prefix.size(), prefix) == 0;
}

// Same rules as the parser's search-match.js: every typed word must start a word of the title.
// 0 = the title starts with the query, 1 = every word matches, -1 = no match.
int searchRank(const std::vector<std::string> &query, const std::string &name) {
  const std::vector<std::string> words = searchWords(name);
  if (query.empty() || words.empty()) return -1;
  auto startsAWord = [&words](const std::string &token) {
    return std::any_of(words.begin(), words.end(), [&](const std::string &word) { return startsWith(word, token); });
  };
  const std::string compact = query.size() > 1 ? join(query, "") : "";
  if (!std::all_of(query.begin(), query.end(), startsAWord) && (compact.empty() || !startsAWord(compact))) return -1;
  const std::string title = join(words, " ");
  return startsWith(title, join(query, " ")) || (!compact.empty() && startsWith(title, compact)) ? 0 : 1;
}

// Live channels that look like radio are searched as radio, as the parser does.
bool looksLikeRadio(const std::string &value) {
  const std::string folded = foldText(value);
  if (folded.find("music") != std::string::npos) return true;
  auto isWordChar = [](char ch) { return std::isalnum(static_cast<unsigned char>(ch)) || ch == '_'; };
  for (const std::string word : {"radio", "audio"}) {
    for (std::size_t pos = folded.find(word); pos != std::string::npos; pos = folded.find(word, pos + 1)) {
      const std::size_t end = pos + word.size();
      if ((pos == 0 || !isWordChar(folded[pos - 1])) && (end == folded.size() || !isWordChar(folded[end]))) return true;
    }
  }
  return false;
}

// Days since 1970-01-01 of a civil date.
long long daysFromCivil(int year, int month, int day) {
  year -= month <= 2 ? 1 : 0;
  const int era = (year >= 0 ? year : year - 399) / 400;
  const int yearOfEra = year - era * 400;
  const int dayOfYear = (153 * (month + (month > 2 ? -3 : 9)) + 2) / 5 + day - 1;
  const int dayOfEra = yearOfEra * 365 + yearOfEra / 4 - yearOfEra / 100 + dayOfYear;
  return static_cast<long long>(era) * 146097 + dayOfEra - 719468;
}

// Epoch seconds or milliseconds, or "2024-01-31[ 12:00[:00]]" (read as UTC); 0 when it is neither.
long long parseAddedDate(const std::string &value) {
  if (allDigits(value)) {
    if (value.size() > 15) return 0;
    const long long number = std::atoll(value.c_str());
    return number > 100000000000LL ? number / 1000 : number;  // milliseconds have 13 digits
  }
  int year = 0, month = 0, day = 0, hour = 0, minute = 0, second = 0;
  char separator = 0;
  if (std::sscanf(value.c_str(), "%4d-%2d-%2d%c%2d:%2d:%2d", &year, &month, &day, &separator, &hour, &minute, &second) < 3) return 0;
  if (year < 1970 || month < 1 || month > 12 || day < 1 || day > 31) return 0;
  return daysFromCivil(year, month, day) * 86400 + hour * 3600 + minute * 60 + second;
}

// When the provider added the item. Panels name it differently, so known names come first, then any
// key that mentions added/created/date except release, air, premiere, birth or expiry dates. Same
// rules as the Android app.
long long addedDate(const Json &item) {
  for (const char *key : {"added", "date_added", "dateAdded", "added_at", "addedAt", "created_at", "createdAt", "created",
                          "date", "date_add", "last_modified", "lastModified", "timestamp"}) {
    const long long date = parseAddedDate(text(item, key));
    if (date > 0) return date;
  }
  for (const auto &entry : item.asObject()) {
    const std::string key = foldText(entry.first);
    auto mentions = [&key](const char *word) { return key.find(word) != std::string::npos; };
    if (!mentions("added") && !mentions("created") && !mentions("date")) continue;
    if (mentions("release") || mentions("air") || mentions("premier") || mentions("birth") || mentions("expir")) continue;
    const long long date = parseAddedDate(text(item, entry.first.c_str()));
    if (date > 0) return date;
  }
  return 0;
}

bool streamFromJson(const Json &item, const std::string &type, XtreamDirectClient::Stream &stream, std::string &categoryId) {
  stream.id = type == "series" ? firstText(item, {"series_id", "stream_id", "id"}) : text(item, "stream_id");
  if (stream.id.empty()) return false;  // nothing to play or open
  stream.name = firstText(item, {"name", "title"});
  if (stream.name.empty()) stream.name = "Channel " + stream.id;
  stream.logo = firstText(item, {"stream_icon", "cover", "cover_big"});
  stream.extension = type == "movies" ? text(item, "container_extension") : "";
  stream.radio = type == "live" && looksLikeRadio(stream.name + " " + text(item, "stream_type"));
  categoryId = text(item, "category_id");
  return true;
}

struct NodePath {
  std::string type;
  std::string categoryId;
  std::string seriesId;
};

// live/category/12, live/category/12/stream/345, series/category/3/series/77[/episode/9]
NodePath parseNodeId(const std::string &nodeId) {
  std::vector<std::string> parts;
  std::size_t start = 0;
  while (start <= nodeId.size()) {
    const std::size_t slash = nodeId.find('/', start);
    const std::string part = nodeId.substr(start, slash == std::string::npos ? std::string::npos : slash - start);
    if (!part.empty()) parts.push_back(part);
    if (slash == std::string::npos) break;
    start = slash + 1;
  }
  NodePath path;
  if (!parts.empty()) path.type = parts[0] == "radio" ? "live" : parts[0];
  if (parts.size() >= 3 && parts[1] == "category") path.categoryId = parts[2];
  if (parts.size() >= 5 && parts[3] == "series") path.seriesId = parts[4];
  return path;
}

NodeChildrenPage paginate(std::size_t total, int page, int pageSize, const std::function<MediaNode(std::size_t)> &nodeAt) {
  NodeChildrenPage result;
  result.page = std::max(1, page);
  result.pageSize = std::min(1000, std::max(1, pageSize));
  result.totalItems = static_cast<int>(total);
  result.totalPages = std::max(1, (result.totalItems + result.pageSize - 1) / result.pageSize);
  result.hasNextPage = result.page < result.totalPages;
  const std::size_t first = std::min(total, static_cast<std::size_t>(result.page - 1) * static_cast<std::size_t>(result.pageSize));
  const std::size_t last = std::min(total, first + static_cast<std::size_t>(result.pageSize));
  result.items.reserve(last - first);
  for (std::size_t i = first; i < last; ++i) result.items.push_back(nodeAt(i));
  return result;
}

// Network problems are worth one more try; an answer the provider did give is not.
struct NetworkError : std::runtime_error {
  using std::runtime_error::runtime_error;
};

void throwIfAccountError(const Json &json) {
  if (json["user_info"].isObject()) {
    throw std::runtime_error("Xtream account was refused. Check the username, password and expiry date.");
  }
}

const char *foldLatin(std::uint32_t code) {
  // U+00C0..U+017F (Latin-1 letters and Latin Extended-A) to plain ASCII; "" = not a letter here.
  static const char *const latin1[] = {
    "a", "a", "a", "a", "a", "a", "ae", "c", "e", "e", "e", "e", "i", "i", "i", "i",
    "d", "n", "o", "o", "o", "o", "o", "", "o", "u", "u", "u", "u", "y", "th", "ss",
  };
  if (code == 0xFF) return "y";
  if (code >= 0xC0 && code <= 0xFF) return code == 0xF7 ? "" : latin1[(code - 0xC0) % 32];
  static const struct { std::uint32_t last; const char *letter; } extendedA[] = {
    {0x105, "a"}, {0x10D, "c"}, {0x111, "d"}, {0x11B, "e"}, {0x123, "g"}, {0x127, "h"}, {0x131, "i"},
    {0x133, "ij"}, {0x135, "j"}, {0x138, "k"}, {0x142, "l"}, {0x14B, "n"}, {0x151, "o"}, {0x153, "oe"},
    {0x159, "r"}, {0x161, "s"}, {0x167, "t"}, {0x173, "u"}, {0x175, "w"}, {0x178, "y"}, {0x17E, "z"}, {0x17F, "s"},
  };
  for (const auto &range : extendedA) {
    if (code <= range.last) return range.letter;
  }
  return "";
}

// Decodes one UTF-8 character at pos; returns its length, or 0 when the bytes are not valid.
std::size_t decodeUtf8(const std::string &value, std::size_t pos, std::uint32_t &code) {
  const unsigned char lead = static_cast<unsigned char>(value[pos]);
  std::size_t length = 0;
  if (lead < 0x80) { code = lead; return 1; }
  if (lead >= 0xC2 && lead <= 0xDF) { length = 2; code = lead & 0x1F; }
  else if (lead >= 0xE0 && lead <= 0xEF) { length = 3; code = lead & 0x0F; }
  else if (lead >= 0xF0 && lead <= 0xF4) { length = 4; code = lead & 0x07; }
  if (length == 0 || pos + length > value.size()) return 0;
  for (std::size_t i = 1; i < length; ++i) {
    const unsigned char ch = static_cast<unsigned char>(value[pos + i]);
    if ((ch & 0xC0) != 0x80) return 0;
    code = (code << 6) | (ch & 0x3F);
  }
  return length;
}

} // namespace

std::string foldText(const std::string &value) {
  std::string out;
  out.reserve(value.size());
  for (std::size_t pos = 0; pos < value.size();) {
    std::uint32_t code = 0;
    const std::size_t length = decodeUtf8(value, pos, code);
    if (length == 0) {
      out.push_back(value[pos++]);
      continue;
    }
    if (code < 0x80) {
      out.push_back(static_cast<char>(std::tolower(static_cast<int>(code))));
    } else if (code >= 0x300 && code <= 0x36F) {
      // Combining accent: the letter before it is already there.
    } else {
      const char *folded = code >= 0xC0 && code <= 0x17F ? foldLatin(code) : "";
      if (*folded) out += folded;
      else out.append(value, pos, length);
    }
    pos += length;
  }
  return trim(out);
}

std::string decodeMaybeBase64(const std::string &value) {
  const std::string input = trim(value);
  if (input.empty() || input.size() % 4 != 0) return input;

  std::string out;
  std::uint32_t bits = 0;
  int bitCount = 0;
  std::size_t padding = 0;
  for (char ch : input) {
    int digit = 0;
    if (ch >= 'A' && ch <= 'Z') digit = ch - 'A';
    else if (ch >= 'a' && ch <= 'z') digit = ch - 'a' + 26;
    else if (ch >= '0' && ch <= '9') digit = ch - '0' + 52;
    else if (ch == '+') digit = 62;
    else if (ch == '/') digit = 63;
    else if (ch == '=') { ++padding; continue; }
    else return input;
    if (padding > 0) return input;
    bits = (bits << 6) | static_cast<std::uint32_t>(digit);
    bitCount += 6;
    if (bitCount >= 8) {
      bitCount -= 8;
      out.push_back(static_cast<char>((bits >> bitCount) & 0xFF));
    }
  }
  if (padding > 2) return input;

  // Plain words such as "News" are also valid base64; those decode to bytes that are not text.
  bool hasText = false;
  for (std::size_t pos = 0; pos < out.size();) {
    std::uint32_t code = 0;
    const std::size_t length = decodeUtf8(out, pos, code);
    if (length == 0 || (code < 0x20 && code != '\n' && code != '\r' && code != '\t')) return input;
    if (code >= 0x80 || std::isalnum(static_cast<int>(code))) hasText = true;
    pos += length;
  }
  return hasText ? trim(out) : input;
}

void JsonItemStream::feed(const char *data, std::size_t size) {
  for (std::size_t i = 0; i < size; ++i) {
    const char ch = data[i];
    if (mode_ == Mode::Done) return;
    if (mode_ == Mode::Start) {
      const unsigned char c = static_cast<unsigned char>(ch);
      if (std::isspace(c) || c == 0xEF || c == 0xBB || c == 0xBF) continue;  // UTF-8 BOM
      if (ch == '<') {
        throw std::runtime_error("Xtream server returned a web page instead of data. Check the server URL and credentials.");
      }
      if (ch == '[') { mode_ = Mode::Array; continue; }
      if (ch != '{') throw std::runtime_error("Xtream response is not valid JSON.");
      mode_ = Mode::Object;
    }

    // Inside an item (or a whole object document): copy until its closing brace.
    if (depth_ == 0) {
      if (ch == ']') { mode_ = Mode::Done; return; }
      if (ch != '{') continue;  // separators, or items that are not objects
    }
    buffer_.push_back(ch);
    if (inString_) {
      if (escaped_) escaped_ = false;
      else if (ch == '\\') escaped_ = true;
      else if (ch == '"') inString_ = false;
      continue;
    }
    if (ch == '"') inString_ = true;
    else if (ch == '{' || ch == '[') ++depth_;
    else if (ch == '}' || ch == ']') --depth_;
    if (depth_ > 0) continue;

    if (mode_ == Mode::Object) {
      // Some panels send an object keyed by id, {} for an empty list, or the account's status.
      const Json document = Json::parse(buffer_);
      buffer_.clear();
      mode_ = Mode::Done;
      throwIfAccountError(document);
      for (const auto &entry : document.asObject()) {
        if (entry.second.isObject()) onItem_(entry.second);
      }
      return;
    }
    Json item;
    try {
      item = Json::parse(buffer_);
    } catch (const std::exception &) {
      item = Json();  // One malformed item must not lose the whole catalog.
    }
    buffer_.clear();
    if (item.isObject()) onItem_(item);
  }
}

XtreamDirectClient::XtreamDirectClient(const std::string &sourceUrl, ProgressCallback progress)
  : baseUrl_(originOf(sourceUrl)),
    username_(queryParameter(sourceUrl, "username")),
    password_(queryParameter(sourceUrl, "password")),
    progress_(std::move(progress)) {
  if (baseUrl_.empty()) throw std::runtime_error("Invalid Xtream server URL.");
  if (username_.empty() || password_.empty()) throw std::runtime_error("Xtream username/password are missing.");
  catalogDir_ = catalogDirFor(baseUrl_, username_, password_);
}

void XtreamDirectClient::progress(const std::string &message) const {
  if (progress_) progress_(message);
}

// ---- Provider requests -----------------------------------------------------------------------

std::string XtreamDirectClient::apiUrl(
  const std::string &action,
  const std::string &extraKey,
  const std::string &extraValue
) const {
  std::string url = baseUrl_ + "/player_api.php?username=" + urlEncode(username_) +
    "&password=" + urlEncode(password_) + "&action=" + action;
  if (!extraKey.empty()) url += "&" + extraKey + "=" + urlEncode(extraValue);
  return url;
}

Json XtreamDirectClient::requestJson(const std::string &url) const {
  for (int attempt = 1;; ++attempt) {
    std::string body;
    HttpGetOptions options;
    options.userAgent = kUserAgent;
    options.connectTimeoutSeconds = 15;
    options.timeoutSeconds = 60;
    const HttpResponse response = http_.get(url, options, [&body](const char *data, std::size_t size) {
      body.append(data, size);
      return true;
    });
    if (!response.error.empty()) {
      if (attempt >= 2) throw NetworkError("Xtream request failed: " + response.error);
      std::this_thread::sleep_for(std::chrono::seconds(1));
      continue;
    }
    if (response.status < 200 || response.status >= 300) {
      throw std::runtime_error("Xtream request failed: HTTP " + std::to_string(response.status));
    }
    const std::string content = trim(body);
    if (content.empty()) throw std::runtime_error("Xtream server returned an empty response.");
    if (content.front() == '<') {
      throw std::runtime_error("Xtream server returned a web page instead of data. Check the server URL and credentials.");
    }
    return Json::parse(content);
  }
}

void XtreamDirectClient::requestItems(const std::string &url, const std::function<void(const Json &item)> &onItem) const {
  JsonItemStream items(onItem);
  std::string itemError;
  const std::size_t before = downloadedBytes_;
  HttpGetOptions options;
  options.userAgent = kUserAgent;
  options.connectTimeoutSeconds = 20;
  options.timeoutSeconds = 600;
  options.stallSeconds = 60;  // big catalogs can take a while before the first byte
  options.progress = [this, before](std::size_t bytes) {
    progress(tr("Downloading manifest... ") + std::to_string((before + bytes) / 1024) + " KB");
  };
  const HttpResponse response = http_.get(url, options, [&](const char *data, std::size_t size) {
    try {
      items.feed(data, size);
      return true;
    } catch (const std::exception &ex) {
      itemError = ex.what();  // must not cross libcurl's C code
      return false;
    }
  });
  if (response.status != 0 && (response.status < 200 || response.status >= 300)) {
    throw std::runtime_error("Xtream request failed: HTTP " + std::to_string(response.status));
  }
  if (!itemError.empty()) throw std::runtime_error(itemError);
  if (!response.error.empty()) throw NetworkError("Xtream request failed: " + response.error);
  if (!items.complete()) throw NetworkError("Xtream server returned an incomplete response.");
  downloadedBytes_ = before + static_cast<std::size_t>(response.downloadedBytes);
}

namespace {

// onItem collects into state that reset() empties before the second attempt.
void retryOnce(const std::function<void()> &reset, const std::function<void()> &request) {
  reset();
  try {
    request();
  } catch (const NetworkError &ex) {
    std::printf("[KBORE][XTREAM] %s; trying again\n", ex.what());
    std::this_thread::sleep_for(std::chrono::seconds(1));
    reset();
    request();
  }
}

} // namespace

std::vector<XtreamDirectClient::StoredCategory> XtreamDirectClient::requestCategories(const std::string &type) const {
  std::vector<StoredCategory> categories;
  std::set<std::string> seen;
  retryOnce([&]() { categories.clear(); seen.clear(); }, [&]() {
    requestItems(apiUrl(listAction(type)), [&](const Json &item) {
      StoredCategory category;
      category.name = firstText(item, {"category_name", "name"});
      if (category.name.empty()) category.name = "Uncategorized";
      category.id = firstText(item, {"category_id", "id"});
      if (!category.id.empty() && seen.insert(category.id).second) categories.push_back(std::move(category));
    });
  });
  std::stable_sort(categories.begin(), categories.end(), [](const StoredCategory &a, const StoredCategory &b) {
    return sortKey(a.name) < sortKey(b.name);
  });
  return categories;
}

// ---- Stored catalogs -------------------------------------------------------------------------

std::string XtreamDirectClient::typeDir(const std::string &type) const {
  return catalogDir_ + "/" + type;
}

std::string XtreamDirectClient::categoryPath(const std::string &type, const std::string &categoryId) const {
  return typeDir(type) + "/" + categoryFileName(categoryId);
}

std::vector<XtreamDirectClient::StoredCategory> XtreamDirectClient::refreshCatalog(const std::string &type) const {
  std::vector<StoredCategory> categories = requestCategories(type);

  // The newest items are stored apart, so the Home never reads the whole catalog.
  const bool keepRecent = type != "live";
  std::vector<std::pair<std::string, Stream>> recent;  // category id, item
  auto trimRecent = [&recent]() {
    std::stable_sort(recent.begin(), recent.end(), [](const auto &a, const auto &b) { return a.second.added > b.second.added; });
    if (recent.size() > kRecentLimit) recent.resize(kRecentLimit);
  };

  std::map<std::string, StreamList> byCategory;
  retryOnce([&]() { byCategory.clear(); recent.clear(); }, [&]() {
    requestItems(apiUrl(streamsAction(type)), [&](const Json &item) {
      Stream stream;
      std::string categoryId;
      if (!streamFromJson(item, type, stream, categoryId)) return;
      if (keepRecent) {
        stream.added = addedDate(item);
        if (stream.added > 0) recent.emplace_back(categoryId, stream);
        if (recent.size() >= kRecentLimit * 8) trimRecent();
      }
      byCategory[categoryId].push_back(std::move(stream));
    });
  });
  trimRecent();

  std::set<std::string> listed;
  for (StoredCategory &category : categories) {
    listed.insert(category.id);
    const auto it = byCategory.find(category.id);
    category.count = it == byCategory.end() ? 0 : static_cast<int>(it->second.size());
  }
  for (const auto &entry : byCategory) {
    if (listed.count(entry.first)) continue;
    StoredCategory category;
    category.id = entry.first;
    category.name = entry.first.empty() ? "Uncategorized" : entry.first;
    category.count = static_cast<int>(entry.second.size());
    category.listed = false;
    categories.push_back(std::move(category));
  }

  progress(tr("Saving manifest..."));
  makeDirs(catalogDir_, typeDir(type));
  const std::string indexPath = typeDir(type) + "/index.tsv";
  {
    // The index goes last: without it the type counts as not stored.
    std::lock_guard<std::mutex> lock(storeMutex());
    std::remove(indexPath.c_str());
    lastCategory = LastCategory{};
  }
  std::set<std::string> written = {"index.tsv"};
  bool stored = true;
  if (keepRecent) {
    std::vector<std::string> lines;
    for (const auto &entry : recent) lines.push_back(field(entry.first) + "\t" + streamLine(entry.second));
    written.insert(kRecentFile);
    std::lock_guard<std::mutex> lock(storeMutex());
    writeLines(typeDir(type) + "/" + kRecentFile, kRecentFileTag, lines);
  }
  for (auto &entry : byCategory) {
    sortByName(entry.second);
    std::vector<std::string> lines;
    lines.reserve(entry.second.size());
    for (const Stream &stream : entry.second) lines.push_back(streamLine(stream));
    StreamList().swap(entry.second);

    written.insert(categoryFileName(entry.first));
    std::lock_guard<std::mutex> lock(storeMutex());
    stored = writeLines(categoryPath(type, entry.first), kCategoryFileTag, lines) && stored;
  }
  std::vector<std::string> index;
  for (const StoredCategory &category : categories) {
    index.push_back(field(category.id) + "\t" + std::to_string(category.count) + "\t" +
      (category.listed ? "1" : "0") + "\t" + field(category.name));
  }
  std::lock_guard<std::mutex> lock(storeMutex());
  lastCategory = LastCategory{};
  for (const std::string &name : listFiles(typeDir(type))) {
    if (!written.count(name)) std::remove((typeDir(type) + "/" + name).c_str());
  }
  stored = stored && writeLines(indexPath, kIndexFileTag, index);
  logLinef("[KBORE][XTREAM] %s catalog: %zu categories stored=%d", type.c_str(), categories.size(), stored ? 1 : 0);
  return categories;
}

bool XtreamDirectClient::readIndex(const std::string &type, std::vector<StoredCategory> &categories) const {
  std::vector<std::string> lines;
  {
    std::lock_guard<std::mutex> lock(storeMutex());
    if (!readLines(typeDir(type) + "/index.tsv", kIndexFileTag, lines)) return false;
  }
  categories.clear();
  for (const std::string &line : lines) {
    const std::vector<std::string> parts = splitTabs(line);
    if (parts.size() != 4) return false;
    StoredCategory category;
    category.id = parts[0];
    category.count = std::atoi(parts[1].c_str());
    category.listed = parts[2] == "1";
    category.name = parts[3];
    categories.push_back(std::move(category));
  }
  return true;
}

std::shared_ptr<const XtreamDirectClient::StreamList> XtreamDirectClient::categoryStreams(
  const std::string &type,
  const std::string &categoryId
) const {
  const std::string path = categoryPath(type, categoryId);
  {
    std::lock_guard<std::mutex> lock(storeMutex());
    if (lastCategory.streams && lastCategory.path == path) return lastCategory.streams;
    std::vector<std::string> lines;
    if (readLines(path, kCategoryFileTag, lines)) {
      auto streams = std::make_shared<StreamList>();
      streams->reserve(lines.size());
      for (const std::string &line : lines) {
        Stream stream;
        if (streamFromLine(line, stream)) streams->push_back(std::move(stream));
      }
      lastCategory = LastCategory{path, streams};
      return streams;
    }
  }

  // Not stored (a list loaded by an older version, or the SD card was full): ask for this one only.
  auto streams = std::make_shared<StreamList>();
  retryOnce([&]() { streams->clear(); }, [&]() {
    requestItems(apiUrl(streamsAction(type), "category_id", categoryId), [&](const Json &item) {
      Stream stream;
      std::string itemCategory;
      // Some panels ignore category_id and send the whole catalog.
      if (streamFromJson(item, type, stream, itemCategory) && itemCategory == categoryId) {
        streams->push_back(std::move(stream));
      }
    });
  });
  sortByName(*streams);
  std::vector<std::string> lines;
  lines.reserve(streams->size());
  for (const Stream &stream : *streams) lines.push_back(streamLine(stream));
  makeDirs(catalogDir_, typeDir(type));
  std::lock_guard<std::mutex> lock(storeMutex());
  writeLines(path, kCategoryFileTag, lines);
  lastCategory = LastCategory{path, streams};
  return streams;
}

std::string XtreamDirectClient::categoryName(const std::string &type, const std::string &categoryId) const {
  std::vector<StoredCategory> categories;
  if (readIndex(type, categories)) {
    for (const StoredCategory &category : categories) {
      if (category.id == categoryId) return category.name;
    }
  }
  return categoryId;
}

std::vector<MediaNode> XtreamDirectClient::recentlyAdded(const std::string &type) const {
  std::vector<std::string> lines;
  {
    std::lock_guard<std::mutex> lock(storeMutex());
    if (!readLines(typeDir(type) + "/" + kRecentFile, kRecentFileTag, lines)) return {};
  }
  std::vector<StoredCategory> categories;
  readIndex(type, categories);
  std::map<std::string, std::string> names;
  for (const StoredCategory &category : categories) names[category.id] = category.name;

  std::vector<MediaNode> nodes;
  for (const std::string &line : lines) {
    const std::size_t tab = line.find('\t');
    Stream stream;
    if (tab == std::string::npos || !streamFromLine(line.substr(tab + 1), stream)) continue;
    const std::string categoryId = line.substr(0, tab);
    const auto name = names.find(categoryId);
    nodes.push_back(streamNode(type, categoryId, name == names.end() ? categoryId : name->second, stream));
  }
  return nodes;
}

bool XtreamDirectClient::hasRecentLists() const {
  for (const char *type : kRecentTypes) {
    struct stat info {};
    if (stat((typeDir(type) + "/" + kRecentFile).c_str(), &info) != 0) return false;
  }
  return true;
}

void XtreamDirectClient::markRecentLists() const {
  for (const char *type : kRecentTypes) {
    const std::string path = typeDir(type) + "/" + kRecentFile;
    struct stat info {};
    if (stat(path.c_str(), &info) == 0) continue;
    makeDirs(catalogDir_, typeDir(type));
    std::lock_guard<std::mutex> lock(storeMutex());
    writeLines(path, kRecentFileTag, {});
  }
}

void XtreamDirectClient::removeStoredCatalog(const std::string &sourceUrl) {
  std::string root;
  try {
    root = XtreamDirectClient(sourceUrl).catalogDir_;
  } catch (const std::exception &) {
    return;
  }
  std::lock_guard<std::mutex> lock(storeMutex());
  lastCategory = LastCategory{};
  for (const char *type : kTypes) {
    const std::string dir = root + "/" + type;
    for (const std::string &name : listFiles(dir)) std::remove((dir + "/" + name).c_str());
    rmdir(dir.c_str());
  }
  rmdir(root.c_str());
}

// ---- Nodes -----------------------------------------------------------------------------------

std::string XtreamDirectClient::streamUrl(const std::string &type, const Stream &stream) const {
  const std::string account = "/" + username_ + "/" + password_ + "/" + stream.id;
  if (type == "movies") return baseUrl_ + "/movie" + account + "." + (stream.extension.empty() ? "mp4" : stream.extension);
  return baseUrl_ + "/live" + account + ".ts";
}

MediaNode XtreamDirectClient::streamNode(
  const std::string &type,
  const std::string &categoryId,
  const std::string &categoryName,
  const Stream &stream
) const {
  const std::string category = type + "/category/" + (categoryId.empty() ? "uncategorized" : categoryId);
  MediaNode node;
  node.title = stream.name;
  node.name = stream.name;
  node.type = type;
  node.logo = stream.logo;
  node.group = categoryName;
  node.groupId = categoryId;
  node.parentIds = {type, category};
  if (type == "series") {
    node.id = category + "/series/" + stream.id;
    node.kind = "folder";
    node.childCount = 1;
    node.hasChildren = true;
  } else {
    node.id = category + "/stream/" + stream.id;
    node.kind = "item";
    node.url = streamUrl(type, stream);
    node.playable = true;
    node.totalItems = 1;
    node.totalChannels = 1;
  }
  return node;
}

std::vector<MediaNode> XtreamDirectClient::loadRoots() const {
  std::vector<MediaNode> roots;
  downloadedBytes_ = 0;
  for (const char *type : kTypes) {
    MediaNode root;
    root.id = type;
    root.title = typeLabel(type);
    root.name = root.title;
    root.type = type;
    root.kind = "folder";

    for (const StoredCategory &category : refreshCatalog(type)) {
      root.totalItems += category.count;
      if (!category.listed || category.count <= 0) continue;
      MediaNode child;
      child.id = std::string(type) + "/category/" + category.id;
      child.title = category.name;
      child.name = category.name;
      child.type = type;
      child.kind = "folder";
      child.totalItems = category.count;
      child.totalChannels = category.count;
      child.childCount = category.count;
      child.hasChildren = true;
      root.children.push_back(std::move(child));
    }
    if (root.children.empty()) continue;
    root.totalChannels = root.totalItems;
    root.childCount = static_cast<int>(root.children.size());
    root.hasChildren = true;
    roots.push_back(std::move(root));
  }
  return roots;
}

NodeChildrenPage XtreamDirectClient::loadNodeChildren(const std::string &nodeId, int page, int pageSize) const {
  const NodePath path = parseNodeId(nodeId);
  if (path.categoryId.empty()) throw std::runtime_error("Unknown Xtream folder: " + nodeId);

  if (!path.seriesId.empty()) {
    std::vector<MediaNode> episodes = episodeNodes(path.categoryId, path.seriesId);
    return paginate(episodes.size(), page, pageSize, [&](std::size_t i) { return std::move(episodes[i]); });
  }

  const std::shared_ptr<const StreamList> streams = categoryStreams(path.type, path.categoryId);
  const std::string name = categoryName(path.type, path.categoryId);
  return paginate(streams->size(), page, pageSize, [&](std::size_t i) {
    return streamNode(path.type, path.categoryId, name, (*streams)[i]);
  });
}

std::vector<MediaNode> XtreamDirectClient::episodeNodes(const std::string &categoryId, const std::string &seriesId) const {
  const Json info = requestJson(apiUrl("get_series_info", "series_id", seriesId));
  throwIfAccountError(info);

  struct Episode {
    int season = 0;
    int number = 0;
    MediaNode node;
  };
  std::vector<Episode> episodes;

  auto addSeason = [&](const std::string &seasonKey, const Json &items) {
    if (!items.isArray()) return;
    for (const Json &item : items.asArray()) {
      const std::string id = firstText(item, {"id", "episode_id", "stream_id"});
      if (id.empty()) continue;
      const std::string season = text(item, "season");
      const std::string extension = text(item, "container_extension");
      Episode episode;
      episode.season = std::atoi((season.empty() ? seasonKey : season).c_str());
      episode.number = std::atoi(firstText(item, {"episode_num", "episode", "sort"}).c_str());
      MediaNode &node = episode.node;
      node.id = "series/category/" + categoryId + "/series/" + seriesId + "/episode/" + id;
      node.title = firstText(item, {"title", "name"});
      if (node.title.empty()) node.title = "Episode " + id;
      node.name = node.title;
      node.type = "series";
      node.kind = "item";
      node.url = baseUrl_ + "/series/" + username_ + "/" + password_ + "/" + id + "." + (extension.empty() ? "mp4" : extension);
      node.logo = text(item["info"], "movie_image");
      if (node.logo.empty()) node.logo = firstText(item, {"movie_image", "cover"});
      node.playable = true;
      node.totalItems = 1;
      node.totalChannels = 1;
      episodes.push_back(std::move(episode));
    }
  };
  // Usually {"1": [...], "2": [...]}; PHP sends a list of seasons when the keys are 0, 1, 2...
  const Json &seasons = info["episodes"];
  if (seasons.isObject()) {
    for (const auto &entry : seasons.asObject()) addSeason(entry.first, entry.second);
  } else if (seasons.isArray()) {
    int season = 0;
    for (const Json &items : seasons.asArray()) addSeason(std::to_string(season++), items);
  }

  std::stable_sort(episodes.begin(), episodes.end(), [](const Episode &a, const Episode &b) {
    return a.season != b.season ? a.season < b.season : a.number < b.number;
  });
  std::vector<MediaNode> nodes;
  nodes.reserve(episodes.size());
  for (Episode &episode : episodes) nodes.push_back(std::move(episode.node));
  return nodes;
}

NodeChildrenPage XtreamDirectClient::search(const std::string &query, const std::string &type, int page, int pageSize) const {
  const std::vector<std::string> words = searchWords(query);
  struct Match {
    int order = 0;
    int rank = 0;
    std::string key;
    MediaNode node;
  };
  std::vector<Match> matches;

  for (const char *catalogType : words.empty() ? std::vector<const char *>{} : std::vector<const char *>{"live", "movies", "series"}) {
    const bool live = std::strcmp(catalogType, "live") == 0;
    if (!type.empty() && type != catalogType && !(live && type == "radio")) continue;

    std::vector<StoredCategory> categories;
    if (!readIndex(catalogType, categories)) categories = refreshCatalog(catalogType);
    for (const StoredCategory &category : categories) {
      if (category.count <= 0) continue;
      std::vector<std::string> lines;
      {
        std::lock_guard<std::mutex> lock(storeMutex());
        if (!readLines(categoryPath(catalogType, category.id), kCategoryFileTag, lines)) continue;
      }
      for (const std::string &line : lines) {
        Stream stream;
        if (!streamFromLine(line, stream)) continue;
        const std::string streamType = stream.radio ? "radio" : catalogType;
        if (!type.empty() && type != streamType) continue;
        const int rank = searchRank(words, stream.name);
        if (rank < 0) continue;
        Match match;
        match.order = live ? (stream.radio ? 2 : 1) : (std::strcmp(catalogType, "movies") == 0 ? 3 : 4);
        match.rank = rank;
        match.key = sortKey(stream.name);
        match.node = streamNode(streamType, category.id, category.name, stream);
        matches.push_back(std::move(match));
      }
    }
  }

  std::stable_sort(matches.begin(), matches.end(), [](const Match &a, const Match &b) {
    if (a.order != b.order) return a.order < b.order;
    if (a.rank != b.rank) return a.rank < b.rank;
    return a.key < b.key;
  });
  return paginate(matches.size(), page, pageSize, [&](std::size_t i) { return std::move(matches[i].node); });
}

// ---- EPG and details -------------------------------------------------------------------------

EpgPage XtreamDirectClient::loadShortEpg(const std::string &streamId, int limit) const {
  const Json json = requestJson(
    apiUrl("get_short_epg", "stream_id", streamId) + "&limit=" + std::to_string(std::max(1, limit))
  );
  throwIfAccountError(json);

  EpgPage page;
  page.pageSize = std::max(1, limit);
  const Json &listings = json["epg_listings"].isArray() ? json["epg_listings"] : json;
  if (listings.isArray()) {
    for (const Json &item : listings.asArray()) {
      EpgProgram program;
      program.channelId = firstText(item, {"channel_id", "stream_id"});
      program.title = decodeMaybeBase64(firstText(item, {"title", "name"}));
      if (program.title.empty()) program.title = "Program";
      program.description = decodeMaybeBase64(firstText(item, {"description", "desc"}));
      // The timestamps are absolute; "start"/"end" are in the server's own time zone.
      program.start = firstText(item, {"start_timestamp", "start"});
      program.stop = firstText(item, {"stop_timestamp", "end_timestamp", "end", "stop"});
      if (!program.start.empty()) page.programs.push_back(std::move(program));
    }
  }
  page.totalPrograms = static_cast<int>(page.programs.size());
  return page;
}

VodDetails XtreamDirectClient::loadMovieInfo(const std::string &vodId) const {
  const Json json = requestJson(apiUrl("get_vod_info", "vod_id", vodId));
  throwIfAccountError(json);
  const Json &info = json["info"];
  const Json &movie = json["movie_data"];
  VodDetails details;
  details.title = firstText(movie, {"name", "title"});
  if (details.title.empty()) details.title = firstText(info, {"name", "title"});
  details.description = firstText(info, {"description", "plot", "overview"});
  details.posterUrl = firstText(info, {"movie_image", "cover_big"});
  if (details.posterUrl.empty()) details.posterUrl = firstText(movie, {"stream_icon", "cover"});
  details.releaseDate = firstText(info, {"releaseDate", "release_date", "releasedate"});
  return details;
}

VodDetails XtreamDirectClient::loadSeriesInfo(const std::string &seriesId) const {
  const Json json = requestJson(apiUrl("get_series_info", "series_id", seriesId));
  throwIfAccountError(json);
  const Json &info = json["info"];
  VodDetails details;
  details.title = firstText(info, {"name", "title"});
  details.description = firstText(info, {"plot", "description", "overview"});
  details.posterUrl = firstText(info, {"cover", "cover_big", "stream_icon", "movie_image"});
  details.releaseDate = firstText(info, {"releaseDate", "release_date", "first_air_date"});
  return details;
}

bool XtreamDirectClient::isCategoryNodeId(const std::string &nodeId) {
  const NodePath path = parseNodeId(nodeId);
  return !path.categoryId.empty() && path.seriesId.empty();
}

std::string XtreamDirectClient::streamIdForChannel(const Channel &channel) {
  if (allDigits(channel.streamId)) return channel.streamId;
  // Node ids end in /stream/345; favorite ids contain the node id.
  const std::string marker = "/stream/";
  const std::size_t pos = channel.id.find(marker);
  std::string digits;
  if (pos != std::string::npos) {
    for (std::size_t i = pos + marker.size(); i < channel.id.size() && std::isdigit(static_cast<unsigned char>(channel.id[i])); ++i) {
      digits.push_back(channel.id[i]);
    }
  }
  if (!digits.empty()) return digits;
  // .../live/user/pass/345.ts
  const std::size_t slash = channel.url.rfind('/');
  if (slash == std::string::npos) return {};
  const std::string file = channel.url.substr(slash + 1);
  const std::string name = file.substr(0, file.find('.'));
  return allDigits(name) ? name : "";
}

} // namespace nstv
