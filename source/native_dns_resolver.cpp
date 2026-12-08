// DNS over TCP with a process-wide cache, for every getaddrinfo() in the app (libcurl and FFmpeg
// included) through the linker's --wrap=getaddrinfo (see Makefile.switch).
//
// Why: the Switch resolver only speaks UDP. On the network this was diagnosed on, 60-90% of UDP DNS
// packets were lost (TCP and ICMP were fine), so each lookup stalled 5-10 s on resolver retries:
// streams took 10-25 s to start and API calls hit their timeouts, while browsers (own resolver,
// DNS over HTTPS) opened the same channels instantly. Resolving over TCP and caching the answer
// removes that dependency. Any failure falls back to the system resolver.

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
#include <cstdint>
#include <cstring>
#include <iterator>
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>

extern "C" int __real_getaddrinfo(const char *node, const char *service, const struct addrinfo *hints,
                                  struct addrinfo **res);
extern "C" int __wrap_getaddrinfo(const char *node, const char *service, const struct addrinfo *hints,
                                  struct addrinfo **res);

namespace {

constexpr const char *kDnsServers[] = {"1.1.1.1", "8.8.8.8", "1.0.0.1", "8.8.4.4"};
constexpr int kRaceStepMs = 300;          // start a connection to the next server this often
constexpr int kLookupBudgetMs = 4000;     // connect + query, before falling back to the system
constexpr int kMinTtlSeconds = 120;
constexpr int kMaxTtlSeconds = 1800;
constexpr int kFailureBackoffSeconds = 30;
constexpr int kConnectCopies = 3;           // staggered parallel connects, see below  // after TCP fails for a host, use the system resolver

struct CacheEntry {
  std::string ip;        // empty: TCP lookup failed recently
  long long expiresMs = 0;
};

std::mutex &cacheMutex() {
  static std::mutex mutex;
  return mutex;
}

std::unordered_map<std::string, CacheEntry> &cache() {
  static std::unordered_map<std::string, CacheEntry> entries;
  return entries;
}

long long nowMs() {
  return std::chrono::duration_cast<std::chrono::milliseconds>(
           std::chrono::steady_clock::now().time_since_epoch())
    .count();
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

// First A record of the answer section (CNAME chains come resolved in the same answer).
bool parseAnswer(const std::vector<uint8_t> &msg, uint16_t id, std::string &ip, int &ttl) {
  if (msg.size() < 12) return false;
  if (((msg[0] << 8) | msg[1]) != id) return false;
  if ((msg[3] & 0x0f) != 0) return false;  // RCODE
  const int qd = (msg[4] << 8) | msg[5];
  const int an = (msg[6] << 8) | msg[7];
  size_t pos = 12;
  for (int i = 0; i < qd; ++i) {
    if (!skipName(msg, pos)) return false;
    pos += 4;
  }
  for (int i = 0; i < an; ++i) {
    if (!skipName(msg, pos) || pos + 10 > msg.size()) return false;
    const int type = (msg[pos] << 8) | msg[pos + 1];
    const int rrTtl = static_cast<int>((uint32_t(msg[pos + 4]) << 24) | (uint32_t(msg[pos + 5]) << 16) |
                                       (uint32_t(msg[pos + 6]) << 8) | uint32_t(msg[pos + 7]));
    const int rdLen = (msg[pos + 8] << 8) | msg[pos + 9];
    pos += 10;
    if (pos + static_cast<size_t>(rdLen) > msg.size()) return false;
    if (type == 1 && rdLen == 4) {
      char text[16] = {};  // INET_ADDRSTRLEN
      if (!inet_ntop(AF_INET, &msg[pos], text, sizeof(text))) return false;
      ip = text;
      ttl = rrTtl;
      return true;
    }
    pos += static_cast<size_t>(rdLen);
  }
  return false;
}

// Connects to whichever DNS server answers first. Attempts are staggered (kRaceStepMs apart) so a
// lost SYN costs a fraction of a second instead of the Switch's ~3 s retransmission timeout.
int connectRace(long long deadlineMs) {
  int fds[std::size(kDnsServers)];
  pollfd pfds[std::size(kDnsServers)];
  size_t started = 0;
  int winner = -1;
  long long nextStartMs = nowMs();

  while (winner < 0 && nowMs() < deadlineMs) {
    if (started < std::size(kDnsServers) && nowMs() >= nextStartMs) {
      const int fd = socket(AF_INET, SOCK_STREAM, 0);
      if (fd >= 0) {
        fcntl(fd, F_SETFL, fcntl(fd, F_GETFL, 0) | O_NONBLOCK);
        sockaddr_in addr{};
        addr.sin_family = AF_INET;
        addr.sin_port = htons(53);
        inet_pton(AF_INET, kDnsServers[started], &addr.sin_addr);
        const int ret = connect(fd, reinterpret_cast<sockaddr *>(&addr), sizeof(addr));
        if (ret == 0) {
          winner = fd;
          fds[started] = -1;
        } else if (errno == EINPROGRESS) {
          fds[started] = fd;
        } else {
          close(fd);
          fds[started] = -1;
        }
      } else {
        fds[started] = -1;
      }
      pfds[started] = pollfd{fds[started], POLLOUT, 0};
      ++started;
      nextStartMs = nowMs() + kRaceStepMs;
      if (winner >= 0) break;
    }

    long long waitMs = deadlineMs - nowMs();
    if (started < std::size(kDnsServers)) waitMs = std::min(waitMs, nextStartMs - nowMs());
    waitMs = std::max(0LL, std::min(waitMs, 250LL));
    const int ready = poll(pfds, started, static_cast<int>(waitMs));
    if (ready <= 0) continue;
    for (size_t i = 0; i < started && winner < 0; ++i) {
      if (pfds[i].fd < 0 || !pfds[i].revents) continue;
      int soError = 0;
      socklen_t len = sizeof(soError);
      if (getsockopt(pfds[i].fd, SOL_SOCKET, SO_ERROR, &soError, &len) == 0 && soError == 0) {
        winner = pfds[i].fd;
        fds[i] = -1;
      } else {
        close(pfds[i].fd);
        fds[i] = -1;
        pfds[i].fd = -1;
      }
    }
  }

  for (size_t i = 0; i < started; ++i) {
    if (fds[i] >= 0) close(fds[i]);
  }
  return winner;
}

bool queryOverTcp(const std::string &host, std::string &ip, int &ttl) {
  const uint16_t id = static_cast<uint16_t>(nowMs() & 0xffff);
  const std::vector<uint8_t> query = buildQuery(host, id);
  if (query.empty()) return false;

  const long long deadline = nowMs() + kLookupBudgetMs;
  const int fd = connectRace(deadline);
  if (fd < 0) return false;

  bool ok = false;
  std::vector<uint8_t> framed = {static_cast<uint8_t>(query.size() >> 8),
                                 static_cast<uint8_t>(query.size() & 0xff)};
  framed.insert(framed.end(), query.begin(), query.end());
  uint8_t lenBuf[2] = {};
  if (sendAll(fd, framed.data(), framed.size(), deadline) && recvAll(fd, lenBuf, 2, deadline)) {
    std::vector<uint8_t> answer((lenBuf[0] << 8) | lenBuf[1]);
    ok = !answer.empty() && recvAll(fd, answer.data(), answer.size(), deadline) &&
         parseAnswer(answer, id, ip, ttl);
  }
  close(fd);
  return ok;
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
  if (host == "localhost") {
    return __real_getaddrinfo(node, service, hints, res);
  }

  std::string ip;
  bool skipTcp = false;
  {
    std::lock_guard<std::mutex> lock(cacheMutex());
    auto it = cache().find(host);
    if (it != cache().end() && it->second.expiresMs > nowMs()) {
      ip = it->second.ip;
      skipTcp = ip.empty();
    }
  }

  if (ip.empty() && !skipTcp) {
    const long long started = nowMs();
    int ttl = 0;
    if (!queryOverTcp(host, ip, ttl)) ip.clear();
    const long long elapsed = nowMs() - started;
    std::lock_guard<std::mutex> lock(cacheMutex());
    if (!ip.empty()) {
      const int keep = std::clamp(ttl, kMinTtlSeconds, kMaxTtlSeconds);
      cache()[host] = CacheEntry{ip, nowMs() + keep * 1000LL};
      nstv::logLinef("[KBORE][NETWORK][DNS] %s -> %s via TCP in %lld ms (cached %d s)", host.c_str(), ip.c_str(),
                     elapsed, keep);
    } else {
      cache()[host] = CacheEntry{std::string(), nowMs() + kFailureBackoffSeconds * 1000LL};
      nstv::logLinef("[KBORE][NETWORK][DNS] TCP lookup failed for %s after %lld ms; using system resolver",
                     host.c_str(), elapsed);
    }
  }

  if (!ip.empty()) {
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

#endif  // __SWITCH__
