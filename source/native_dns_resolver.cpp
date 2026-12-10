// DNS over TCP with a process-wide cache, for every getaddrinfo() in the app (libcurl and FFmpeg
// included) through the linker's --wrap=getaddrinfo (see Makefile.switch); getnameinfo is wrapped too,
// see __wrap_getnameinfo.
//
// Why: the Switch resolver only speaks UDP. On the network this was diagnosed on, 60-90% of UDP DNS
// packets were lost (TCP and ICMP were fine), so each lookup stalled 5-10 s on resolver retries:
// streams took 10-25 s to start and API calls hit their timeouts, while browsers (own resolver,
// DNS over HTTPS) opened the same channels instantly. Resolving over TCP and caching the answer
// removes that dependency.
//
// The system (UDP) resolver is only a last resort: a host that does not exist (NXDOMAIN / no A
// record) is answered at once from the TCP reply, a host resolved before keeps its last address
// when a TCP lookup fails (stale-if-error), and the cache survives restarts in a file on the SD
// card. Concurrent lookups of the same host share one query, and at most two sockets race per
// lookup: the Switch has few BSD sessions and a fixed socket buffer pool, and lookups that took
// 14 ms timed out after 4 s while a stream was connecting.

#ifdef __SWITCH__

#include "nstv/log.hpp"

#include <arpa/inet.h>
#include <fcntl.h>
#include <netdb.h>
#include <netinet/in.h>
#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>

#include <algorithm>
#include <cerrno>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <iterator>
#include <mutex>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

extern "C" int __real_getaddrinfo(const char *node, const char *service, const struct addrinfo *hints,
                                  struct addrinfo **res);
extern "C" int __wrap_getaddrinfo(const char *node, const char *service, const struct addrinfo *hints,
                                  struct addrinfo **res);

namespace {

// Raced in order; at most kMaxRacingSockets are connecting at once, the rest are reserves started
// when an attempt fails or the race step elapses with a free slot.
constexpr const char *kDnsServers[] = {"1.1.1.1", "8.8.8.8", "1.0.0.1", "8.8.4.4"};
constexpr size_t kMaxRacingSockets = 2;
constexpr int kRaceStepMs = 500;          // start a connection to the next server this often
constexpr int kLookupBudgetMs = 4000;     // connect + query
constexpr int kMinTtlSeconds = 120;
constexpr int kMaxTtlSeconds = 1800;
constexpr int kMinNegativeTtlSeconds = 60;
constexpr int kMaxNegativeTtlSeconds = 300;
constexpr int kRetryBackoffMs = 5000;     // after a failed TCP lookup, don't retry it for this long
constexpr int kConnectCopies = 3;         // staggered parallel connects, see __wrap_getaddrinfo
constexpr const char *kCachePath = "sdmc:/switch/kbore/dns-cache.txt";
constexpr const char *kCacheTmpPath = "sdmc:/switch/kbore/dns-cache.tmp";
constexpr int kPersistIntervalMs = 30000;
constexpr size_t kMaxPersistedEntries = 512;

struct CacheEntry {
  std::string ip;               // last known address; kept after expiry for stale-if-error
  bool negative = false;        // host does not exist (NXDOMAIN or no A record)
  long long expiresMs = 0;      // steady clock; the answer is fresh until then
  long long expiresEpoch = 0;   // wall clock, for the persisted file
  long long retryAfterMs = 0;   // steady clock; a TCP lookup failed recently
};

struct ResolverState {
  std::mutex mutex;
  std::condition_variable inflightDone;
  std::unordered_map<std::string, CacheEntry> cache;
  std::unordered_set<std::string> inflight;
  bool loaded = false;
  bool dirty = false;
  long long lastPersistMs = 0;
};

ResolverState &state() {
  static ResolverState s;
  return s;
}

std::mutex &persistMutex() {
  static std::mutex mutex;
  return mutex;
}

long long nowMs() {
  return std::chrono::duration_cast<std::chrono::milliseconds>(
           std::chrono::steady_clock::now().time_since_epoch())
    .count();
}

long long nowEpoch() {
  return static_cast<long long>(std::time(nullptr));
}

std::string lowerAscii(const char *text) {
  std::string out(text);
  for (char &c : out) {
    if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
  }
  while (!out.empty() && out.back() == '.') out.pop_back();
  return out;
}

bool isNumericHost(const char *node) {
  in_addr v4{};
  // libnx has no IPv6 types; any literal with ':' is an IPv6 address (or not a host name).
  return inet_pton(AF_INET, node, &v4) == 1 || std::strchr(node, ':') != nullptr;
}

bool isValidIpv4(const std::string &ip) {
  in_addr v4{};
  return inet_pton(AF_INET, ip.c_str(), &v4) == 1;
}

// --- persisted cache ------------------------------------------------------------------------

// Called with the state mutex held, once. Entries still valid by the wall clock are fresh; the
// rest are kept as stale fallbacks for a failed TCP lookup.
void loadPersistedLocked(ResolverState &s) {
  if (s.loaded) return;
  s.loaded = true;
  FILE *file = std::fopen(kCachePath, "r");
  if (!file) return;
  const long long epoch = nowEpoch();
  const long long steady = nowMs();
  char host[256] = {};
  char ip[32] = {};
  long long expiresEpoch = 0;
  size_t loaded = 0;
  while (std::fscanf(file, "%255s %31s %lld", host, ip, &expiresEpoch) == 3) {
    if (!isValidIpv4(ip)) continue;
    CacheEntry entry;
    entry.ip = ip;
    entry.expiresEpoch = expiresEpoch;
    const long long left = expiresEpoch - epoch;
    entry.expiresMs = (left > 0 && left <= kMaxTtlSeconds) ? steady + left * 1000LL : 0;
    s.cache.emplace(host, std::move(entry));
    ++loaded;
  }
  std::fclose(file);
  nstv::logLinef("[KBORE][NETWORK][DNS] loaded %zu cached host(s) from SD", loaded);
}

void persistSnapshot(std::vector<std::pair<std::string, CacheEntry>> entries) {
  std::lock_guard<std::mutex> lock(persistMutex());
  std::sort(entries.begin(), entries.end(), [](const auto &a, const auto &b) {
    return a.second.expiresEpoch > b.second.expiresEpoch;
  });
  if (entries.size() > kMaxPersistedEntries) entries.resize(kMaxPersistedEntries);
  FILE *file = std::fopen(kCacheTmpPath, "w");
  if (!file) return;
  bool ok = true;
  for (const auto &item : entries) {
    if (std::fprintf(file, "%s %s %lld\n", item.first.c_str(), item.second.ip.c_str(),
                     item.second.expiresEpoch) < 0) {
      ok = false;
      break;
    }
  }
  if (std::fclose(file) != 0) ok = false;
  if (!ok) {
    std::remove(kCacheTmpPath);
    return;
  }
  // The SD card's FAT driver does not replace an existing file on rename.
  std::remove(kCachePath);
  if (std::rename(kCacheTmpPath, kCachePath) != 0) std::remove(kCacheTmpPath);
}

// Writes the cache to the SD card at most every kPersistIntervalMs, outside the state mutex.
void maybePersist() {
  ResolverState &s = state();
  std::vector<std::pair<std::string, CacheEntry>> snapshot;
  {
    std::lock_guard<std::mutex> lock(s.mutex);
    const long long now = nowMs();
    if (!s.dirty || (s.lastPersistMs != 0 && now - s.lastPersistMs < kPersistIntervalMs)) return;
    s.dirty = false;
    s.lastPersistMs = now;
    for (const auto &item : s.cache) {
      if (!item.second.negative && !item.second.ip.empty()) snapshot.emplace_back(item);
    }
  }
  persistSnapshot(std::move(snapshot));
}

// --- DNS over TCP ---------------------------------------------------------------------------

bool waitFd(int fd, short events, long long deadlineMs) {
  for (;;) {
    const long long left = deadlineMs - nowMs();
    if (left <= 0) return false;
    pollfd pfd{fd, events, 0};
    const int ret = poll(&pfd, 1, static_cast<int>(std::min<long long>(left, 250)));
    if (ret > 0) return (pfd.revents & (events | POLLERR | POLLHUP)) != 0;
    if (ret < 0 && errno != EINTR) return false;
  }
}

bool sendAll(int fd, const uint8_t *data, size_t size, long long deadlineMs) {
  size_t sent = 0;
  while (sent < size) {
    if (!waitFd(fd, POLLOUT, deadlineMs)) return false;
    const ssize_t n = send(fd, data + sent, size - sent, 0);
    if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR)) continue;
    if (n <= 0) return false;
    sent += static_cast<size_t>(n);
  }
  return true;
}

bool recvAll(int fd, uint8_t *data, size_t size, long long deadlineMs) {
  size_t got = 0;
  while (got < size) {
    if (!waitFd(fd, POLLIN, deadlineMs)) return false;
    const ssize_t n = recv(fd, data + got, size - got, 0);
    if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR)) continue;
    if (n <= 0) return false;
    got += static_cast<size_t>(n);
  }
  return true;
}

std::vector<uint8_t> buildQuery(const std::string &host, uint16_t id) {
  std::vector<uint8_t> q = {
    static_cast<uint8_t>(id >> 8), static_cast<uint8_t>(id & 0xff),
    0x01, 0x00,  // recursion desired
    0x00, 0x01,  // QDCOUNT
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
  };
  size_t start = 0;
  while (start <= host.size()) {
    size_t dot = host.find('.', start);
    if (dot == std::string::npos) dot = host.size();
    const size_t len = dot - start;
    if (len == 0 || len > 63) return {};
    q.push_back(static_cast<uint8_t>(len));
    q.insert(q.end(), host.begin() + static_cast<long>(start), host.begin() + static_cast<long>(dot));
    start = dot + 1;
  }
  q.push_back(0);
  q.insert(q.end(), {0x00, 0x01, 0x00, 0x01});  // QTYPE A, QCLASS IN
  return q;
}

bool skipName(const std::vector<uint8_t> &msg, size_t &pos) {
  while (pos < msg.size()) {
    const uint8_t len = msg[pos];
    if ((len & 0xc0) == 0xc0) {
      pos += 2;
      return pos <= msg.size();
    }
    pos += 1;
    if (len == 0) return true;
    pos += len;
  }
  return false;
}

enum class Answer {
  Address,   // ip/ttl set
  Negative,  // NXDOMAIN, or NOERROR without an A record; ttl set
  Failed,    // no usable reply (transport error, SERVFAIL, REFUSED, malformed)
};

uint32_t readU32(const std::vector<uint8_t> &msg, size_t pos) {
  return (uint32_t(msg[pos]) << 24) | (uint32_t(msg[pos + 1]) << 16) | (uint32_t(msg[pos + 2]) << 8) |
         uint32_t(msg[pos + 3]);
}

// First A record of the answer section (CNAME chains come resolved in the same answer). A negative
// reply takes its TTL from the SOA in the authority section (RFC 2308), or 0 when there is none.
Answer parseAnswer(const std::vector<uint8_t> &msg, uint16_t id, std::string &ip, int &ttl) {
  if (msg.size() < 12) return Answer::Failed;
  if (((msg[0] << 8) | msg[1]) != id) return Answer::Failed;
  if ((msg[2] & 0x80) == 0) return Answer::Failed;  // not a response
  if (msg[2] & 0x02) return Answer::Failed;         // truncated
  const int rcode = msg[3] & 0x0f;
  if (rcode != 0 && rcode != 3) return Answer::Failed;  // SERVFAIL, REFUSED, ...
  const int qd = (msg[4] << 8) | msg[5];
  const int an = (msg[6] << 8) | msg[7];
  const int ns = (msg[8] << 8) | msg[9];
  size_t pos = 12;
  for (int i = 0; i < qd; ++i) {
    if (!skipName(msg, pos)) return Answer::Failed;
    pos += 4;
  }
  for (int i = 0; i < an + ns; ++i) {
    if (!skipName(msg, pos) || pos + 10 > msg.size()) return Answer::Failed;
    const int type = (msg[pos] << 8) | msg[pos + 1];
    const int rrTtl = static_cast<int>(std::min<uint32_t>(readU32(msg, pos + 4), 0x7fffffff));
    const int rdLen = (msg[pos + 8] << 8) | msg[pos + 9];
    pos += 10;
    if (pos + static_cast<size_t>(rdLen) > msg.size()) return Answer::Failed;
    if (i < an) {
      if (rcode == 0 && type == 1 && rdLen == 4) {
        char text[16] = {};  // INET_ADDRSTRLEN
        if (!inet_ntop(AF_INET, &msg[pos], text, sizeof(text))) return Answer::Failed;
        ip = text;
        ttl = rrTtl;
        return Answer::Address;
      }
    } else if (type == 6) {  // SOA: negative TTL = min(RR TTL, SOA MINIMUM)
      int minimum = rrTtl;
      if (rdLen >= 20) {
        minimum = static_cast<int>(std::min<uint32_t>(readU32(msg, pos + rdLen - 4), 0x7fffffff));
      }
      ttl = std::min(rrTtl, minimum);
      return Answer::Negative;
    }
    pos += static_cast<size_t>(rdLen);
  }
  ttl = 0;
  return Answer::Negative;
}

// Connects to whichever DNS server answers first. Attempts are staggered (kRaceStepMs apart) so a
// lost SYN costs a fraction of a second instead of the Switch's ~3 s retransmission timeout, with
// at most kMaxRacingSockets connecting at the same time.
int connectRace(long long deadlineMs) {
  constexpr size_t kServers = std::size(kDnsServers);
  pollfd pfds[kServers];
  size_t started = 0;
  int winner = -1;
  long long nextStartMs = nowMs();

  auto active = [&]() {
    size_t count = 0;
    for (size_t i = 0; i < started; ++i) {
      if (pfds[i].fd >= 0) ++count;
    }
    return count;
  };

  while (winner < 0 && nowMs() < deadlineMs) {
    const size_t connecting = active();
    const bool slotFree = connecting < kMaxRacingSockets;
    // Start the next server when the step elapsed with a free slot, or at once if nothing is
    // connecting (the previous attempts failed fast).
    if (started < kServers && slotFree && (connecting == 0 || nowMs() >= nextStartMs)) {
      int fd = socket(AF_INET, SOCK_STREAM, 0);
      if (fd >= 0) {
        fcntl(fd, F_SETFL, fcntl(fd, F_GETFL, 0) | O_NONBLOCK);
        sockaddr_in addr{};
        addr.sin_family = AF_INET;
        addr.sin_port = htons(53);
        inet_pton(AF_INET, kDnsServers[started], &addr.sin_addr);
        const int ret = connect(fd, reinterpret_cast<sockaddr *>(&addr), sizeof(addr));
        if (ret == 0) {
          winner = fd;
          fd = -1;
        } else if (errno != EINPROGRESS) {
          close(fd);
          fd = -1;
        }
      }
      pfds[started] = pollfd{fd, POLLOUT, 0};
      ++started;
      nextStartMs = nowMs() + kRaceStepMs;
      if (winner >= 0) break;
      continue;
    }

    if (active() == 0 && started >= kServers) break;  // every server failed

    long long waitMs = deadlineMs - nowMs();
    if (started < kServers) waitMs = std::min(waitMs, nextStartMs - nowMs());
    waitMs = std::max(0LL, std::min(waitMs, 250LL));
    const int ready = poll(pfds, started, static_cast<int>(waitMs));
    if (ready <= 0) continue;
    for (size_t i = 0; i < started && winner < 0; ++i) {
      if (pfds[i].fd < 0 || !pfds[i].revents) continue;
      int soError = 0;
      socklen_t len = sizeof(soError);
      if (getsockopt(pfds[i].fd, SOL_SOCKET, SO_ERROR, &soError, &len) == 0 && soError == 0) {
        winner = pfds[i].fd;
      } else {
        close(pfds[i].fd);
      }
      pfds[i].fd = -1;
    }
  }

  for (size_t i = 0; i < started; ++i) {
    if (pfds[i].fd >= 0) close(pfds[i].fd);
  }
  return winner;
}

Answer queryOverTcp(const std::string &host, std::string &ip, int &ttl) {
  const uint16_t id = static_cast<uint16_t>(nowMs() & 0xffff);
  const std::vector<uint8_t> query = buildQuery(host, id);
  if (query.empty()) return Answer::Failed;

  const long long deadline = nowMs() + kLookupBudgetMs;
  const int fd = connectRace(deadline);
  if (fd < 0) return Answer::Failed;

  Answer result = Answer::Failed;
  std::vector<uint8_t> framed = {static_cast<uint8_t>(query.size() >> 8),
                                 static_cast<uint8_t>(query.size() & 0xff)};
  framed.insert(framed.end(), query.begin(), query.end());
  uint8_t lenBuf[2] = {};
  if (sendAll(fd, framed.data(), framed.size(), deadline) && recvAll(fd, lenBuf, 2, deadline)) {
    std::vector<uint8_t> answer((lenBuf[0] << 8) | lenBuf[1]);
    if (!answer.empty() && recvAll(fd, answer.data(), answer.size(), deadline)) {
      result = parseAnswer(answer, id, ip, ttl);
    }
  }
  close(fd);
  return result;
}

// --- lookup -----------------------------------------------------------------------------------

enum class Lookup {
  Address,   // use ip
  NoHost,    // the host does not exist
  System,    // no address known: ask the system resolver
};

Lookup resolveHost(const std::string &host, std::string &ip) {
  ResolverState &s = state();
  std::unique_lock<std::mutex> lock(s.mutex);
  loadPersistedLocked(s);

  for (;;) {
    const long long now = nowMs();
    auto it = s.cache.find(host);
    if (it != s.cache.end()) {
      const CacheEntry &entry = it->second;
      if (entry.expiresMs > now) {
        if (entry.negative) return Lookup::NoHost;
        if (!entry.ip.empty()) {
          ip = entry.ip;
          return Lookup::Address;
        }
      }
    }

    // Another thread is already asking for this host: wait for its answer instead of racing
    // more sockets for the same name.
    if (s.inflight.count(host)) {
      s.inflightDone.wait_for(lock, std::chrono::milliseconds(kLookupBudgetMs + 1000));
      continue;
    }

    if (it != s.cache.end() && it->second.retryAfterMs > now) {
      // A TCP lookup failed moments ago: don't pay for another one yet.
      if (!it->second.ip.empty() && !it->second.negative) {
        ip = it->second.ip;
        return Lookup::Address;
      }
      return Lookup::System;
    }
    break;
  }

  s.inflight.insert(host);
  lock.unlock();

  const long long started = nowMs();
  std::string answerIp;
  int ttl = 0;
  const Answer answer = queryOverTcp(host, answerIp, ttl);
  const long long elapsed = nowMs() - started;

  lock.lock();
  s.inflight.erase(host);
  CacheEntry &entry = s.cache[host];
  const long long now = nowMs();
  Lookup result = Lookup::System;
  bool persist = false;

  switch (answer) {
    case Answer::Address: {
      const int keep = std::clamp(ttl, kMinTtlSeconds, kMaxTtlSeconds);
      entry = CacheEntry{answerIp, false, now + keep * 1000LL, nowEpoch() + keep, 0};
      s.dirty = true;
      persist = true;
      ip = answerIp;
      result = Lookup::Address;
      nstv::logLinef("[KBORE][NETWORK][DNS] %s -> %s via TCP in %lld ms (cached %d s)", host.c_str(),
                     answerIp.c_str(), elapsed, keep);
      break;
    }
    case Answer::Negative: {
      const int keep = std::clamp(ttl, kMinNegativeTtlSeconds, kMaxNegativeTtlSeconds);
      entry = CacheEntry{std::string(), true, now + keep * 1000LL, 0, 0};
      result = Lookup::NoHost;
      nstv::logLinef("[KBORE][NETWORK][DNS] %s does not exist (NXDOMAIN/no A) via TCP in %lld ms (cached %d s)",
                     host.c_str(), elapsed, keep);
      break;
    }
    case Answer::Failed:
      entry.retryAfterMs = now + kRetryBackoffMs;
      if (!entry.ip.empty() && !entry.negative) {
        ip = entry.ip;
        result = Lookup::Address;
        nstv::logLinef("[KBORE][NETWORK][DNS] TCP lookup failed for %s after %lld ms; using stale %s",
                       host.c_str(), elapsed, entry.ip.c_str());
      } else {
        entry.negative = false;
        nstv::logLinef("[KBORE][NETWORK][DNS] TCP lookup failed for %s after %lld ms; no address known, "
                       "using system resolver",
                       host.c_str(), elapsed);
      }
      break;
  }

  lock.unlock();
  s.inflightDone.notify_all();
  if (persist) maybePersist();
  return result;
}

}  // namespace

extern "C" int __wrap_getaddrinfo(const char *node, const char *service, const struct addrinfo *hints,
                                  struct addrinfo **res) {
  // Only IPv4/unspecified name lookups go over TCP; the Switch has no IPv6 route anyway.
  const bool wantsV4 = !hints || hints->ai_family == AF_UNSPEC || hints->ai_family == AF_INET;
  const bool numericOnly = hints && (hints->ai_flags & AI_NUMERICHOST);
  if (!node || !*node || !wantsV4 || numericOnly || isNumericHost(node)) {
    return __real_getaddrinfo(node, service, hints, res);
  }

  const std::string host = lowerAscii(node);
  if (host == "localhost" || host.find('.') == std::string::npos) {
    return __real_getaddrinfo(node, service, hints, res);
  }

  std::string ip;
  const Lookup lookup = resolveHost(host, ip);
  if (lookup == Lookup::NoHost) {
    if (res) *res = nullptr;
    return EAI_NONAME;
  }

  if (lookup == Lookup::Address) {
    addrinfo numericHints{};
    if (hints) numericHints = *hints;
    numericHints.ai_family = AF_INET;
    numericHints.ai_flags = (hints ? hints->ai_flags : 0) | AI_NUMERICHOST;
    numericHints.ai_flags &= ~AI_CANONNAME;
    const int ret = __real_getaddrinfo(ip.c_str(), service, &numericHints, res);
    if (ret == 0) {
      // Return the address kConnectCopies times. FFmpeg's connect (ff_connect_parallel) then starts
      // a new attempt every 200 ms (up to 3 at once) and keeps the first that answers. On a network
      // that drops the first SYN of a connection this replaces the Switch's ~3 s / 6 s / 12 s SYN
      // retransmission backoff (a PC retries after 1 s, which is why browsers felt fast). The
      // extra sockets are closed as soon as one connects. libnx's freeaddrinfo frees node by node
      // along ai_next, so chaining separate results is safe.
      addrinfo *tail = *res;
      for (int copy = 1; copy < kConnectCopies; ++copy) {
        while (tail->ai_next) tail = tail->ai_next;
        addrinfo *more = nullptr;
        if (__real_getaddrinfo(ip.c_str(), service, &numericHints, &more) != 0 || !more) break;
        tail->ai_next = more;
      }
      return 0;
    }
  }

  return __real_getaddrinfo(node, service, hints, res);
}

// libnx's getnameinfo ignores NI_NUMERICHOST / NI_NUMERICSERV and does a reverse (PTR) lookup
// through the system's UDP resolver. FFmpeg's connect loop (ff_connect_parallel) calls it with
// those flags before every connection attempt and after each success, only to print the address,
// so every connect, including to the IP of a redirect, waited on UDP DNS that this network
// loses. Seen in the stage trace as "Starting connection attempt to
// server-13-33-128-88.gig52.r.cloudfront.net port https". Answer numeric requests locally.
extern "C" int __real_getnameinfo(const struct sockaddr *sa, socklen_t salen, char *host, socklen_t hostlen,
                                  char *serv, socklen_t servlen, int flags);
extern "C" int __wrap_getnameinfo(const struct sockaddr *sa, socklen_t salen, char *host, socklen_t hostlen,
                                  char *serv, socklen_t servlen, int flags) {
  const bool wantsHost = host && hostlen > 0;
  const bool wantsServ = serv && servlen > 0;
  const bool numericHost = !wantsHost || (flags & NI_NUMERICHOST);
  const bool numericServ = !wantsServ || (flags & NI_NUMERICSERV);
  if (!sa || sa->sa_family != AF_INET || salen < static_cast<socklen_t>(sizeof(sockaddr_in)) || !numericHost ||
      !numericServ || (!wantsHost && !wantsServ)) {
    return __real_getnameinfo(sa, salen, host, hostlen, serv, servlen, flags);
  }

  const auto *in = reinterpret_cast<const sockaddr_in *>(sa);
  if (wantsHost && !inet_ntop(AF_INET, &in->sin_addr, host, hostlen)) return EAI_OVERFLOW;
  if (wantsServ) {
    const int written = std::snprintf(serv, servlen, "%u", static_cast<unsigned>(ntohs(in->sin_port)));
    if (written < 0 || written >= static_cast<int>(servlen)) return EAI_OVERFLOW;
  }
  return 0;
}

#endif  // __SWITCH__
