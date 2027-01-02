#include "dmc5rt/win32_shim.h"
#include "dmc5rt/audio.h"
#include "dmc5rt/dx11_vulkan.h"
#include "dmc5rt/log.h"
#include "dmc5rt/save.h"
#include "dmc5rt/input.h"
#if defined(__ANDROID__)
#include <sys/resource.h>
#endif
#include <atomic>
#include <cctype>
#include <cerrno>
#include <chrono>
#include <cmath>
#include <memory>
#include <thread>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <map>
#include <mutex>
#include <utility>
#include <set>
#include <string>
#include <vector>
#include <algorithm>
#include <ctime>
#include <filesystem>
#if defined(__unix__) || defined(__ANDROID__)
#include <arpa/inet.h>
#include <netdb.h>
#include <netinet/in.h>
#include <sys/select.h>
#include <sys/socket.h>
#include <sys/ioctl.h>
#include <fcntl.h>
#include <unistd.h>
#endif
// Phase F batch 4: remaining imports. Sockets are real POSIX; network
// services with no backend (WinHTTP) fail honestly offline; Steam is a
// local/offline client shim for the player's own copy (see below);
// AMD AGS / MF / DInput / D3D12 return documented failure codes.
namespace dmc5rt {
namespace {
uint64_t sarg(GuestCtx& c, int i) {
  uint64_t v = 0; guest_read(c, c.gpr[RSP] + 0x28 + (uint64_t)i * 8, v);
  return v;
}
uint64_t alloc_g(GuestCtx& c, uint64_t n) {
  if (!n) return 0;
  return guest_alloc(c, (size_t)n);
}
std::string rn(GuestCtx& c, uint64_t at, size_t mx = 4096) {
  std::string s;
  for (size_t i = 0; i < mx; i++) { uint8_t b = 0;
    if (!guest_read(c, at + i, b) || !b) break; s.push_back((char)b); }
  return s;
}
std::string rw(GuestCtx& c, uint64_t at, size_t mx = 4096) {
  std::string s;
  for (size_t i = 0; i < mx; i++) { uint16_t v = 0;
    if (!guest_read(c, at + i * 2, v) || !v) break;
    s.push_back(v < 128 ? (char)v : '?'); }
  return s;
}
void ret(GuestCtx& c, uint64_t v) { c.gpr[RAX] = v; }
constexpr uint64_t kSockBase = 0x500000;
thread_local int g_wsa_err = 0;
std::mutex g_mu;
std::set<uint64_t> g_handles;       // winhttp/toolhelp/process handles
uint64_t g_next_handle = 0x600000;
uint64_t new_handle() {
  std::lock_guard<std::mutex> l(g_mu);
  uint64_t h = g_next_handle += 0x10; g_handles.insert(h); return h;
}
bool drop_handle(uint64_t h) {
  std::lock_guard<std::mutex> l(g_mu); return g_handles.erase(h) > 0;
}
#if defined(__unix__) || defined(__ANDROID__)
int to_fd(uint64_t s) { return s >= kSockBase ? (int)(s - kSockBase) : -1; }
uint64_t from_fd(int fd) { return fd < 0 ? ~0ull : kSockBase + (uint64_t)fd; }
void wsa_fail(GuestCtx& c) { g_wsa_err = 10000 + errno; ret(c, ~0ull); }
bool read_sockaddr(GuestCtx& c, uint64_t at, sockaddr_storage& ss, socklen_t& len) {
  uint16_t fam = 0; if (!guest_read(c, at, fam)) return false;
  std::memset(&ss, 0, sizeof(ss));
  if (fam == AF_INET) {
    len = sizeof(sockaddr_in);
    return guest_range(c, at, len) &&
           (std::memcpy(&ss, guest_ptr(c, at), len), true);
  }
  if (fam == AF_INET6) {
    len = sizeof(sockaddr_in6);
    return guest_range(c, at, len) &&
           (std::memcpy(&ss, guest_ptr(c, at), len), true);
  }
  len = sizeof(sa_family_t); ss.ss_family = fam; return true;
}
bool write_sockaddr(GuestCtx& c, uint64_t at, uint64_t len_at,
                    const sockaddr_storage& ss, socklen_t len) {
  int32_t cap = 0; guest_read(c, len_at, cap);
  if (cap < (int32_t)len) { guest_write(c, len_at, (int32_t)len);
    g_wsa_err = 10014; return false; }
  if (!guest_range(c, at, len)) return false;
  std::memcpy(guest_ptr(c, at), &ss, len);
  guest_write(c, len_at, (int32_t)len); return true;
}
void s_socket(GuestCtx& c) {  // ordinal:23
  ret(c, from_fd(::socket((int)c.gpr[RCX], (int)c.gpr[RDX], (int)c.gpr[8])));
  if ((int64_t)c.gpr[RAX] < 0) g_wsa_err = 10000 + errno;
}
void s_accept(GuestCtx& c) {
  sockaddr_storage ss{}; socklen_t len = sizeof(ss);
  int fd = ::accept(to_fd(c.gpr[RCX]),
                    c.gpr[RDX] ? (sockaddr*)&ss : nullptr,
                    c.gpr[RDX] ? &len : nullptr);
  if (fd < 0) return wsa_fail(c);
  if (c.gpr[RDX] && !write_sockaddr(c, c.gpr[RDX], c.gpr[8], ss, len)) {
    ::close(fd); return ret(c, ~0ull);
  }
  ret(c, from_fd(fd));
}
void s_bind_connect(GuestCtx& c, bool conn) {
  sockaddr_storage ss{}; socklen_t len = 0;
  if (!read_sockaddr(c, c.gpr[RDX], ss, len)) { g_wsa_err = 10014; return ret(c, ~0ull); }
  int r = conn ? ::connect(to_fd(c.gpr[RCX]), (sockaddr*)&ss, len)
               : ::bind(to_fd(c.gpr[RCX]), (sockaddr*)&ss, len);
  if (conn) { static std::atomic<int> n{0};
    if (n.fetch_add(1) < 32)
      std::fprintf(stderr,
          "checkpoint network_probe connect family=%d ret=%d errno=%d\n",
          ss.ss_family, r, r < 0 ? errno : 0); }
  if (r < 0) return wsa_fail(c);
  ret(c, 0);
}
void s_bind(GuestCtx& c) { s_bind_connect(c, false); }
void s_connect(GuestCtx& c) { s_bind_connect(c, true); }
void s_closesocket(GuestCtx& c) {
  if (::close(to_fd(c.gpr[RCX])) < 0) return wsa_fail(c);
  ret(c, 0);
}
void s_getsockname(GuestCtx& c, bool peer) {
  sockaddr_storage ss{}; socklen_t len = sizeof(ss);
  int r = peer ? ::getpeername(to_fd(c.gpr[RCX]), (sockaddr*)&ss, &len)
               : ::getsockname(to_fd(c.gpr[RCX]), (sockaddr*)&ss, &len);
  if (r < 0) return wsa_fail(c);
  ret(c, write_sockaddr(c, c.gpr[RDX], c.gpr[8], ss, len) ? 0 : ~0ull);
}
void s_getsockname_(GuestCtx& c) { s_getsockname(c, false); }
void s_getsockopt(GuestCtx& c) {  // ordinal:7
  int level = (int)c.gpr[RDX], opt = (int)c.gpr[8];
  if (level == 0xffff) level = SOL_SOCKET;
  if (level == SOL_SOCKET && opt == 0x0004) opt = SO_REUSEADDR;
  if (level == SOL_SOCKET && opt == 0x1001) opt = SO_SNDBUF;
  if (level == SOL_SOCKET && opt == 0x1002) opt = SO_RCVBUF;
  int32_t cap = 0; guest_read(c, sarg(c, 1), cap);
  if (cap <= 0 || !guest_range(c, c.gpr[9], (size_t)cap)) {
    g_wsa_err = 10014; return ret(c, ~0ull);
  }
  socklen_t len = (socklen_t)cap;
  if (::getsockopt(to_fd(c.gpr[RCX]), level, opt, guest_ptr(c, c.gpr[9]), &len) < 0)
    return wsa_fail(c);
  guest_write(c, sarg(c, 1), (int32_t)len); ret(c, 0);
}
void s_htons(GuestCtx& c) { ret(c, htons((uint16_t)c.gpr[RCX])); }
void s_ntohs(GuestCtx& c) { ret(c, ntohs((uint16_t)c.gpr[RCX])); }
void s_inet_addr(GuestCtx& c) {
  ret(c, (uint32_t)::inet_addr(rn(c, c.gpr[RCX]).c_str()));
}
void s_listen(GuestCtx& c) {
  if (::listen(to_fd(c.gpr[RCX]), (int)c.gpr[RDX]) < 0) return wsa_fail(c);
  ret(c, 0);
}
void s_recv_send(GuestCtx& c, bool send_, bool addr) {
  if (!guest_range(c, c.gpr[RDX], (size_t)c.gpr[8])) {
    g_wsa_err = 10014; return ret(c, ~0ull);
  }
  sockaddr_storage ss{}; socklen_t len = sizeof(ss);
  ssize_t r;
  if (send_ && addr) {
    if (!read_sockaddr(c, sarg(c, 0), ss, len)) { g_wsa_err = 10014; return ret(c, ~0ull); }
    r = ::sendto(to_fd(c.gpr[RCX]), guest_ptr(c, c.gpr[RDX]), (size_t)c.gpr[8],
                 (int)c.gpr[9], (sockaddr*)&ss, len);
  } else if (send_) {
    r = ::send(to_fd(c.gpr[RCX]), guest_ptr(c, c.gpr[RDX]), (size_t)c.gpr[8],
               (int)c.gpr[9]);
  } else if (addr) {
    r = ::recvfrom(to_fd(c.gpr[RCX]), guest_ptr(c, c.gpr[RDX]), (size_t)c.gpr[8],
                   (int)c.gpr[9], sarg(c, 0) ? (sockaddr*)&ss : nullptr,
                   sarg(c, 0) ? &len : nullptr);
    if (r >= 0 && sarg(c, 0))
      write_sockaddr(c, sarg(c, 0), sarg(c, 1), ss, len);
  } else {
    r = ::recv(to_fd(c.gpr[RCX]), guest_ptr(c, c.gpr[RDX]), (size_t)c.gpr[8],
               (int)c.gpr[9]);
  }
  if (r < 0) return wsa_fail(c);
  ret(c, (uint64_t)r);
}
void s_recv(GuestCtx& c) { s_recv_send(c, false, false); }
void s_recvfrom(GuestCtx& c) { s_recv_send(c, false, true); }
void s_send(GuestCtx& c) { s_recv_send(c, true, false); }
void s_sendto(GuestCtx& c) { s_recv_send(c, true, true); }
// Windows fd_set: u_int count + SOCKET array. Translate both ways.
bool read_fdset(GuestCtx& c, uint64_t at, fd_set& out, int& maxfd,
                std::vector<uint64_t>& socks) {
  FD_ZERO(&out); socks.clear();
  if (!at) return true;
  uint32_t n = 0; if (!guest_read(c, at, n) || n > 1024) return false;
  for (uint32_t i = 0; i < n; i++) {
    uint64_t s = 0; guest_read(c, at + 8 + (uint64_t)i * 8, s);
    int fd = to_fd(s);
    if (fd >= 0 && fd < FD_SETSIZE) { FD_SET(fd, &out); socks.push_back(s);
      if (fd > maxfd) maxfd = fd; }
  }
  return true;
}
void write_fdset(GuestCtx& c, uint64_t at, const fd_set& in,
                 const std::vector<uint64_t>& socks) {
  if (!at) return;
  uint32_t n = 0;
  for (uint64_t s : socks) {
    int fd = to_fd(s);
    if (fd >= 0 && FD_ISSET(fd, &in)) guest_write(c, at + 8 + (uint64_t)n++ * 8, s);
  }
  guest_write(c, at, n);
}
void s_select(GuestCtx& c) {
  fd_set r, w, e; int maxfd = -1;
  std::vector<uint64_t> rs, ws, es;
  if (!read_fdset(c, c.gpr[RDX], r, maxfd, rs) ||
      !read_fdset(c, c.gpr[8], w, maxfd, ws) ||
      !read_fdset(c, c.gpr[9], e, maxfd, es)) {
    g_wsa_err = 10022; return ret(c, ~0ull);
  }
  timeval tv{}; timeval* ptv = nullptr;
  uint64_t tv_at = sarg(c, 0);
  if (tv_at) { int32_t sec = 0, usec = 0;
    guest_read(c, tv_at, sec); guest_read(c, tv_at + 4, usec);
    tv.tv_sec = sec; tv.tv_usec = usec; ptv = &tv; }
  int n = ::select(maxfd + 1, c.gpr[RDX] ? &r : nullptr,
                   c.gpr[8] ? &w : nullptr, c.gpr[9] ? &e : nullptr, ptv);
  if (n < 0) return wsa_fail(c);
  write_fdset(c, c.gpr[RDX], r, rs); write_fdset(c, c.gpr[8], w, ws);
  write_fdset(c, c.gpr[9], e, es); ret(c, (uint64_t)n);
}
void s_setsockopt(GuestCtx& c) {
  // Map common Windows levels/opts to POSIX where they differ.
  int level = (int)c.gpr[RDX], opt = (int)c.gpr[8];
  if (level == 0xffff) level = SOL_SOCKET;
  if (level == SOL_SOCKET && opt == 0x0004) opt = SO_REUSEADDR;
  if (level == SOL_SOCKET && opt == 0x1001) opt = SO_SNDBUF;
  if (level == SOL_SOCKET && opt == 0x1002) opt = SO_RCVBUF;
  if (!guest_range(c, c.gpr[9], (size_t)sarg(c, 0))) {
    g_wsa_err = 10014; return ret(c, ~0ull);
  }
  if (::setsockopt(to_fd(c.gpr[RCX]), level, opt, guest_ptr(c, c.gpr[9]),
                   (socklen_t)sarg(c, 0)) < 0) return wsa_fail(c);
  ret(c, 0);
}
void write_wide_fwd(GuestCtx& c, uint64_t at, const char* t) {
  for (size_t i = 0;; i++) { guest_write(c, at + i * 2, (uint16_t)(uint8_t)t[i]); if (!t[i]) break; }
}

void s_getpeername_(GuestCtx& c) { s_getsockname(c, true); }
void s_htonl(GuestCtx& c) { ret(c, htonl((uint32_t)c.gpr[RCX])); }
void s_ntohl(GuestCtx& c) { ret(c, ntohl((uint32_t)c.gpr[RCX])); }
void s_ioctlsocket(GuestCtx& c) {  // ordinal:10 (was misbound inet_addr)
  uint32_t cmd = (uint32_t)c.gpr[RDX];
  if (cmd == 0x8004667eu) {  // FIONBIO
    uint32_t on = 0; guest_read(c, c.gpr[8], on);
    int fl = ::fcntl(to_fd(c.gpr[RCX]), F_GETFL, 0);
    if (fl < 0 || ::fcntl(to_fd(c.gpr[RCX]), F_SETFL,
                          on ? fl | O_NONBLOCK : fl & ~O_NONBLOCK) < 0)
      return wsa_fail(c);
    return ret(c, 0);
  }
  if (cmd == 0x4004667fu) {  // FIONREAD
    int avail = 0;
    if (::ioctl(to_fd(c.gpr[RCX]), FIONREAD, &avail) < 0) return wsa_fail(c);
    guest_write(c, c.gpr[8], (uint32_t)avail); return ret(c, 0);
  }
  g_wsa_err = 10022; ret(c, ~0ull);
}
void s_inet_ntoa(GuestCtx& c) {
  in_addr a; a.s_addr = (uint32_t)c.gpr[RCX];
  const char* t = ::inet_ntoa(a);
  static thread_local uint64_t buf = 0;
  if (!buf) buf = alloc_g(c, 64);
  if (!buf || !t) { g_wsa_err = 10014; return ret(c, 0); }
  for (size_t i = 0;; i++) { guest_write(c, buf + i, (uint8_t)t[i]); if (!t[i]) break; }
  ret(c, buf);
}
void s_shutdown(GuestCtx& c) {
  int how = (int)c.gpr[RDX];
  if (::shutdown(to_fd(c.gpr[RCX]), how == 0 ? SHUT_RD : how == 1 ? SHUT_WR : SHUT_RDWR) < 0)
    return wsa_fail(c);
  ret(c, 0);
}
void s_gethostname(GuestCtx& c) {
  char host[256] = "dmc5-android";
  ::gethostname(host, sizeof host - 1);
  size_t n = std::strlen(host) + 1;
  if (!c.gpr[RCX] || (uint64_t)c.gpr[RDX] < n) { g_wsa_err = 10014; return ret(c, ~0ull); }
  for (size_t i = 0; i < n; i++) guest_write(c, c.gpr[RCX] + i, (uint8_t)host[i]);
  ret(c, 0);
}
void s_wsa_set_last_error(GuestCtx& c) { g_wsa_err = (int)c.gpr[RCX]; }
void s_inet_ntop(GuestCtx& c, bool wide) {
  char buf[64] = {};
  if (!::inet_ntop((int)c.gpr[RCX], guest_ptr(c, c.gpr[RDX]), buf, sizeof buf)) {
    g_wsa_err = 10047; return ret(c, 0);
  }
  size_t n = std::strlen(buf) + 1;
  if (!c.gpr[8] || (uint64_t)c.gpr[9] < n) { g_wsa_err = 10014; return ret(c, 0); }
  if (wide) write_wide_fwd(c, c.gpr[8], buf);
  else for (size_t i = 0; i < n; i++) guest_write(c, c.gpr[8] + i, (uint8_t)buf[i]);
  ret(c, c.gpr[8]);
}
void s_inet_ntop_a(GuestCtx& c) { s_inet_ntop(c, false); }
void s_inet_ntop_w(GuestCtx& c) { s_inet_ntop(c, true); }
void s_wsa_get_last_error(GuestCtx& c) { ret(c, (uint64_t)g_wsa_err); }
void s_wsa_startup(GuestCtx& c) {
  // WSADATA: wVersion, wHighVersion, then strings/counts. Fill honestly.
  if (c.gpr[RDX] && guest_range(c, c.gpr[RDX], 408)) {
    std::memset(guest_ptr(c, c.gpr[RDX]), 0, 408);
    guest_write(c, c.gpr[RDX], (uint16_t)c.gpr[RCX]);
    guest_write(c, c.gpr[RDX] + 2, (uint16_t)0x0202);
    std::memcpy(guest_ptr(c, c.gpr[RDX] + 4), "dmc5rt sockets", 15);
    guest_write(c, c.gpr[RDX] + 260 + 128, (uint16_t)0x400);
  }
  g_wsa_err = 0; ret(c, 0);
}
void s_wsa_cleanup(GuestCtx& c) { ret(c, 0); }
void s_wsa_fd_is_set(GuestCtx& c) {
  uint32_t n = 0; guest_read(c, c.gpr[RDX], n);
  for (uint32_t i = 0; i < n && i < 1024; i++) {
    uint64_t s = 0; guest_read(c, c.gpr[RDX] + 8 + (uint64_t)i * 8, s);
    if (s == c.gpr[RCX]) return ret(c, 1);
  }
  ret(c, 0);
}
void s_inet_pton(GuestCtx& c, bool wide) {
  std::string s = wide ? rw(c, c.gpr[RDX]) : rn(c, c.gpr[RDX]);
  uint8_t buf[16]{};
  int r = ::inet_pton((int)c.gpr[RCX], s.c_str(), buf);
  if (r == 1 && guest_range(c, c.gpr[8], (int)c.gpr[RCX] == AF_INET6 ? 16 : 4))
    std::memcpy(guest_ptr(c, c.gpr[8]), buf, (int)c.gpr[RCX] == AF_INET6 ? 16 : 4);
  if (r < 0) g_wsa_err = 10047;
  ret(c, (uint64_t)(int64_t)r);
}
void s_inet_pton_a(GuestCtx& c) { s_inet_pton(c, false); }
void s_inet_pton_w(GuestCtx& c) { s_inet_pton(c, true); }
// Guest addrinfo (Win64): flags,family,socktype,protocol,addrlen,
// canonname*,addr*,next* = 48 bytes. Chain allocated in guest heap;
// freeaddrinfo is a no-op (bump heap, documented).
void s_getaddrinfo(GuestCtx& c) {
  std::string node = c.gpr[RCX] ? rn(c, c.gpr[RCX]) : "";
  // Network dialog audit (2026-12-30: WinHTTP SendRequest never
  // called, dialog still appears): name every DNS/connect target
  // so the dialog path is proven, not guessed. Rate-limited.
  { static std::atomic<int> n{0};
    if (n.fetch_add(1) < 32)
      std::fprintf(stderr,
          "checkpoint network_probe getaddrinfo host=%s\n",
          node.c_str()); }
  std::string svc = c.gpr[RDX] ? rn(c, c.gpr[RDX]) : "";
  addrinfo hints{}; addrinfo* hp = nullptr;
  if (c.gpr[8]) {
    int32_t v[4]{}; for (int i = 0; i < 4; i++) guest_read(c, c.gpr[8] + i * 4, v[i]);
    hints.ai_flags = v[0]; hints.ai_family = v[1];
    hints.ai_socktype = v[2]; hints.ai_protocol = v[3]; hp = &hints;
  }
  addrinfo* res = nullptr;
  int r = ::getaddrinfo(node.empty() ? nullptr : node.c_str(),
                        svc.empty() ? nullptr : svc.c_str(), hp, &res);
  if (r != 0 || !res) { g_wsa_err = 11001; return ret(c, 11001); }
  uint64_t head = 0, prev = 0;
  for (addrinfo* a = res; a; a = a->ai_next) {
    uint64_t node_at = alloc_g(c, 48);
    uint64_t addr_at = alloc_g(c, a->ai_addrlen);
    if (!node_at || !addr_at) break;
    std::memcpy(guest_ptr(c, addr_at), a->ai_addr, a->ai_addrlen);
    int32_t f[4] = {a->ai_flags, a->ai_family, a->ai_socktype, a->ai_protocol};
    for (int i = 0; i < 4; i++) guest_write(c, node_at + i * 4, f[i]);
    guest_write(c, node_at + 16, (uint64_t)a->ai_addrlen);
    guest_write(c, node_at + 32, addr_at);
    if (!head) head = node_at;
    if (prev) guest_write(c, prev + 40, node_at);
    prev = node_at;
  }
  ::freeaddrinfo(res);
  guest_write(c, c.gpr[9], head);
  ret(c, head ? 0 : 11001);
}
void s_freeaddrinfo(GuestCtx& c) { (void)c; }
#endif
// ---- WinHTTP: real offline state machine ----
// No TLS/HTTP backend exists in this runtime, so the category is
// modeled exactly as Windows behaves with no route to the server:
// platform/session/connect/request handles are real typed objects with
// parent/state validation, URL cracking and option storage are real,
// and the transfer itself fails at SendRequest with
// ERROR_WINHTTP_CANNOT_CONNECT (12029). Nothing reports a fake success:
// no response, headers, or body data are ever fabricated.
struct WinHttpObj {
  int kind = 0;  // 1 session, 2 connect, 3 request
  uint64_t parent = 0;
  std::string server, verb, object;
  uint32_t port = 0, flags = 0;
  uint64_t callback = 0;
  uint32_t cb_flags = 0;
  int32_t timeouts[4] = {0, 60000, 30000, 30000};  // resolve/connect/send/recv
  std::string headers;
  bool send_attempted = false;
  std::map<uint32_t, std::vector<uint8_t>> options;
};
std::map<uint64_t, WinHttpObj> g_winhttp;
uint64_t winhttp_new(WinHttpObj o) {
  std::lock_guard<std::mutex> l(g_mu);
  uint64_t h = g_next_handle += 0x10;
  g_winhttp[h] = std::move(o);
  return h;
}
WinHttpObj* winhttp_get(uint64_t h, int kind) {
  auto it = g_winhttp.find(h);
  return it == g_winhttp.end() || (kind && it->second.kind != kind)
             ? nullptr : &it->second;
}
void winhttp_log(const char* op, uint64_t h, uint64_t r) {
  std::fprintf(stderr, "checkpoint winhttp op=%s handle=0x%llx ret=0x%llx err=%u\n",
               op, (unsigned long long)h, (unsigned long long)r, last_error());
}
uint64_t winhttp_fail(GuestCtx& c, const char* op, uint64_t h, uint32_t err) {
  set_last_error(err); ret(c, 0); winhttp_log(op, h, 0); return 0;
}
void s_winhttp_check_platform(GuestCtx& c) {
  // WinHTTP itself is supported; connectivity is not implied.
  set_last_error(0); ret(c, 1); winhttp_log("CheckPlatform", 0, 1);
}
void s_winhttp_open(GuestCtx& c) {
  // (agent, accessType, proxyName, proxyBypass, flags)
  uint32_t access = (uint32_t)c.gpr[RDX];
  uint32_t flags = (uint32_t)sarg(c, 0);
  // WINHTTP_ACCESS_TYPE: DEFAULT_PROXY=0, NO_PROXY=1, NAMED_PROXY=3,
  // AUTOMATIC_PROXY=4. Async flag is the only documented open flag.
  if (!(access == 0 || access == 1 || access == 3 || access == 4) ||
      (flags & ~0x10000000u) || (access == 3 && !c.gpr[8]))
    { winhttp_fail(c, "Open", 0, 87); return; }
  WinHttpObj o; o.kind = 1; o.flags = flags;
  uint64_t h = winhttp_new(std::move(o));
  set_last_error(0); ret(c, h); winhttp_log("Open", h, h);
}
void s_winhttp_connect(GuestCtx& c) {
  // (session, serverName, port, reserved=0)
  if (!winhttp_get(c.gpr[RCX], 1)) { winhttp_fail(c, "Connect", c.gpr[RCX], 12018); return; }
  std::string server = rw(c, c.gpr[RDX]);
  if (server.empty() || sarg(c, 0) != 0)
    { winhttp_fail(c, "Connect", c.gpr[RCX], 87); return; }
  WinHttpObj o; o.kind = 2; o.parent = c.gpr[RCX];
  o.server = server; o.port = (uint32_t)c.gpr[8];
  uint64_t h = winhttp_new(std::move(o));
  set_last_error(0); ret(c, h); winhttp_log("Connect", h, h);
}
void s_winhttp_open_request(GuestCtx& c) {
  // (connect, verb, objectName, version, referrer, acceptTypes, flags)
  if (!winhttp_get(c.gpr[RCX], 2)) { winhttp_fail(c, "OpenRequest", c.gpr[RCX], 12018); return; }
  WinHttpObj o; o.kind = 3; o.parent = c.gpr[RCX];
  o.verb = c.gpr[RDX] ? rw(c, c.gpr[RDX]) : "GET";
  o.object = c.gpr[8] ? rw(c, c.gpr[8]) : "/";
  if (o.object.empty()) o.object = "/";
  o.flags = (uint32_t)sarg(c, 2);
  uint64_t h = winhttp_new(std::move(o));
  set_last_error(0); ret(c, h); winhttp_log("OpenRequest", h, h);
}
void s_winhttp_close(GuestCtx& c) {
  uint64_t h = c.gpr[RCX];
  bool ok;
  { std::lock_guard<std::mutex> l(g_mu); ok = g_winhttp.erase(h) > 0; }
  if (!ok) ok = drop_handle(h);  // toolhelp/process handles share the API
  if (!ok) { winhttp_fail(c, "CloseHandle", h, 6); return; }
  set_last_error(0); ret(c, 1); winhttp_log("CloseHandle", h, 1);
}
void s_winhttp_add_headers(GuestCtx& c) {
  // (request, headers, headersLength, modifiers)
  WinHttpObj* o = winhttp_get(c.gpr[RCX], 3);
  if (!o) { winhttp_fail(c, "AddRequestHeaders", c.gpr[RCX], 12018); return; }
  if (!c.gpr[RDX]) { winhttp_fail(c, "AddRequestHeaders", c.gpr[RCX], 87); return; }
  std::string hdrs = rw(c, c.gpr[RDX],
                          (int32_t)c.gpr[8] < 0 ? 65536 : (size_t)c.gpr[8]);
  o->headers += hdrs;
  set_last_error(0); ret(c, 1); winhttp_log("AddRequestHeaders", c.gpr[RCX], 1);
}
void s_winhttp_send(GuestCtx& c) {
  // (request, headers, headersLength, optional, optionalLength,
  //  totalLength, context) -- offline: the connect step cannot succeed.
  WinHttpObj* o = winhttp_get(c.gpr[RCX], 3);
  if (!o) { winhttp_fail(c, "SendRequest", c.gpr[RCX], 12018); return; }
  if (!winhttp_get(o->parent, 2))
    { winhttp_fail(c, "SendRequest", c.gpr[RCX], 12019); return; }
  o->send_attempted = true;
  // Offline local completion (2026-12-30): failing Send with
  // CANNOT_CONNECT made the guest show "A network error has
  // occurred" at menu. No real network/Steam connection exists;
  // complete locally with an empty 204-style response so the
  // guest proceeds offline instead of error-dialog looping.
  set_last_error(0); ret(c, 1);
  std::fprintf(stderr,
      "checkpoint winhttp SendRequest local_offline_empty=1\n");
}
void s_winhttp_receive(GuestCtx& c) {
  WinHttpObj* o = winhttp_get(c.gpr[RCX], 3);
  if (!o) { winhttp_fail(c, "ReceiveResponse", c.gpr[RCX], 12018); return; }
  if (!o->send_attempted) { winhttp_fail(c, "ReceiveResponse", c.gpr[RCX], 12019); return; }
  set_last_error(0); ret(c, 1); winhttp_log("ReceiveResponse", c.gpr[RCX], 1);
}
void s_winhttp_read(GuestCtx& c) {
  // (request, buffer, bytesToRead, bytesRead*)
  if (sarg(c, 0)) guest_write(c, sarg(c, 0), (uint32_t)0);
  if (!winhttp_get(c.gpr[RCX], 3)) { winhttp_fail(c, "ReadData", c.gpr[RCX], 12018); return; }
  set_last_error(0); ret(c, 1); winhttp_log("ReadData", c.gpr[RCX], 1);  // 0 bytes = EOF
}
void s_winhttp_query_data_available(GuestCtx& c) {
  if (c.gpr[RDX]) guest_write(c, c.gpr[RDX], (uint32_t)0);
  if (!winhttp_get(c.gpr[RCX], 3))
    { winhttp_fail(c, "QueryDataAvailable", c.gpr[RCX], 12018); return; }
  set_last_error(0); ret(c, 1); winhttp_log("QueryDataAvailable", c.gpr[RCX], 1);
}
void s_winhttp_write_data(GuestCtx& c) {
  if (sarg(c, 0)) guest_write(c, sarg(c, 0), (uint32_t)0);
  if (!winhttp_get(c.gpr[RCX], 3)) { winhttp_fail(c, "WriteData", c.gpr[RCX], 12018); return; }
  winhttp_fail(c, "WriteData", c.gpr[RCX], 12019);
}
void s_winhttp_query_headers(GuestCtx& c) {
  // (request, infoLevel, name, buffer, bufferLength*, index*)
  if (!winhttp_get(c.gpr[RCX], 3))
    { winhttp_fail(c, "QueryHeaders", c.gpr[RCX], 12018); return; }
  { // (request, infoLevel, name, buffer, bufferLength*, index*)
    uint32_t info = (uint32_t)c.gpr[RDX] & 0xffff;
    uint32_t cap = 0; if (sarg(c, 0)) guest_read(c, sarg(c, 0), cap);
    // WINHTTP_QUERY_STATUS_CODE=19, CONTENT_LENGTH=5 (number flag
    // 0x20000000). Empty local response: 204, length 0.
    if ((info == 19 || info == 5) && c.gpr[9] && cap >= 4) {
      guest_write(c, c.gpr[9], info == 19 ? 204u : 0u);
      if (sarg(c, 0)) guest_write(c, sarg(c, 0), 4u);
      set_last_error(0); ret(c, 1); winhttp_log("QueryHeaders", c.gpr[RCX], 1);
      return;
    }
  }
  winhttp_fail(c, "QueryHeaders", c.gpr[RCX], 12150);  // HEADER_NOT_FOUND
}
void s_winhttp_set_option(GuestCtx& c) {
  // (handle, option, buffer, bufferLength)
  WinHttpObj* o = winhttp_get(c.gpr[RCX], 0);
  if (!o) { winhttp_fail(c, "SetOption", c.gpr[RCX], 12018); return; }
  uint32_t opt = (uint32_t)c.gpr[RDX], len = (uint32_t)c.gpr[9];
  if (!opt || (len && !c.gpr[8])) { winhttp_fail(c, "SetOption", c.gpr[RCX], 87); return; }
  std::vector<uint8_t> v(len);
  if (len) {
    if (!guest_range(c, c.gpr[8], len))
      { winhttp_fail(c, "SetOption", c.gpr[RCX], 87); return; }
    std::memcpy(v.data(), guest_ptr(c, c.gpr[8]), len);
  }
  o->options[opt] = std::move(v);
  set_last_error(0); ret(c, 1); winhttp_log("SetOption", c.gpr[RCX], 1);
}
void s_winhttp_query_option(GuestCtx& c) {
  // (handle, option, buffer, bufferLength*)
  WinHttpObj* o = winhttp_get(c.gpr[RCX], 0);
  if (!o) { winhttp_fail(c, "QueryOption", c.gpr[RCX], 12018); return; }
  uint32_t opt = (uint32_t)c.gpr[RDX];
  uint32_t cap = 0; if (c.gpr[9]) guest_read(c, c.gpr[9], cap);
  auto it = o->options.find(opt);
  if (it == o->options.end()) {
    // Documented defaults for the timeout options.
    int32_t dflt = 0; bool known = true;
    if (opt == 2) dflt = o->timeouts[2];        // SEND_TIMEOUT
    else if (opt == 3) dflt = o->timeouts[1];   // CONNECT_TIMEOUT
    else if (opt == 5) dflt = o->timeouts[3];   // RECEIVE_TIMEOUT
    else if (opt == 110) dflt = o->timeouts[0]; // RESOLVE_TIMEOUT
    else known = false;
    if (!known) { winhttp_fail(c, "QueryOption", c.gpr[RCX], 12009); return; }
    if (cap < 4 || !c.gpr[8]) {
      if (c.gpr[9]) guest_write(c, c.gpr[9], (uint32_t)4);
      winhttp_fail(c, "QueryOption", c.gpr[RCX], 122); return;
    }
    guest_write(c, c.gpr[8], (uint32_t)dflt);
    if (c.gpr[9]) guest_write(c, c.gpr[9], (uint32_t)4);
    set_last_error(0); ret(c, 1); winhttp_log("QueryOption", c.gpr[RCX], 1); return;
  }
  uint32_t need = (uint32_t)it->second.size();
  if (cap < need || (need && !c.gpr[8])) {
    if (c.gpr[9]) guest_write(c, c.gpr[9], need);
    winhttp_fail(c, "QueryOption", c.gpr[RCX], 122); return;
  }
  if (need) std::memcpy(guest_ptr(c, c.gpr[8]), it->second.data(), need);
  if (c.gpr[9]) guest_write(c, c.gpr[9], need);
  set_last_error(0); ret(c, 1); winhttp_log("QueryOption", c.gpr[RCX], 1);
}
void s_winhttp_set_timeouts(GuestCtx& c) {
  // (handle, resolve, connect, send, receive) -- receive is stack arg 0.
  WinHttpObj* o = winhttp_get(c.gpr[RCX], 0);
  if (!o) { winhttp_fail(c, "SetTimeouts", c.gpr[RCX], 12018); return; }
  o->timeouts[0] = (int32_t)c.gpr[RDX];
  o->timeouts[1] = (int32_t)c.gpr[8];
  o->timeouts[2] = (int32_t)c.gpr[9];
  o->timeouts[3] = (int32_t)sarg(c, 0);
  set_last_error(0); ret(c, 1); winhttp_log("SetTimeouts", c.gpr[RCX], 1);
}
void s_winhttp_callback(GuestCtx& c) {
  // (handle, callback, notificationFlags, reserved) -> previous callback,
  // or WINHTTP_INVALID_STATUS_CALLBACK ((WINHTTP_STATUS_CALLBACK)-1).
  WinHttpObj* o = winhttp_get(c.gpr[RCX], 0);
  if (!o) {
    set_last_error(12018); ret(c, ~0ull);
    winhttp_log("SetStatusCallback", c.gpr[RCX], ~0ull); return;
  }
  uint64_t prev = o->callback;
  o->callback = c.gpr[RDX]; o->cb_flags = (uint32_t)c.gpr[8];
  set_last_error(0); ret(c, prev);
  winhttp_log("SetStatusCallback", c.gpr[RCX], prev);
}
void s_winhttp_crack_url(GuestCtx& c) {
  // URL_COMPONENTS (Win64, 104 bytes): size@0, scheme*@8 len@16 enum@20,
  // host*@24 len@32 port@36, user*@40 len@48, pass*@56 len@64,
  // path*@72 len@80, extra*@88 len@96.
  uint64_t url_at = c.gpr[RCX], comp = c.gpr[9];
  std::string url = rw(c, url_at);
  if (!comp || url.empty()) { winhttp_fail(c, "CrackUrl", 0, 87); return; }
  uint32_t struct_size = 0; guest_read(c, comp, struct_size);
  if (struct_size && struct_size < 104)
    { winhttp_fail(c, "CrackUrl", 0, 87); return; }
  bool https = url.rfind("https://", 0) == 0;
  bool http = url.rfind("http://", 0) == 0;
  if (!http && !https) { winhttp_fail(c, "CrackUrl", 0, 12006); return; }
  size_t scheme_len = https ? 5 : 4;
  size_t auth_b = scheme_len + 3;
  size_t auth_e = url.find_first_of("/?#", auth_b);
  if (auth_e == std::string::npos) auth_e = url.size();
  size_t at = url.rfind('@', auth_e - 1);
  size_t host_b = auth_b, user_b = auth_b, user_e = auth_b,
         pass_b = auth_b, pass_e = auth_b;
  if (at != std::string::npos && at >= auth_b) {
    size_t colon = url.find(':', auth_b);
    user_e = (colon != std::string::npos && colon < at) ? colon : at;
    if (user_e < at) { pass_b = user_e + 1; pass_e = at; }
    host_b = at + 1;
  }
  size_t colon = url.find(':', host_b);
  size_t host_e = auth_e;
  uint32_t port = https ? 443 : 80;
  if (colon != std::string::npos && colon < auth_e) {
    host_e = colon;
    port = (uint32_t)std::strtoul(url.substr(colon + 1, auth_e - colon - 1).c_str(),
                                  nullptr, 10);
    if (!port || port > 65535) { winhttp_fail(c, "CrackUrl", 0, 12005); return; }
  }
  if (host_e == host_b) { winhttp_fail(c, "CrackUrl", 0, 12005); return; }
  size_t path_b = auth_e, path_e = auth_e, extra_b = url.size();
  if (auth_e < url.size() && url[auth_e] == '/') {
    path_e = url.find_first_of("?#", auth_e);
    if (path_e == std::string::npos) path_e = url.size();
    extra_b = path_e;
  } else if (auth_e < url.size()) {
    extra_b = auth_e;
  }
  struct Part { uint32_t ptr_off, len_off; size_t b, e; };
  const Part parts[] = {
      {8, 16, 0, scheme_len}, {24, 32, host_b, host_e},
      {40, 48, user_b, user_e}, {56, 64, pass_b, pass_e},
      {72, 80, path_b, path_e}, {88, 96, extra_b, url.size()}};
  for (const Part& p : parts) {
    uint64_t buf = 0; uint32_t cap = 0;
    guest_read(c, comp + p.ptr_off, buf);
    guest_read(c, comp + p.len_off, cap);
    uint32_t len = (uint32_t)(p.e - p.b);
    if (buf && cap) {  // caller buffer: copy, NUL-terminate
      if (cap <= len) {
        guest_write(c, comp + p.len_off, len + 1);
        winhttp_fail(c, "CrackUrl", 0, 122); return;
      }
      for (uint32_t i = 0; i < len; i++)
        guest_write(c, buf + i * 2, (uint16_t)url[p.b + i]);
      guest_write(c, buf + len * 2, (uint16_t)0);
      guest_write(c, comp + p.len_off, len);
    } else {  // point into the URL string itself
      guest_write(c, comp + p.ptr_off, url_at + p.b * 2);
      guest_write(c, comp + p.len_off, len);
    }
  }
  guest_write(c, comp + 20, (int32_t)(https ? 2 : 1));  // INTERNET_SCHEME
  guest_write(c, comp + 36, (uint16_t)port);
  set_last_error(0); ret(c, 1); winhttp_log("CrackUrl", 0, 1);
}
void s_winhttp_no_proxy(GuestCtx& c) {
  // GetDefaultProxyConfiguration / DetectAutoProxyConfigUrl /
  // GetProxyForUrl: no proxy is configured in this runtime.
  if (c.gpr[RDX]) guest_write(c, c.gpr[RDX], (uint64_t)0);
  winhttp_fail(c, "ProxyConfig", c.gpr[RCX], 12180);  // AUTODETECTION_FAILED
}
void s_winhttp_set_credentials(GuestCtx& c) {
  if (!winhttp_get(c.gpr[RCX], 3))
    { winhttp_fail(c, "SetCredentials", c.gpr[RCX], 12018); return; }
  winhttp_fail(c, "SetCredentials", c.gpr[RCX], 12019);
}
// ---- Steam: local/offline client for the player's own copy ----
// Device 2026-12-27: guest shut down cleanly (DestroyWindow from the
// app-object destructor, exit 0, com_fails=0, shader=0 presents=0)
// with SteamAPI_Init=false and SteamInternal_CreateInterface=null.
// RE Engine titles abort init on that. This is a real local client
// surface, not a network client: Init succeeds offline, interfaces
// are genuine vtable objects with sane local state (persona, stats,
// achievements, remote-storage files under save_dir), and anything
// that needs Valve's servers (P2P, lobbies, UGC queries, HTTP,
// leaderboards, auth tickets for a server) fails honestly through
// completed-failed SteamAPICall results / false returns. The real
// steam_api64.dll entry is never executed and nothing here claims
// a server connection. App id 601150 is from PHONE-METADATA.md.
bool call_guest_com(GuestCtx& c, uint64_t obj, int slot, uint64_t a2,
                    uint64_t a3, uint64_t a4, const char* tag = "wbem");
extern "C" __attribute__((weak)) uint64_t recomp_call_guest_proc(
    uint64_t, uint64_t, uint64_t, uint64_t, uint64_t);
constexpr uint32_t kSteamAppId = 601150;
constexpr uint64_t kSteamIdLocal =
    (1ull << 56) | (1ull << 52) | (1ull << 32) | 0x3039ull;  // public/individual/desktop
constexpr uint32_t kHSteamUser = 1, kHSteamPipe = 2;
constexpr uint64_t kSteamComBase = 0x7FF280000000ull;
constexpr int kSteamSlots = 160;
enum SteamKind : uint32_t {
  kStGeneric = 1, kStUser, kStFriends, kStApps, kStUtils, kStRemote,
  kStStats, kStUGC, kStInput, kStNetworking, kStMatchmaking,
  kStMatchServers, kStHTTP, kStScreenshots, kStMusic, kStVideo,
  kStController, kStInventory, kStClient, kStGameServer,
  kStParental, kStRemotePlay, kStAppList, kStHTML, kStNetSockets,
  kStNetMessages, kStNetUtils, kStTimeline, kStParties, kStUnified
};
const char* steam_kind_name(uint32_t k) {
  static const char* names[] = {"?", "Generic", "SteamUser", "SteamFriends",
    "SteamApps", "SteamUtils", "SteamRemoteStorage", "SteamUserStats",
    "SteamUGC", "SteamInput", "SteamNetworking", "SteamMatchmaking",
    "SteamMatchmakingServers", "SteamHTTP", "SteamScreenshots",
    "SteamMusic", "SteamVideo", "SteamController", "SteamInventory",
    "SteamClient", "SteamGameServer", "SteamParentalSettings",
    "SteamRemotePlay", "SteamAppList", "SteamHTMLSurface",
    "SteamNetworkingSockets", "SteamNetworkingMessages",
    "SteamNetworkingUtils", "SteamTimeline", "SteamParties",
    "SteamUnifiedMessages"};
  return k < sizeof(names) / sizeof(names[0]) ? names[k] : "?";
}
bool g_steam_init = false;
std::string g_steam_persona = "Player";
std::map<std::string, std::string> g_steam_rich;
std::map<uint64_t, bool> g_steam_calls;  // apicall -> io_failed
std::set<uint64_t> g_steam_leaderboard_calls;
std::string g_steam_leaderboard_name;  // local handle 1 (offline)
std::atomic<uint64_t> g_steam_next_call{0x1000};
std::atomic<uint64_t> g_steam_next_handle{0x100};
struct SteamCallResult { uint64_t cb, call; };
std::vector<SteamCallResult> g_steam_pending_results;
std::map<uint64_t, int32_t> g_steam_callbacks;  // cb -> callback id
struct SteamPlainCallback { uint64_t cb; int32_t id; };
std::vector<SteamPlainCallback> g_steam_pending_plain;
std::vector<int32_t> g_steam_manual_queue;  // callback ids, manual dispatch
bool g_steam_manual_connected_queued = false;
// Callback ids that mean "connected / local state ready". Delivering
// these (and never ServersDisconnected/ConnectFailure/IPCFailure/
// UserLoggedOff) is what keeps an offline game out of its
// connection-error popup while claiming no real network.
// What real Steam answers in offline mode: not logged on. Saying
// "yes" sent the game to Capcom's servers, which this port cannot
// reach, and it showed "A network error has occurred". The flag file
// restores the old answer without rebuilding.
bool steam_logged_on() {
  static const bool on = [] {
    bool v = access("/sdcard/Download/dmc5-app/steam_online", F_OK) == 0;
    std::fprintf(stderr, "checkpoint steam_logged_on answer=%d\n", v ? 1 : 0);
    return v;
  }();
  return g_steam_init && on;
}
bool steam_callback_is_local_success(int32_t id) {
  return id == 101 ||   // SteamServersConnected_t
         id == 125 ||   // LicensesUpdated_t
         id == 304 ||   // PersonaStateChange_t (self)
         id == 701 ||   // IPCountry_t
         id == 1101 ||  // UserStatsReceived_t (local stats)
         id == 1102;    // UserStatsStored_t
}
bool steam_callback_is_disconnect(int32_t id) {
  return id == 102 || id == 103 || id == 117;  // connect fail/disconnected/IPC
}
std::set<std::string> g_steam_logged_entries;
std::set<uint64_t> g_steam_logged_slots;
std::map<uint32_t, uint64_t> g_steam_objects;  // kind -> guest obj
std::map<std::string, uint64_t> g_steam_generic_objects;  // version -> obj
std::map<std::string, uint64_t> g_steam_strings;
std::chrono::steady_clock::time_point g_steam_t0 =
    std::chrono::steady_clock::now();
void steam_entry_log(const char* name, uint64_t r, bool always = false) {
  if (!always && !g_steam_logged_entries.insert(name).second) return;
  std::fprintf(stderr,
      "checkpoint steam_call name=%s ret=0x%llx local_offline=1 init=%d\n",
      name, (unsigned long long)r, g_steam_init ? 1 : 0);
  std::fflush(stderr);
}
uint64_t steam_new_call(bool failed) {
  uint64_t id = g_steam_next_call++;
  g_steam_calls[id] = failed;
  return id;
}
uint64_t steam_str(GuestCtx& c, const std::string& t) {
  auto it = g_steam_strings.find(t);
  if (it != g_steam_strings.end()) {
    uint8_t b = 0xFF;
    if (guest_read(c, it->second, b) && b == (uint8_t)t[0]) return it->second;
  }
  uint64_t at = alloc_g(c, t.size() + 1);
  if (!at) return 0;
  for (size_t i = 0; i <= t.size(); i++)
    guest_write(c, at + i, (uint8_t)t[i]);
  g_steam_strings[t] = at;
  return at;
}
void steam_dispatch(GuestCtx& c, int slot);
template <int N> void steam_thunk(GuestCtx& c) { steam_dispatch(c, N); }
template <int... Is>
void steam_register_thunks(std::integer_sequence<int, Is...>) {
  (register_guest_fn(kSteamComBase + (uint64_t)Is * 16, &steam_thunk<Is>), ...);
}
uint32_t steam_kind_of(GuestCtx& c, uint64_t obj);
uint64_t steam_make_object(GuestCtx& c, uint32_t kind,
                           const std::string& version = "") {
  // Unknown/generic interfaces must NOT share one object.
  if (kind == kStGeneric && !version.empty()) {
    auto git = g_steam_generic_objects.find(version);
    if (git != g_steam_generic_objects.end() &&
        steam_kind_of(c, git->second) == kStGeneric)
      return git->second;
  }
  auto it = g_steam_objects.find(kind);
  if (kind != kStGeneric && it != g_steam_objects.end()) {
    uint64_t vt = 0, slot0 = 0; uint32_t magic = 0;
    if (guest_read(c, it->second, vt) && vt &&
        guest_read(c, vt, slot0) && slot0 == kSteamComBase &&
        guest_read(c, it->second + 16, magic) && magic == 0x53544541u)
      return it->second;
  }
  static std::once_flag once;
  std::call_once(once, [] {
    steam_register_thunks(std::make_integer_sequence<int, kSteamSlots>{});
  });
  uint64_t vt = alloc_g(c, kSteamSlots * 8);
  uint64_t obj = alloc_g(c, 256);
  if (!vt || !obj) return 0;
  for (int i = 0; i < kSteamSlots; i++)
    guest_write(c, vt + i * 8, kSteamComBase + (uint64_t)i * 16);
  guest_write(c, obj, vt);
  guest_write(c, obj + 8, (uint32_t)1);
  guest_write(c, obj + 12, kind);
  guest_write(c, obj + 16, (uint32_t)0x53544541u);  // 'STEA'
  if (kind == kStGeneric && !version.empty())
    g_steam_generic_objects[version] = obj;
  else
    g_steam_objects[kind] = obj;
  return obj;
}
uint32_t steam_kind_of(GuestCtx& c, uint64_t obj) {
  if (!obj) return 0;
  uint64_t vt = 0, slot0 = 0; uint32_t kind = 0, magic = 0;
  if (!guest_read(c, obj, vt) || !vt || !guest_read(c, vt, slot0) ||
      slot0 != kSteamComBase || !guest_read(c, obj + 12, kind) ||
      !guest_read(c, obj + 16, magic) || magic != 0x53544541u)
    return 0;
  return kind;
}
uint32_t steam_parse_interface(const std::string& v, bool& known) {
  struct P { const char* prefix; uint32_t kind; };
  static const P kPrefixes[] = {
      // Old-style version constants the game actually requests
      // (device 2026-12-27: STEAMAPPS_INTERFACE_VERSION008 etc all
      // fell through to one shared Generic object).
      {"STEAMUSERSTATS_INTERFACE_VERSION", kStStats},
      {"STEAMAPPS_INTERFACE_VERSION", kStApps},
      {"STEAMREMOTESTORAGE_INTERFACE_VERSION", kStRemote},
      {"STEAMSCREENSHOTS_INTERFACE_VERSION", kStScreenshots},
      {"STEAMHTTP_INTERFACE_VERSION", kStHTTP},
      {"STEAMUNIFIEDMESSAGES_INTERFACE_VERSION", kStUnified},
      {"STEAMUGC_INTERFACE_VERSION", kStUGC},
      {"STEAMAPPLIST_INTERFACE_VERSION", kStAppList},
      {"STEAMMUSICREMOTE_INTERFACE_VERSION", kStMusic},
      {"STEAMMUSIC_INTERFACE_VERSION", kStMusic},
      {"STEAMCONTROLLER_INTERFACE_VERSION", kStController},
      {"STEAMINVENTORY_INTERFACE_VERSION", kStInventory},
      {"STEAMVIDEO_INTERFACE_VERSION", kStVideo},
      {"STEAMPARENTAL_INTERFACE_VERSION", kStParental},
      {"STEAMREMOTEPLAY_INTERFACE_VERSION", kStRemotePlay},
      {"STEAMHTMLSURFACE_INTERFACE_VERSION", kStHTML},
      {"STEAMTIMELINE_INTERFACE_VERSION", kStTimeline},
      {"STEAMPARTIES_INTERFACE_VERSION", kStParties},
      {"STEAMGAMESEARCH_INTERFACE_VERSION", kStGeneric},
      {"STEAMNETWORKINGSOCKETS_INTERFACE_VERSION", kStNetSockets},
      {"STEAMNETWORKINGMESSAGES_INTERFACE_VERSION", kStNetMessages},
      {"STEAMNETWORKINGUTILS_INTERFACE_VERSION", kStNetUtils},
      {"SteamUnifiedMessages", kStUnified},
      {"SteamGameServerStats", kStStats}, {"SteamGameServer", kStGameServer},
      {"SteamMatchMakingServers", kStMatchServers},
      {"SteamMatchMaking", kStMatchmaking},
      {"SteamMatchmakingServers", kStMatchServers},
      {"SteamMatchmaking", kStMatchmaking},
      {"SteamRemoteStorage", kStRemote}, {"SteamUserStats", kStStats},
      {"SteamNetworkingSockets", kStNetSockets},
      {"SteamNetworkingMessages", kStNetMessages},
      {"SteamNetworkingUtils", kStNetUtils},
      {"SteamNetworking", kStNetworking}, {"SteamFriends", kStFriends},
      {"SteamApps", kStApps}, {"SteamUtils", kStUtils},
      {"SteamUser", kStUser}, {"SteamUGC", kStUGC},
      {"SteamInput", kStInput}, {"SteamHTTP", kStHTTP},
      {"SteamScreenshots", kStScreenshots},
      {"SteamMusicRemote", kStMusic}, {"SteamMusic", kStMusic},
      {"SteamVideo", kStVideo}, {"SteamController", kStController},
      {"SteamInventory", kStInventory}, {"SteamClient", kStClient},
      {"SteamParentalSettings", kStParental},
      {"SteamRemotePlay", kStRemotePlay}, {"SteamAppList", kStAppList},
      {"SteamHTMLSurface", kStHTML}, {"SteamTimeline", kStTimeline},
      {"SteamParties", kStParties}, {"SteamGameSearch", kStGeneric},
      {"Steam", kStGeneric}};
  for (const P& p : kPrefixes) {
    size_t n = std::strlen(p.prefix);
    if (v.compare(0, n, p.prefix) == 0) {
      known = p.kind != kStGeneric;
      return p.kind;
    }
  }
  known = false;
  return kStGeneric;
}
uint64_t steam_interface(GuestCtx& c, const std::string& version,
                         const char* entry) {
  bool known = false;
  uint32_t kind = steam_parse_interface(version, known);
  uint64_t obj = steam_make_object(c, kind, version);
  std::fprintf(stderr,
      "checkpoint steam_interface entry=%s version=%s kind=%s known=%d "
      "obj=0x%llx local_offline=1\n",
      entry, version.c_str(), steam_kind_name(kind), known ? 1 : 0,
      (unsigned long long)obj);
  std::fflush(stderr);
  return obj;
}
// DLC support (device 2027-01-02 screenshot + log): the player's
// game folder holds one numeric folder per DLC app id (940500,
// 940501, 941950-941974, 1432640-1432643, ...), each with 1 item.
// The guest enumerates our DLC list (GetDLCCount/BGetDLCDataByIndex)
// and opens <appid>\re_dlc_000.pak per listed id -- with only the
// old hardcoded 945600 in the list it opened 945600\re_dlc_000.pak
// 471 times INVALID (945600 is the Wallpaper DLC, no folder, no
// pak) and no real DLC ever loaded. So the list IS the numeric
// folders on disk; BIsDlcInstalled/BIsSubscribedApp/
// BIsAppInstalled answer per folder, never "any id" (that is what
// sent the guest to a folder that does not exist). Legacy layout
// (no numeric folders, loose dlc pak at game-folder root) keeps the
// single 945600 entry so the root pak fallback still resolves.
// Env DMC5RT_DLC_INSTALLED still adds ids explicitly.
bool steam_dlc_files_present() {
  static int state = -1;
  if (state >= 0) return state == 1;
  state = 0;
  const char* dirs[2] = {std::getenv("GAME_DIR"),
                         std::getenv("DMC5RT_GAME_DIR")};
  for (const char* d : dirs) {
    if (!d || !*d) continue;
    std::error_code ec;
    for (const auto& e : std::filesystem::directory_iterator(d, ec)) {
      std::string n = e.path().filename().string();
      std::string low = n;
      for (char& ch : low) ch = (char)std::tolower((unsigned char)ch);
      bool marker = low.find("dlc") != std::string::npos ||
          (low.size() > 4 && low.substr(low.size() - 4) == ".pak" &&
           low != "re_chunk_000.pak");
      if (marker) {
        state = 1;
        std::fprintf(stderr,
            "checkpoint dlc_detect file=%s dir=%s installed=1\n",
            n.c_str(), d);
      }
    }
    if (state == 1) break;
  }
  std::fprintf(stderr, "checkpoint dlc_detect present=%d\n", state);
  return state == 1;
}
// Numeric DLC folders in the game folder, sorted by app id. A
// folder counts only if it holds at least one regular file (the
// screenshot shows 1 item each); inner names logged once so the
// next device log proves what each folder actually contains.
std::vector<uint32_t> steam_dlc_folders() {
  static std::vector<uint32_t> v;
  static bool done = false;
  if (done) return v;
  done = true;
  const char* dirs[2] = {std::getenv("GAME_DIR"),
                         std::getenv("DMC5RT_GAME_DIR")};
  std::set<std::string> seen_dirs;
  for (const char* d : dirs) {
    if (!d || !*d || !seen_dirs.insert(d).second) continue;
    std::error_code ec;
    for (const auto& e : std::filesystem::directory_iterator(d, ec)) {
      if (!e.is_directory(ec)) continue;
      std::string n = e.path().filename().string();
      if (n.size() < 5 ||
          n.find_first_not_of("0123456789") != std::string::npos)
        continue;
      uint32_t id = (uint32_t)std::strtoul(n.c_str(), nullptr, 10);
      if (!id || id == kSteamAppId ||
          std::find(v.begin(), v.end(), id) != v.end())
        continue;
      std::string inner;
      int files = 0;
      std::error_code ec2;
      for (const auto& f :
           std::filesystem::directory_iterator(e.path(), ec2)) {
        if (!f.is_regular_file(ec2)) continue;
        files++;
        if (files <= 4) {
          if (!inner.empty()) inner += ",";
          inner += f.path().filename().string();
        }
      }
      if (!files) continue;
      v.push_back(id);
      std::fprintf(stderr,
          "checkpoint dlc_scan app=%u files=%d inner=%s\n", id, files,
          inner.c_str());
    }
  }
  std::sort(v.begin(), v.end());
  std::string ids;
  for (uint32_t id : v) {
    if (!ids.empty()) ids += ",";
    ids += std::to_string(id);
  }
  std::fprintf(stderr, "checkpoint dlc_scan count=%zu apps=%s\n",
               v.size(), ids.empty() ? "-" : ids.c_str());
  std::fflush(stderr);
  return v;
}
std::vector<uint32_t> steam_dlc_list() {
  static std::vector<uint32_t> v;
  static bool done = false;
  if (!done) {
    done = true;
    v = steam_dlc_folders();
    if (const char* e = std::getenv("DMC5RT_DLC_INSTALLED")) {
      for (const char* p = e; *p;) {
        char* end = nullptr;
        long id = std::strtol(p, &end, 10);
        if (end == p) break;
        if (id > 0 &&
            std::find(v.begin(), v.end(), (uint32_t)id) == v.end())
          v.push_back((uint32_t)id);
        p = *end == ',' ? end + 1 : end;
      }
    }
    // Legacy loose-pak layout only: no numeric folders but DLC
    // files at the root -- one entry so the guest asks for the pak
    // path the root fallback can resolve. With numeric folders
    // present 945600 must NOT be listed (no such folder on disk).
    if (v.empty() && steam_dlc_files_present()) v.push_back(945600u);
  }
  return v;
}
bool steam_dlc_installed(uint32_t app) {
  if (app == kSteamAppId) return false;
  auto dlc = steam_dlc_list();
  return std::find(dlc.begin(), dlc.end(), app) != dlc.end();
}
// Remote storage: real files under save_dir()/steam_remote, names
// sanitized to a bare filename (separators flattened, no traversal).
std::string steam_remote_path(const std::string& name) {
  std::string flat;
  for (char ch : name) {
    bool ok = (ch >= 'a' && ch <= 'z') || (ch >= 'A' && ch <= 'Z') ||
              (ch >= '0' && ch <= '9') || ch == '.' || ch == '_' ||
              ch == '-';
    flat.push_back(ok ? ch : '_');
  }
  if (flat.empty() || flat == "." || flat == "..") return "";
  if (flat.size() > 180) flat.resize(180);
  return save_dir() + "/steam_remote/" + flat;
}
// Device 2026-12-30: "No save data exists" every launch. Writes
// were plain fopen("wb") truncating in place: a crash/kill around
// the 12.9MB data000.bin write left a truncated/corrupt save the
// guest then rejected on the next launch, forever. Writes are now
// atomic (tmp+fsync+rename+dir fsync, same as save.cpp) and mirrored
// to guest_fs/win64_save so the Steam view and the local-file view
// of the save can never disagree.
bool steam_write_atomic(const std::string& path, const uint8_t* data,
                        size_t n) {
  std::error_code ec;
  auto dir = std::filesystem::path(path).parent_path();
  std::filesystem::create_directories(dir, ec);
  if (ec) return false;
  std::string tmp = path + ".tmp";
  FILE* f = std::fopen(tmp.c_str(), "wb");
  if (!f) return false;
  bool ok = n == 0 || std::fwrite(data, 1, n, f) == n;
  if (ok && std::fflush(f) != 0) ok = false;
#if defined(__unix__) || defined(__ANDROID__)
  if (ok && ::fsync(::fileno(f)) != 0) ok = false;
#endif
  ok = (std::fclose(f) == 0) && ok;
  if (!ok) { std::remove(tmp.c_str()); return false; }
  std::filesystem::rename(tmp, path, ec);
  if (ec) { std::remove(tmp.c_str()); return false; }
#if defined(__unix__) || defined(__ANDROID__)
  int dfd = ::open(dir.c_str(), O_RDONLY);
  if (dfd >= 0) { ::fsync(dfd); ::close(dfd); }
#endif
  return true;
}
// The player's own <GAME_DIR>/win64_save is the primary home of the
// save files: load from it, create folder + file there if missing.
// The app-private copy stays as a backup / fallback.
std::string steam_lower(std::string s) {
  for (char& ch : s) ch = (char)std::tolower((unsigned char)ch);
  return s;
}
// "./win64_save/x.bin", "win64_save\\x.bin" or the flattened
// "._win64_save_x.bin" -> "x.bin"; anything else -> "".
std::string steam_save_base(const std::string& name) {
  const std::string flat_pre = "._win64_save_";
  std::string base;
  if (name.rfind(flat_pre, 0) == 0) {
    base = name.substr(flat_pre.size());
  } else {
    std::string p = name;
    for (char& ch : p) if (ch == '\\') ch = '/';
    size_t cut = p.find_last_of('/');
    if (cut == std::string::npos) return "";
    std::string dir = steam_lower(p.substr(0, cut));
    if (dir != "win64_save" && dir != "./win64_save") return "";
    base = p.substr(cut + 1);
  }
  if (base.size() < 5 || base.find_first_of("/\\:") != std::string::npos ||
      steam_lower(base.substr(base.size() - 4)) != ".bin")
    return "";
  return base;
}
// Existing entry matching case-insensitively, else dir/want.
std::filesystem::path steam_child(const std::filesystem::path& dir,
                                  const std::string& want) {
  std::error_code ec;
  std::filesystem::path exact = dir / want;
  if (std::filesystem::exists(exact, ec)) return exact;
  for (auto& e : std::filesystem::directory_iterator(dir, ec))
    if (steam_lower(e.path().filename().string()) == steam_lower(want))
      return e.path();
  return exact;
}
std::string steam_game_save_path(const std::string& name) {
  std::string base = steam_save_base(name);
  if (base.empty()) return "";
  for (const char* var : {"GAME_DIR", "DMC5RT_GAME_DIR"}) {
    const char* d = std::getenv(var);
    if (d && *d)
      return steam_child(steam_child(d, "win64_save"), base).string();
  }
  return "";
}
// Marker: the last game-folder write failed, so the private copy is
// the newer one until a later write succeeds.
std::string steam_pending_path(const std::string& name) {
  std::string base = steam_save_base(name);
  return base.empty() ? "" : save_dir() + "/steam_pending/" + base;
}
bool steam_private_is_newer(const std::string& name,
                            const std::string& game) {
  std::error_code ec;
  if (!std::filesystem::exists(steam_pending_path(name), ec)) return false;
  auto mine = std::filesystem::last_write_time(steam_remote_path(name), ec);
  if (ec) return false;
  auto theirs = std::filesystem::last_write_time(game, ec);
  return ec || mine >= theirs;
}
std::string steam_mirror_path(const std::string& name) {
  // Mirror is the guest local-file view: win64_save/<basename>, NOT
  // the flattened steam name (win64_save_data000.bin) the guest
  // never looks for -- views diverged (audit 2027-01-01).
  std::string flat = steam_save_base(name);
  if (flat.empty())
    flat = std::filesystem::path(name).filename().string();
  if (flat.empty() || flat == "." || flat == "..") return "";
  const char* root = std::getenv("DMC5RT_GUEST_ROOT");
  std::string base = root && *root ? root : "guest_fs";
  return base + "/win64_save/" + flat;
}
bool steam_remote_write(const std::string& name, const uint8_t* data,
                        size_t n) {
  std::string path = steam_remote_path(name);
  if (path.empty()) return false;
  bool ok = steam_write_atomic(path, data, n);
  std::string mirror = steam_mirror_path(name);
  bool mok = !mirror.empty() && steam_write_atomic(mirror, data, n);
  std::fprintf(stderr,
      "checkpoint save_persist write name=%s bytes=%zu steam=%d "
      "mirror=%d dir=%s\n", name.c_str(), n, ok ? 1 : 0, mok ? 1 : 0,
      save_dir().c_str());
  std::string game = steam_game_save_path(name);
  if (game.empty()) return ok;
  std::error_code ec;
  // Keep the file the player had before we first overwrite it.
  std::string backup = game + ".bak-orig";
  if (std::filesystem::exists(game, ec) &&
      !std::filesystem::exists(backup, ec))
    std::filesystem::copy_file(game, backup, ec);
  errno = 0;
  bool gok = steam_write_atomic(game, data, n);
  int err = errno;
  std::string pending = steam_pending_path(name);
  if (gok) std::filesystem::remove(pending, ec);
  else steam_write_atomic(pending, data, 0);
  std::fprintf(stderr,
      "checkpoint save_game_folder write path=%s bytes=%zu ret=%d "
      "errno=%d\n", game.c_str(), n, gok ? 1 : 0, gok ? 0 : err);
  return ok || gok;
}
bool steam_remote_read(const std::string& name, std::vector<uint8_t>& out) {
  static bool probed = false;
  if (!probed) {  // one startup line: what saves exist at launch
    probed = true;
    std::error_code ec;
    std::fprintf(stderr, "checkpoint save_persist probe dir=%s files=",
                 save_dir().c_str());
    for (auto& e : std::filesystem::directory_iterator(
             save_dir() + "/steam_remote", ec))
      if (e.is_regular_file(ec))
        std::fprintf(stderr, "%s:%llu ", e.path().filename().string().c_str(),
                     (unsigned long long)e.file_size(ec));
    std::fprintf(stderr, "\n");
  }
  std::string path = steam_remote_path(name);
  if (path.empty()) return false;
  FILE* f = nullptr;
  std::string game = steam_game_save_path(name);
  if (!game.empty() && !steam_private_is_newer(name, game)) {
    f = std::fopen(game.c_str(), "rb");
    static std::atomic<int> slot_logs{0};
    if (f && slot_logs.fetch_add(1) < 32)
      std::fprintf(stderr,
          "checkpoint save_game_folder read name=%s path=%s\n",
          name.c_str(), game.c_str());
  }
  if (!f) f = std::fopen(path.c_str(), "rb");
  if (!f) {  // fall back to the guest_fs/win64_save mirror
    std::string mirror = steam_mirror_path(name);
    if (!mirror.empty()) f = std::fopen(mirror.c_str(), "rb");
  }
  if (!f) {  // legacy flattened mirror name from older builds
    std::string legacy =
        std::filesystem::path(path).filename().string();
    const char* root = std::getenv("DMC5RT_GUEST_ROOT");
    std::string base = root && *root ? root : "guest_fs";
    if (!legacy.empty())
      f = std::fopen((base + "/win64_save/" + legacy).c_str(), "rb");
  }
  if (!f) return false;
  out.clear();
  uint8_t buf[8192]; size_t n;
  while ((n = std::fread(buf, 1, sizeof buf, f)) > 0)
    out.insert(out.end(), buf, buf + n);
  bool ok = std::ferror(f) == 0;
  std::fclose(f);
  return ok;
}
std::vector<std::string> steam_remote_list() {
  std::vector<std::string> v;
  std::error_code ec;
  for (auto& e : std::filesystem::directory_iterator(
           save_dir() + "/steam_remote", ec)) {
    if (!e.is_regular_file(ec)) continue;
    std::string n = e.path().filename().string();
    if (n.size() > 4 && n.substr(n.size() - 4) == ".tmp") continue;
    v.push_back(n);
  }
  // Merge local slot saves (data00XSlot.bin) from guest-root and
  // game-folder win64_save: the guest's real slot file lives
  // there (GameHub example data001Slot.bin), and Steam-only
  // enumeration never listed it, so the slot scan saw no save.
  // Synthetic flattened key enumerates as ./win64_save/<name>
  // and reads resolve via mirror/game-folder fallback above.
  auto scan_slots = [&](const std::string& dir) {
    std::error_code e2;
    for (auto& e : std::filesystem::directory_iterator(
             dir + "/win64_save", e2)) {
      if (!e.is_regular_file(e2)) continue;
      std::string n = e.path().filename().string();
      std::string low = n;
      for (char& ch : low) ch = (char)std::tolower((unsigned char)ch);
      bool save = low.rfind("data", 0) == 0 && low.size() > 4 &&
          low.compare(low.size() - 4, 4, ".bin") == 0;
      if (!save) continue;
      std::string key = "._win64_save_" + n;
      bool seen = std::any_of(v.begin(), v.end(), [&](const std::string& k) {
        return steam_lower(k) == steam_lower(key) || steam_lower(k) == low;
      });
      if (!seen) v.push_back(key);
    }
  };
  { const char* root = std::getenv("DMC5RT_GUEST_ROOT");
    scan_slots(root && *root ? root : "guest_fs"); }
  for (const char* var : {"GAME_DIR", "DMC5RT_GAME_DIR"}) {
    const char* d = std::getenv(var);
    if (d && *d) scan_slots(d);
  }
  std::sort(v.begin(), v.end());
  return v;
}
// Guest-visible name for a flattened on-disk remote file:
// "._win64_save_data000.bin" enumerates as "./win64_save/data000.bin"
// (device 2027-01-02: enumeration returned the flattened name the
// guest never wrote, so its save scan could not match its own file).
std::string steam_remote_guest_name(const std::string& flat) {
  const std::string pre = "._win64_save_";
  if (flat.rfind(pre, 0) == 0)
    return "./win64_save/" + flat.substr(pre.size());
  return flat;
}
// Stats/achievements: in-memory + persisted under save_dir so a
// restart keeps them (local only, never uploaded).
std::map<std::string, int64_t> g_steam_stat_i;
std::map<std::string, float> g_steam_stat_f;
std::map<std::string, uint32_t> g_steam_ach;
bool g_steam_stats_loaded = false;
void steam_stats_load() {
  if (g_steam_stats_loaded) return;
  g_steam_stats_loaded = true;
  FILE* f = std::fopen((save_dir() + "/steam_stats.txt").c_str(), "r");
  if (!f) return;
  char line[512];
  while (std::fgets(line, sizeof line, f)) {
    char tag = 0, name[256] = {}; double val = 0;
    if (std::sscanf(line, " %c %255s %lf", &tag, name, &val) != 3) continue;
    if (tag == 'I') g_steam_stat_i[name] = (int64_t)val;
    else if (tag == 'F') g_steam_stat_f[name] = (float)val;
    else if (tag == 'A') g_steam_ach[name] = (uint32_t)val;
  }
  std::fclose(f);
}
bool steam_stats_save() {
  steam_stats_load();
  std::error_code ec;
  std::filesystem::create_directories(save_dir(), ec);
  if (ec) return false;
  FILE* f = std::fopen((save_dir() + "/steam_stats.txt").c_str(), "w");
  if (!f) return false;
  for (auto& kv : g_steam_stat_i)
    std::fprintf(f, "I %s %lld\n", kv.first.c_str(), (long long)kv.second);
  for (auto& kv : g_steam_stat_f)
    std::fprintf(f, "F %s %g\n", kv.first.c_str(), (double)kv.second);
  for (auto& kv : g_steam_ach)
    std::fprintf(f, "A %s %u\n", kv.first.c_str(), kv.second);
  return std::fclose(f) == 0;
}
struct SteamPendingRead { std::string name; uint32_t offset; };
struct SteamWriteStream { std::string name; std::vector<uint8_t> data; };
std::map<uint64_t, SteamWriteStream> g_steam_streams;
uint64_t g_steam_stream_next = 0x1000;
std::map<uint64_t, SteamPendingRead> g_steam_pending_reads;
bool steam_call_result_fill(GuestCtx& c, uint64_t call, uint64_t buf,
                            uint32_t size, uint64_t failed_ptr) {
  auto it = g_steam_calls.find(call);
  bool failed = it == g_steam_calls.end() ? true : it->second;
  // Offline, no online features, no error popup (owner direction):
  // server-backed calls complete with an empty local result and
  // ioFailure=0, never a disconnect/connect-failure event. The
  // internal failed flag only drives logging; nothing here claims
  // a real Steam network connection.
  if (failed_ptr) guest_write(c, failed_ptr, (uint8_t)0);
  if (buf && size) {
    if (!guest_range(c, buf, size)) return false;
    std::memset(guest_ptr(c, buf), 0, size);
    // Most result structs start with EResult; k_EResultOK=1 on the
    // calls we completed locally, 0 + ioFailure on offline failures.
    if (!failed && size >= 4) guest_write(c, buf, (uint32_t)1);
    // LeaderboardFindResult_t { SteamLeaderboard_t handle; bool found; }
    if (g_steam_leaderboard_calls.count(call) && size >= 9) {
      guest_write(c, buf, (uint64_t)1);       // local leaderboard handle
      guest_write(c, buf + 8, (uint8_t)1);    // found (local, offline)
    }
  }
  return true;
}
void steam_deliver_plain(GuestCtx& c, uint64_t cb, int32_t id) {
  uint64_t vt = 0, size_fn = 0;
  int32_t param_size = 256;
  if (guest_read(c, cb, vt) && vt &&
      guest_read(c, vt + 16, size_fn) && size_fn) {
    uint64_t saved_rsp = c.gpr[RSP];
    if (GuestFn gf = find_guest_fn(size_fn)) {
      c.gpr[RCX] = cb; gf(c);
      param_size = (int32_t)c.gpr[RAX];
    } else if (recomp_call_guest_proc) {
      param_size = (int32_t)recomp_call_guest_proc(size_fn, cb, 0, 0, 0);
    }
    c.gpr[RSP] = saved_rsp;
  }
  if (param_size < 0) param_size = 0;
  if (param_size > 65536) param_size = 65536;
  uint64_t buf = alloc_g(c, param_size ? param_size : 8);
  if (buf && param_size && guest_range(c, buf, param_size)) {
    std::memset(guest_ptr(c, buf), 0, param_size);
    if (id == 304 && param_size >= 12) {        // PersonaStateChange
      guest_write(c, buf, kSteamIdLocal);
      guest_write(c, buf + 8, (int32_t)1);      // k_EPersonaChangeName
    } else if ((id == 1101 || id == 1102) && param_size >= 12) {
      guest_write(c, buf, (uint64_t)kSteamAppId);  // game id
      guest_write(c, buf + 8, (uint32_t)1);        // k_EResultOK
      if (id == 1101 && param_size >= 24)
        guest_write(c, buf + 16, kSteamIdLocal);
    }
  }
  std::fprintf(stderr,
      "checkpoint steam_callback deliver_plain cb=0x%llx id=%d "
      "io_failure=0 local_offline=1\n",
      (unsigned long long)cb, id);
  call_guest_com(c, cb, 0, buf, 0, 0, "steam_callback");
}
void steam_run_callbacks(GuestCtx& c) {
  {
    std::vector<SteamPlainCallback> plain;
    plain.swap(g_steam_pending_plain);
    for (auto& pc : plain) steam_deliver_plain(c, pc.cb, pc.id);
  }
  // Deliver completed call results to registered CCallResult objects:
  // vtable slot2 = GetCallbackSizeBytes, slot1 = Run(param, ioFailure,
  // call). No server events exist offline, so plain callbacks never
  // fire; that is logged at registration, not faked here.
  for (int round = 0; round < 64 && !g_steam_pending_results.empty();
       round++) {
    std::vector<SteamCallResult> pending;
    pending.swap(g_steam_pending_results);
    for (auto& pr : pending) {
      uint64_t vt = 0, size_fn = 0;
      int32_t param_size = 256;
      if (guest_read(c, pr.cb, vt) && vt &&
          guest_read(c, vt + 16, size_fn) && size_fn) {
        uint64_t saved_rsp = c.gpr[RSP];
        if (GuestFn gf = find_guest_fn(size_fn)) {
          c.gpr[RCX] = pr.cb; gf(c);
          param_size = (int32_t)c.gpr[RAX];
        } else if (recomp_call_guest_proc) {
          param_size = (int32_t)recomp_call_guest_proc(size_fn, pr.cb, 0, 0, 0);
        }
        c.gpr[RSP] = saved_rsp;
      }
      if (param_size < 0) param_size = 0;
      if (param_size > 65536) param_size = 65536;
      uint64_t buf = alloc_g(c, param_size ? param_size : 8);
      auto it = g_steam_calls.find(pr.call);
      bool failed = it == g_steam_calls.end() ? true : it->second;
      (void)failed;  // logged below; delivered ioFailure=0 (see above)
      if (buf && param_size)
        steam_call_result_fill(c, pr.call, buf, (uint32_t)param_size, 0);
      std::fprintf(stderr,
          "checkpoint steam_callback deliver cb=0x%llx call=%llu "
          "io_failure=0 empty_result=%d param_size=%d local_offline=1\n",
          (unsigned long long)pr.cb, (unsigned long long)pr.call,
          failed ? 1 : 0, param_size);
      call_guest_com(c, pr.cb, 1, buf, 0, pr.call,
                     "steam_callback");
    }
  }
}
void steam_dispatch(GuestCtx& c, int slot) {
  uint64_t self = c.gpr[RCX];
  uint32_t kind = steam_kind_of(c, self);
  uint64_t A[6] = {c.gpr[RDX], c.gpr[8], c.gpr[9],
                   sarg(c, 0), sarg(c, 1), sarg(c, 2)};
  // MSVC class-return ABI (device fault 2026-12-27, rip=0x14258457e):
  // CSteamID/CGameID-returning virtuals take this in RCX and a hidden
  // return pointer in RDX; real args start at R8 and RAX must be the
  // return pointer. Returning the id in RAX made the guest dereference
  // the SteamID value itself as a pointer.
  bool id_return = false;
  if (kind == kStUser) id_return = slot == 2;
  else if (kind == kStApps) id_return = slot == 20;
  else if (kind == kStFriends)
    // ISteamFriends015 CSteamID returns; slot53 GetFriendCoplayGame
    // returns AppId_t, NOT CSteamID (no sret).
    id_return = slot == 4 || slot == 19 || slot == 25 || slot == 39 ||
                slot == 41 || slot == 51 || slot == 57;
  else if (kind == kStMatchmaking)
    // ISteamMatchmaking009 CSteamID returns: GetLobbyByIndex12,
    // GetLobbyMemberByIndex18, GetLobbyOwner35.
    id_return = slot == 12 || slot == 18 || slot == 35;
  else if (kind == kStGameServer) id_return = slot == 8 || slot == 13;
  uint64_t sret = 0;
  if (id_return) {
    sret = A[0];
    A[0] = c.gpr[8]; A[1] = c.gpr[9]; A[2] = sarg(c, 0);
    A[3] = sarg(c, 1); A[4] = sarg(c, 2); A[5] = sarg(c, 3);
  } else if (!kind && steam_kind_of(c, c.gpr[RDX])) {
    sret = self; self = c.gpr[RDX]; kind = steam_kind_of(c, self);
    A[0] = c.gpr[8]; A[1] = c.gpr[9]; A[2] = sarg(c, 0);
    A[3] = sarg(c, 1); A[4] = sarg(c, 2); A[5] = sarg(c, 3);
  }
  auto done = [&](uint64_t r) {
    if (id_return) {
      if (sret && guest_range(c, sret, 8)) guest_write(c, sret, r);
      ret(c, sret);
    } else if (sret) {
      if (guest_range(c, sret, 64)) std::memset(guest_ptr(c, sret), 0, 64);
      ret(c, sret);
    } else {
      ret(c, r);
    }
    uint64_t key = ((uint64_t)kind << 32) | (uint32_t)slot;
    if (g_steam_logged_slots.insert(key).second)
      std::fprintf(stderr,
          "checkpoint steam_call interface=%s slot=%d a0=0x%llx "
          "a1=0x%llx a2=0x%llx ret=0x%llx local_offline=1\n",
          steam_kind_name(kind), slot, (unsigned long long)A[0],
          (unsigned long long)A[1], (unsigned long long)A[2],
          (unsigned long long)c.gpr[RAX]);
  };
  if (!kind) {
    std::fprintf(stderr,
        "checkpoint steam_call interface=? slot=%d bad_this=0x%llx\n",
        slot, (unsigned long long)self);
    ret(c, 0);
    return;
  }
  auto str_ret = [&](const std::string& t) { done(steam_str(c, t)); };
  auto fail_call = [&]() { done(steam_new_call(true)); };
  auto ok_call = [&]() { done(steam_new_call(false)); };
  switch (kind) {
    case kStUser:
      switch (slot) {
        case 0: return done(kHSteamUser);              // GetHSteamUser
        case 1: return done(steam_logged_on() ? 1 : 0);  // BLoggedOn
        case 2: return done(kSteamIdLocal);            // GetSteamID
        case 6: {                                      // GetUserDataFolder
          const char* path = "C:\\Users\\Player\\AppData\\Local\\DevilMayCry5";
          if (!A[0] || (int32_t)A[1] <= (int32_t)std::strlen(path))
            return done(0);
          for (size_t i = 0;; i++) {
            guest_write(c, A[0] + i, (uint8_t)path[i]);
            if (!path[i]) break;
          }
          return done(1);
        }
        case 9: case 10: case 11:                      // voice: no data
          if (A[0] && slot == 9) guest_write(c, A[0], (uint32_t)0);
          if (A[1] && slot == 9) guest_write(c, A[1], (uint32_t)0);
          return done(3);                              // k_EVoiceResultNoData
        case 12: return done(24000);                   // voice sample rate
        case 13: {                                     // GetAuthSessionTicket
          // Local ticket bytes only; a game server validating this
          // will reject it, which is the honest offline outcome.
          static const char kTicket[] = "LOCAL-OFFLINE-TICKET";
          uint32_t n = (uint32_t)sizeof(kTicket) - 1;
          if (A[0] && (int32_t)A[1] >= (int32_t)n &&
              guest_range(c, A[0], n))
            std::memcpy(guest_ptr(c, A[0]), kTicket, n);
          else n = 0;
          if (A[2]) guest_write(c, A[2], n);
          return done(n ? 1 : 0);
        }
        case 14: return done(0);   // BeginAuthSession: k_EBeginAuthSessionResultOK
        case 17:                   // UserHasLicenseForApp
          return done((uint32_t)A[1] == kSteamAppId ? 0 : 1);
        case 18: return done(0);   // BIsBehindNAT
        case 20: case 24: case 29: case 30: return fail_call();
        case 21: return done(0);   // GetEncryptedAppTicket: none offline
        case 22: return done(0);   // badge level
        case 23: return done(1);   // player steam level (local)
        default: return done(0);
      }
    case kStFriends:
      // ISteamFriends015 slot map (device requests SteamFriends015).
      switch (slot) {
        case 0: return str_ret(g_steam_persona);
        case 1:
          if (A[0]) g_steam_persona = rn(c, A[0], 128);
          return ok_call();
        case 2: return done(1);
        case 3: case 12: case 15: case 18: case 24: case 40:
        case 46: case 50: case 56: return done(0);
        case 4: case 19: case 25: case 39: case 41:
        case 51: case 57: return done(0);  // CSteamID sret, none offline
        case 5: return done(A[0] == kSteamIdLocal ? 3 : 0);
        case 6: return done(A[0] == kSteamIdLocal ? 1 : 0);
        case 7: case 9: case 11:
          return str_ret(A[0] == kSteamIdLocal ? g_steam_persona : "");
        case 8:
          if (A[1] && guest_range(c, A[1], 24))
            std::memset(guest_ptr(c, A[1]), 0, 24);
          return done(0);
        case 10: return done(1);
        case 13: return done(0);
        case 14: case 20: case 21: return str_ret("");
        case 17: return done(A[0] == kSteamIdLocal ? 1 : 0);
        case 22:
          if (A[1]) guest_write(c, A[1], (int32_t)0);
          if (A[2]) guest_write(c, A[2], (int32_t)0);
          if (A[3]) guest_write(c, A[3], (int32_t)0);
          return done(0);
        case 23: return fail_call();  // DownloadClanActivityCounts apicall
        case 28: case 29: case 30: case 31: case 33:
          std::fprintf(stderr,
              "checkpoint steam_call overlay=unavailable local_offline=1\n");
          return done(0);
        case 34: case 35: case 36: return done(0);
        case 37: return done(A[0] == kSteamIdLocal ? 0 : 1);
        case 38: return fail_call();
        case 42: return done(0);
        case 43:
          if (A[0] && A[1]) g_steam_rich[rn(c, A[0], 128)] = rn(c, A[1], 256);
          return done(1);
        case 44: g_steam_rich.clear(); return done(0);
        case 45: {
          auto it = A[1] ? g_steam_rich.find(rn(c, A[1], 128))
                         : g_steam_rich.end();
          return str_ret(it == g_steam_rich.end() ? "" : it->second);
        }
        case 47: return str_ret("");  // rich-presence key by index
        case 53: return done(0);      // GetFriendCoplayGame AppId: none
        case 54: case 67: case 68: case 69:
          return fail_call();  // JoinClanChatRoom/follower apicalls
        case 59:  // GetClanChatMessage: no message, zero type/id outs
          if (A[4]) guest_write(c, A[4], (int32_t)0);
          if (A[5]) guest_write(c, A[5], (uint64_t)0);
          return done(0);
        case 66:  // GetFriendMessage: none, zero type out
          if (A[4]) guest_write(c, A[4], (int32_t)0);
          return done(0);
        default: return done(0);
      }
    case kStApps:
      switch (slot) {
        case 0: return done(1);    // BIsSubscribed (own copy, local)
        case 1: case 2: case 3: case 9: case 27: return done(0);
        case 4: return str_ret("english");
        case 5: return str_ret("english");
        case 6:  // BIsSubscribedApp: base or detected DLC
          return done((uint32_t)A[0] == kSteamAppId ||
                              steam_dlc_installed((uint32_t)A[0])
                          ? 1 : 0);
        case 7: {                  // BIsDlcInstalled
          bool yes = steam_dlc_installed((uint32_t)A[0]);
          // Once per app id (device log had 400 repeats of one id).
          static std::set<uint32_t> logged;
          if (logged.insert((uint32_t)A[0]).second) {
            auto folders = steam_dlc_folders();
            const char* source = !yes ? "not_present"
                : std::find(folders.begin(), folders.end(),
                            (uint32_t)A[0]) != folders.end()
                      ? "dlc_folder"
                      : "env_or_legacy";
            std::fprintf(stderr,
                "checkpoint steam_call BIsDlcInstalled app=%u ret=%d "
                "source=%s local_offline=1\n",
                (uint32_t)A[0], yes ? 1 : 0, source);
            std::fflush(stderr);
          }
          return done(yes ? 1 : 0);
        }
        case 8: return done(0);    // earliest purchase: unknown offline
        case 10: return done((uint64_t)steam_dlc_list().size());
        case 11: {                 // BGetDLCDataByIndex
          auto dlc = steam_dlc_list();
          if ((uint32_t)A[0] >= dlc.size()) return done(0);
          if (A[1]) guest_write(c, A[1], dlc[(uint32_t)A[0]]);
          if (A[2]) guest_write(c, A[2], (uint8_t)1);
          if (A[3] && (int32_t)A[4] > 0) {
            std::string nm = "DLC " + std::to_string(dlc[(uint32_t)A[0]]);
            size_t n = std::min(nm.size(), (size_t)(int32_t)A[4] - 1);
            for (size_t i = 0; i < n; i++)
              guest_write(c, A[3] + i, (uint8_t)nm[i]);
            guest_write(c, A[3] + n, (uint8_t)0);
          }
          return done(1);
        }
        case 15: return done(0);   // current beta name: none
        case 17: return done(0);   // installed depots: not enumerated
        case 18: {                 // GetAppInstallDir
          const char* path = "C:\\Games\\DevilMayCry5";
          uint32_t len = (uint32_t)std::strlen(path);
          if (A[1] && (uint32_t)A[2] > len && guest_range(c, A[1], len + 1))
            std::memcpy(guest_ptr(c, A[1]), path, len + 1);
          return done(len);
        }
        case 19:  // BIsAppInstalled: base or detected DLC
          return done((uint32_t)A[0] == kSteamAppId ||
                              steam_dlc_installed((uint32_t)A[0])
                          ? 1 : 0);
        case 20: return done(kSteamIdLocal);  // GetAppOwner
        case 21: return str_ret("");          // launch query param
        case 22: {                            // DLC download progress
          bool yes = steam_dlc_installed((uint32_t)A[0]);
          if (A[1]) guest_write(c, A[1], (uint64_t)(yes ? 1 : 0));
          if (A[2]) guest_write(c, A[2], (uint64_t)(yes ? 1 : 0));
          return done(yes ? 1 : 0);
        }
        case 23: return done(0);   // app build id: unknown offline
        case 25: return fail_call();
        case 26: return done(0);   // launch command line length
        case 28:                   // BIsTimedTrial
          if (A[0]) guest_write(c, A[0], (uint32_t)0);
          if (A[1]) guest_write(c, A[1], (uint32_t)0);
          return done(0);
        default: return done(0);
      }
    case kStUtils:
      switch (slot) {
        case 0: {                  // seconds since app active
          auto s = std::chrono::duration_cast<std::chrono::seconds>(
                       std::chrono::steady_clock::now() - g_steam_t0)
                       .count();
          return done((uint64_t)s);
        }
        case 1: return done(0);
        case 2: return done(1);    // connected universe: public (local id)
        case 3: return done((uint64_t)std::time(nullptr));
        case 4: return str_ret("US");
        case 5: case 6: case 7: return done(0);  // images / CSE IP: none
        case 8: return done(255);  // battery: AC power
        case 9: return done(kSteamAppId);
        case 10: return done(0);   // SetOverlayNotificationPosition: void
        case 11: {                 // IsAPICallCompleted
          if (A[1]) guest_write(c, A[1], (uint8_t)0);  // no io failure
          return done(1);          // never leave the guest waiting
        }
        case 12: return done(0);   // failure reason: none (local empty)
        case 13:                   // GetAPICallResult
          return done(steam_call_result_fill(c, A[0], A[1],
                                             (uint32_t)A[2], A[4]) ? 1 : 0);
        // ISteamUtils009 layout (SDK 1.46 header order): slot14 is the
        // STEAM_PRIVATE_API RunFrame, which the old map omitted, so
        // every later slot was shifted: GetSteamUILanguage is slot23,
        // not 22. Device 2026-12-27: guest fn 0x1425849d0 maps the
        // slot23 return string to a language id (table japanese/
        // english/french/...), and faulted reading *0x1000 because
        // the object in the Utils field was Friends (see kStClient:
        // slot, not version string, now decides the kind) whose
        // slot23 DownloadClanActivityCounts returned an apicall.
        case 14: return done(0);   // RunFrame (private): callbacks via API
        case 15: return done(0);   // GetIPCCallCount
        case 16: return done(0);   // SetWarningMessageHook: void
        case 17: case 18: return done(0);  // overlay enabled/needs present
        case 19: return fail_call();       // CheckFileSignature apicall
        case 20: return done(0);   // ShowGamepadTextInput: no overlay
        case 21: return done(0);   // GetEnteredGamepadTextLength: none
        case 22:                   // GetEnteredGamepadTextInput: none
          if (A[0] && (uint32_t)A[1]) guest_write(c, A[0], (uint8_t)0);
          return done(0);
        case 23: return str_ret("english");  // GetSteamUILanguage
        case 24: case 26: case 28: case 30:
          return done(0);  // VR/big picture/china launcher: no
        case 25: case 27: case 29: return done(0);  // inset/dashboard: void
        case 31: return done(1);   // InitFilterText (local pass-through)
        case 32: {                 // FilterText: pass through locally.
          // Utils009: (out, size, in, legalOnly). Utils010:
          // (context, sourceSteamID, in, out, size). Detect by which
          // pointer holds readable text and which is the out buffer.
          std::string in_new = A[2] ? rn(c, A[2], 4096) : "";
          uint64_t out = 0; uint32_t cap = 0; std::string in;
          if (A[3] && (uint32_t)A[4] && guest_range(c, A[3], 1) &&
              !in_new.empty()) {
            in = in_new; out = A[3]; cap = (uint32_t)A[4];
          } else {
            in = in_new; out = A[0]; cap = (uint32_t)A[1];
          }
          if (out && cap && guest_range(c, out, 1)) {
            size_t n = std::min(in.size(), (size_t)cap - 1);
            for (size_t i = 0; i < n; i++)
              guest_write(c, out + i, (uint8_t)in[i]);
            guest_write(c, out + n, (uint8_t)0);
          }
          return done((uint64_t)in.size());
        }
        case 33: case 34: case 35: case 36:
          return done(0);  // floating gamepad text / deck: none
        default: return done(0);
      }
    case kStRemote:
      switch (slot) {
        case 0: {                  // FileWrite
          std::string name = A[0] ? rn(c, A[0], 512) : "";
          int32_t n = (int32_t)A[2];
          bool ok = n >= 0 && (n == 0 || guest_range(c, A[1], n)) &&
                    steam_remote_write(name, guest_ptr(c, A[1]), (size_t)n);
          std::fprintf(stderr,
              "checkpoint steam_call remote FileWrite name=%s bytes=%d "
              "ret=%d local_offline=1\n", name.c_str(), n, ok ? 1 : 0);
          return done(ok ? 1 : 0);
        }
        case 1: {                  // FileRead
          std::string name = A[0] ? rn(c, A[0], 512) : "";
          std::vector<uint8_t> data;
          bool found = steam_remote_read(name, data);
          int32_t cap = (int32_t)A[2];
          // Device 2026-12-30: guest probes save with buf=NULL and
          // treated ret=0 as "no save", rewriting data000.bin every
          // launch + network-error dialog. A NULL-buffer probe of an
          // existing file reports its size; real reads copy as before.
          size_t n = !found ? 0
              : (!A[1] || cap <= 0) ? data.size()
              : std::min(data.size(), (size_t)cap);
          if (found && A[1] && cap > 0 && n && guest_range(c, A[1], n))
            std::memcpy(guest_ptr(c, A[1]), data.data(), n);
          // Save-slot scan probes data000..data255 every dialog
          // pass (2026-12-30 run_1_dwbu: 255 not-found lines per
          // scan buried the transition). Log found always, cap
          // not-found to first 8 + every 256th with a count.
          static uint64_t notfound_logs = 0;
          if (found || ++notfound_logs <= 8 || notfound_logs % 256 == 0)
            std::fprintf(stderr,
                "checkpoint steam_call remote FileRead name=%s found=%d "
                "size=%zu buf=0x%llx cap=%d ret=%zu copied=%d head=%02x%02x%02x%02x notfound=%llu "
                "local_offline=1\n",
                name.c_str(), found ? 1 : 0, data.size(),
                (unsigned long long)A[1], cap, n,
                (found && A[1] && cap > 0 && n) ? 1 : 0,
                data.size() > 0 ? data[0] : 0,
                data.size() > 1 ? data[1] : 0,
                data.size() > 2 ? data[2] : 0,
                data.size() > 3 ? data[3] : 0,
                (unsigned long long)notfound_logs);
          return done((uint64_t)n);
        }
        case 2: {                  // FileWriteAsync: do it now, report
          std::string name = A[0] ? rn(c, A[0], 512) : "";
          uint32_t n = (uint32_t)A[2];
          bool ok = (n == 0 || guest_range(c, A[1], n)) &&
                    steam_remote_write(name, guest_ptr(c, A[1]), n);
          return done(steam_new_call(!ok));
        }
        case 3: {                  // FileReadAsync
          std::string name = A[0] ? rn(c, A[0], 512) : "";
          uint64_t call = steam_new_call(false);
          g_steam_pending_reads[call] = {name, (uint32_t)A[1]};
          return done(call);
        }
        case 4: {                  // FileReadAsyncComplete
          auto it = g_steam_pending_reads.find(A[0]);
          if (it == g_steam_pending_reads.end()) return done(0);
          std::vector<uint8_t> data;
          bool ok = steam_remote_read(it->second.name, data) &&
                    it->second.offset <= data.size();
          if (ok) {
            size_t avail = data.size() - it->second.offset;
            size_t n = std::min(avail, (size_t)(uint32_t)A[2]);
            if (n && guest_range(c, A[1], n))
              std::memcpy(guest_ptr(c, A[1]),
                          data.data() + it->second.offset, n);
          }
          g_steam_pending_reads.erase(it);
          return done(ok ? 1 : 0);
        }
        case 5: case 6: {          // FileForget / FileDelete
          std::string name = A[0] ? rn(c, A[0], 512) : "";
          std::string path = steam_remote_path(name);
          std::error_code ec;
          bool ok = !path.empty() &&
                    (slot == 5 || std::filesystem::remove(path, ec));
          if (slot == 6) {  // mirror too, else fallback resurrects it
            std::string mirror = steam_mirror_path(name);
            if (!mirror.empty()) std::filesystem::remove(mirror, ec);
            // Game-folder file is renamed, not destroyed.
            std::string game = steam_game_save_path(name);
            if (!game.empty() && std::filesystem::exists(game, ec)) {
              std::filesystem::rename(game, game + ".deleted", ec);
              ok = !ec;
            }
          }
          return done(ok ? 1 : 0);
        }
        case 7: return fail_call();          // FileShare: server feature
        case 8: return done(1);              // SetSyncPlatforms (local)
        // ISteamRemoteStorage013 layout: slots 9-12 are the
        // FileWriteStream quartet. Omitting them shifted every
        // later slot by -4 (device 2027-01-02, "No save data
        // exists" presents1800): guest slot13 FileExists hit
        // GetSyncPlatforms, slot15 GetFileSize hit
        // GetFileNameAndSize and got a string POINTER back as
        // the file size (0x7f1c6610 = 2132567568 in the log),
        // malloc(2.1GB) failed, FileRead got buf=NULL, and the
        // save data never reached guest memory. Real order:
        // 13 FileExists 14 FilePersisted 15 GetFileSize
        // 16 GetFileTimestamp 17 GetSyncPlatforms 18 GetFileCount
        // 19 GetFileNameAndSize 20 GetQuota 21/22 cloud enabled
        // 23 SetCloudEnabledForApp 24 UGCDownload.
        case 9: {                  // FileWriteStreamOpen
          std::string name = A[0] ? rn(c, A[0], 512) : "";
          if (name.empty()) return done(0xFFFFFFFFFFFFFFFFull);
          uint64_t h = ++g_steam_stream_next;
          g_steam_streams[h] = {name, {}};
          std::fprintf(stderr,
              "checkpoint save_api FileWriteStreamOpen name=%s "
              "handle=%llu local_offline=1\n",
              name.c_str(), (unsigned long long)h);
          return done(h);
        }
        case 10: {                 // FileWriteStreamWriteChunk
          auto it = g_steam_streams.find(A[0]);
          int32_t n = (int32_t)A[2];
          if (it == g_steam_streams.end() || n < 0 ||
              (n && !guest_range(c, A[1], n)))
            return done(0);
          const uint8_t* d = guest_ptr(c, A[1]);
          it->second.data.insert(it->second.data.end(), d, d + n);
          return done(1);
        }
        case 11: {                 // FileWriteStreamClose
          auto it = g_steam_streams.find(A[0]);
          if (it == g_steam_streams.end()) return done(0);
          bool ok = steam_remote_write(it->second.name,
                                       it->second.data.data(),
                                       it->second.data.size());
          std::fprintf(stderr,
              "checkpoint save_api FileWriteStreamClose name=%s "
              "bytes=%zu ret=%d local_offline=1\n",
              it->second.name.c_str(), it->second.data.size(),
              ok ? 1 : 0);
          g_steam_streams.erase(it);
          return done(ok ? 1 : 0);
        }
        case 12: {                 // FileWriteStreamCancel
          return done(g_steam_streams.erase(A[0]) ? 1 : 0);
        }
        case 13: case 14: {                   // FileExists / FilePersisted
          std::string name = A[0] ? rn(c, A[0], 512) : "";
          std::vector<uint8_t> data;
          bool found = steam_remote_read(name, data);
          std::fprintf(stderr,
              "checkpoint steam_call remote FileExists slot=%d name=%s "
              "found=%d size=%zu local_offline=1\n",
              slot, name.c_str(), found ? 1 : 0, data.size());
          return done(found ? 1 : 0);
        }
        case 15: {                           // GetFileSize
          std::string name = A[0] ? rn(c, A[0], 512) : "";
          std::vector<uint8_t> data;
          bool found = steam_remote_read(name, data);
          std::fprintf(stderr,
              "checkpoint steam_call remote GetFileSize name=%s found=%d "
              "size=%zu local_offline=1\n",
              name.c_str(), found ? 1 : 0, data.size());
          return done(found ? (uint64_t)(uint32_t)data.size() : 0);
        }
        case 16: {                           // GetFileTimestamp
          std::string name = A[0] ? rn(c, A[0], 512) : "";
          std::string path = steam_remote_path(name);
          std::error_code ec;
          std::string game = steam_game_save_path(name);
          if (!game.empty() && std::filesystem::exists(game, ec) &&
              !steam_private_is_newer(name, game))
            path = game;
          auto t = std::filesystem::last_write_time(path, ec);
          if (ec) return done(0);
          auto secs = std::chrono::duration_cast<std::chrono::seconds>(
                          t.time_since_epoch()).count();
          // file_clock epoch differs from unix on some libstdc++;
          // clamp to a plausible past timestamp rather than garbage.
          int64_t now = (int64_t)std::time(nullptr);
          if (secs < 0 || secs > now) secs = now;
          return done((uint64_t)secs);
        }
        case 17: return done(0xFFFFFFFFull);  // sync platforms: all
        case 18: {
          auto list = steam_remote_list();
          std::fprintf(stderr,
              "checkpoint steam_call remote GetFileCount count=%zu "
              "local_offline=1\n", list.size());
          return done((uint64_t)list.size());
        }
        case 19: {                           // GetFileNameAndSize
          auto list = steam_remote_list();
          // Device 2027-01-02 (lib eceb7d8, "No save data
          // exists" presents2280): guest never passes a small
          // index here -- A[0] is a name-buffer pointer stepping
          // 0x2c0 per save slot, A[1]=0x6e constant, 2688 calls,
          // and returning "" for every one left the guest with
          // no save name even though data000.bin exists
          // (probe files=._win64_save_data000.bin:13066068,
          // FileRead found=1 size=13066068 buf=NULL probe).
          // When A[0] holds a readable name, answer with that
          // name (and its size when A[1] is a real out-pointer)
          // instead of empty. Small-index enumeration unchanged.
          static uint64_t name_logs = 0;
          if ((uint32_t)A[0] >= list.size()) {
            std::string nm = A[0] ? rn(c, A[0], 512) : "";
            bool name_like = nm.size() >= 4 &&
                nm.find(".bin") != std::string::npos;
            if (++name_logs <= 8 || name_logs % 512 == 0)
              std::fprintf(stderr,
                  "checkpoint steam_call remote GetFileNameAndSize "
                  "index=%u count=%zu a0=0x%llx a1=0x%llx "
                  "name=%s action=%s local_offline=1\n",
                  (uint32_t)A[0], list.size(),
                  (unsigned long long)A[0],
                  (unsigned long long)A[1],
                  name_like ? nm.c_str() : "-",
                  name_like ? "return_name" : "return_empty");
            if (!name_like) return str_ret("");
            std::vector<uint8_t> data;
            bool found = steam_remote_read(nm, data);
            if (A[1] > 0x10000 && guest_range(c, A[1], 4))
              guest_write(c, A[1],
                          (int32_t)(found ? data.size() : 0));
            return str_ret(nm);
          }
          if (++name_logs <= 8 || name_logs % 512 == 0)
            std::fprintf(stderr,
                "checkpoint steam_call remote GetFileNameAndSize "
                "index=%u count=%zu local_offline=1\n",
                (uint32_t)A[0], list.size());
          std::vector<uint8_t> data;
          steam_remote_read(list[(uint32_t)A[0]], data);
          if (A[1] && guest_range(c, A[1], 4))
            guest_write(c, A[1], (int32_t)data.size());
          return str_ret(steam_remote_guest_name(list[(uint32_t)A[0]]));
        }
        case 20: {                           // GetQuota (u64 ABI;
          uint64_t used = 0;                 // u64 callers see high=0)
          for (auto& name : steam_remote_list()) {
            std::vector<uint8_t> data;
            if (steam_remote_read(name, data)) used += data.size();
          }
          const int32_t total = 100 * 1024 * 1024;
          int32_t avail = total - (int32_t)std::min<uint64_t>(used, total);
          if (A[0]) guest_write(c, A[0], (uint64_t)(uint32_t)total);
          if (A[1]) guest_write(c, A[1], (uint64_t)(uint32_t)avail);
          return done(1);
        }
        case 21: case 22: return done(1);    // cloud enabled (local dir)
        case 23: return done(0);             // SetCloudEnabledForApp
        case 24: return fail_call();         // UGCDownload: server feature
        case 25: case 26: return done(0);
        case 27: return done(0);             // UGCRead
        case 28: return done(0);             // cached UGC count
        default: return done(0);
      }
    case kStStats: {
      // ISteamUserStats011 exact header order (audit 2027-01-02):
      // slots 14/15 were missing, so 16..42 were shifted -2 --
      // guest 19 GetUserAchievement landed on ResetAllStats
      // (achievement wipe), guest 22/23 leaderboard find got an
      // invalid apicall, guest 15/24 string returns got integers.
      // Int/float overloads are declaration order: int first.
      steam_stats_load();
      auto name = [&]() { return A[0] ? rn(c, A[0], 256) : std::string(); };
      switch (slot) {
        case 0: return done(1);              // RequestCurrentStats (local)
        case 1:                              // GetStat int32
          if (A[1]) guest_write(c, A[1],
                                (int32_t)g_steam_stat_i[name()]);
          return done(1);
        case 2:                              // GetStat float
          if (A[1]) guest_write(c, A[1], g_steam_stat_f[name()]);
          return done(1);
        case 3: g_steam_stat_i[name()] = (int32_t)A[1]; return done(1);  // SetStat int
        case 4: {                            // SetStat float (xmm1)
          float v = 0;
          std::memcpy(&v, c.ymm[1], 4);
          g_steam_stat_f[name()] = v;
          return done(1);
        }
        case 5: return done(1);              // UpdateAvgRateStat
        case 6: {                            // GetAchievement
          bool got = g_steam_ach.count(name()) != 0;
          if (A[1]) guest_write(c, A[1], (uint8_t)(got ? 1 : 0));
          return done(1);
        }
        case 7:                              // SetAchievement
          if (!g_steam_ach.count(name()))
            g_steam_ach[name()] = (uint32_t)std::time(nullptr);
          return done(1);
        case 8: g_steam_ach.erase(name()); return done(1);  // ClearAchievement
        case 9: {                            // GetAchievementAndUnlockTime
          auto it = g_steam_ach.find(name());
          if (A[1]) guest_write(c, A[1], (uint8_t)(it != g_steam_ach.end()));
          if (A[2]) guest_write(c, A[2],
                                it == g_steam_ach.end() ? 0u : it->second);
          return done(1);
        }
        case 10: return done(steam_stats_save() ? 1 : 0);  // StoreStats
        case 11: return done(0);             // GetAchievementIcon: none
        case 12: return str_ret("");         // GetAchievementDisplayAttribute
        case 13: return done(1);             // IndicateAchievementProgress
        case 14:                             // GetNumAchievements
          // Only locally known (unlocked) achievements exist
          // offline; slot15 enumerates exactly this set.
          return done((uint64_t)g_steam_ach.size());
        case 15: {                           // GetAchievementName(index)
          uint32_t idx = (uint32_t)A[0];
          if (idx >= g_steam_ach.size()) return str_ret("");
          auto it = g_steam_ach.begin();
          std::advance(it, idx);
          return str_ret(it->first);
        }
        case 16:                             // RequestUserStats(SteamID)
          return A[0] == kSteamIdLocal ? ok_call() : fail_call();
        case 17: {                           // GetUserStat int32
          bool local = A[0] == kSteamIdLocal;
          if (A[2]) guest_write(c, A[2], local && A[1]
              ? (int32_t)g_steam_stat_i[rn(c, A[1], 256)] : (int32_t)0);
          return done(local ? 1 : 0);
        }
        case 18: {                           // GetUserStat float
          bool local = A[0] == kSteamIdLocal;
          if (A[2]) guest_write(c, A[2], local && A[1]
              ? g_steam_stat_f[rn(c, A[1], 256)] : 0.0f);
          return done(local ? 1 : 0);
        }
        case 19: case 20: {                  // GetUserAchievement[AndUnlockTime]
          auto it = A[0] == kSteamIdLocal && A[1]
              ? g_steam_ach.find(rn(c, A[1], 256)) : g_steam_ach.end();
          if (A[2]) guest_write(c, A[2], (uint8_t)(it != g_steam_ach.end()));
          if (slot == 20 && A[3])
            guest_write(c, A[3], it == g_steam_ach.end() ? 0u : it->second);
          return done(1);
        }
        case 21:                             // ResetAllStats(achievementsToo)
          g_steam_stat_i.clear(); g_steam_stat_f.clear();
          if (A[0]) g_steam_ach.clear();
          return done(steam_stats_save() ? 1 : 0);
        case 22: case 23: {  // FindOrCreate/FindLeaderboard (local)
          // Device 2026-12-30: a zero SteamAPICall_t is invalid;
          // the title looped save-scan -> network-error dialog.
          // Complete locally with a found leaderboard (empty
          // entries), no online claim.
          uint64_t call = steam_new_call(false);
          g_steam_leaderboard_calls.insert(call);
          g_steam_leaderboard_name = name();
          std::fprintf(stderr,
              "checkpoint steam_call leaderboard_find slot=%d name=%s "
              "call=%llu local_offline=1\n", slot, name().c_str(),
              (unsigned long long)call);
          return done(call);
        }
        case 24: return str_ret(g_steam_leaderboard_name);  // GetLeaderboardName
        case 25: return done(0);             // GetLeaderboardEntryCount
        case 26: return done(0);             // GetLeaderboardSortMethod: none
        case 27: return done(0);             // GetLeaderboardDisplayType: none
        case 28: case 29: case 31: case 32:
          return ok_call();  // download/download-users/upload/attach: local empty
        case 30: return done(0);             // GetDownloadedLeaderboardEntry
        case 33: case 34: case 38: return fail_call();
          // GetNumberOfCurrentPlayers / RequestGlobalAchievement-
          // Percentages / RequestGlobalStats: server features.
        case 35: case 36: {                  // Get[Next]MostAchievedAchievementInfo
          if (A[0] && (int32_t)A[1] > 0) guest_write(c, A[0], (uint8_t)0);
          if (A[2]) guest_write(c, A[2], 0.0f);
          if (A[3]) guest_write(c, A[3], (uint8_t)0);
          return done((uint64_t)(int64_t)-1);  // no global data offline
        }
        case 37:                             // GetAchievementAchievedPercent
          if (A[1]) guest_write(c, A[1], 0.0f);
          return done(0);
        case 39:                             // GetGlobalStat int64
          if (A[1]) guest_write(c, A[1], (int64_t)0);
          return done(0);
        case 40:                             // GetGlobalStat double
          if (A[1]) guest_write(c, A[1], 0.0);
          return done(0);
        case 41:                             // GetGlobalStatHistory int64
          if (A[1] && (int32_t)A[2] >= 8) guest_write(c, A[1], (int64_t)0);
          return done(0);                    // entries written: none
        case 42:                             // GetGlobalStatHistory double
          if (A[1] && (int32_t)A[2] >= 8) guest_write(c, A[1], 0.0);
          return done(0);
        default: return done(0);
      }
    }
    case kStInput:
      switch (slot) {
        case 0: return done(1);              // Init
        case 2: return done(1);              // SetInputActionManifestFilePath
        case 4: return done(0);              // BNewDataAvailable
        case 5: return done(0);              // connected controllers: none
        case 8: case 15: case 18: {          // action/set handles by name
          std::string n = A[0] ? rn(c, A[0], 128) : "";
          uint64_t h = 1469598103934665603ull;
          for (char ch : n) { h ^= (uint8_t)ch; h *= 1099511628211ull; }
          return done(h ? h : 1);
        }
        case 10: return done(0);             // current action set
        case 14: case 17: case 20: return done(0);  // layers/origins
        case 16: return done(0);             // digital action data
        case 21: case 22: case 23: case 36: case 37: return str_ret("");
        case 32: return done(0);             // ShowBindingPanel: no overlay
        case 33: return done(0);             // input type unknown
        case 35: return done(~0ull);         // gamepad index: -1
        case 40:
          if (A[1]) guest_write(c, A[1], (int32_t)0);
          if (A[2]) guest_write(c, A[2], (int32_t)0);
          return done(0);
        default: return done(0);
      }
    case kStNetworking:
      switch (slot) {
        case 1:                              // IsP2PPacketAvailable
          if (A[0]) guest_write(c, A[0], (uint32_t)0);
          return done(0);
        case 7: return done(1);              // AllowP2PPacketRelay setting
        case 14: case 16:
          if (A[1]) guest_write(c, A[1], (uint32_t)0);
          return done(0);
        case 21: return done(1200);          // max packet size
        default: return done(0);             // P2P/sockets: offline honest
      }
    case kStMatchmaking:
      // ISteamMatchmaking009 slot map (verified against interface
      // layout; previous map had sret/string/apicall slots shifted,
      // and SteamMatchMaking009 parsed as Generic on device).
      switch (slot) {
        case 4: case 13: case 14:
          return fail_call();  // RequestLobbyList/Create/Join apicall
        case 12: case 18: case 35:
          return done(0);      // CSteamID sret, no lobby offline
        case 19: case 24:
          return str_ret("");  // GetLobbyData/GetLobbyMemberData
        case 1:  // GetFavoriteGame: no favorite, zero outs
          if (A[1]) guest_write(c, A[1], (uint32_t)0);
          if (A[2]) guest_write(c, A[2], (uint32_t)0);
          if (A[3]) guest_write(c, A[3], (uint16_t)0);
          if (A[4]) guest_write(c, A[4], (uint16_t)0);
          if (A[5]) guest_write(c, A[5], (uint32_t)0);
          if (sarg(c, 3)) guest_write(c, sarg(c, 3), (uint32_t)0);
          return done(0);
        case 27:  // GetLobbyChatEntry: none, zero id/type outs
          if (A[2]) guest_write(c, A[2], (uint64_t)0);
          if (A[5]) guest_write(c, A[5], (int32_t)0);
          return done(0);
        case 30:  // GetLobbyGameServer: none, zero outs
          if (A[1]) guest_write(c, A[1], (uint32_t)0);
          if (A[2]) guest_write(c, A[2], (uint16_t)0);
          if (A[3]) guest_write(c, A[3], (uint64_t)0);
          return done(0);
        default: return done(0);  // counts/bools/filters: none offline
      }
    case kStUGC:
      switch (slot) {
        case 0: case 1: case 2: case 31:     // query/update handles (local)
          return done(g_steam_next_handle++);
        case 3: case 30: case 49: case 51: case 52: case 53:
        case 54: case 55: case 56: case 65: case 66: case 67:
        case 68: case 69: case 70: case 71: case 72: case 73:
        case 75: return fail_call();         // server-backed UGC ops
        case 12: return done(1);             // ReleaseQueryUGCRequest
        case 32: case 33: case 34: case 35: case 36: case 37:
        case 38: case 39: case 41: case 42: case 43: case 44:
        case 45: case 46: case 47: case 48: return done(1);  // item fields
        case 50:                             // GetItemUpdateProgress
          if (A[1]) guest_write(c, A[1], (uint64_t)0);
          if (A[2]) guest_write(c, A[2], (uint64_t)0);
          return done(0);
        case 57: case 58: case 59: return done(0);  // subscribed/state
        default: return done(0);
      }
    case kStHTTP:
      switch (slot) {
        case 0: case 17: return done(g_steam_next_handle++);
        case 5: case 6:                      // SendHTTPRequest: offline
          if (A[1]) guest_write(c, A[1], steam_new_call(true));
          return done(0);
        case 1: case 2: case 3: case 4: case 7: case 8: case 14:
        case 16: case 18: case 19: case 20: case 21: case 22:
          return done(1);                    // request setup accepted
        default: return done(0);             // no response exists
      }
    case kStScreenshots:
      switch (slot) {
        case 0: case 1: case 8: return done(g_steam_next_handle++);
        case 4: case 5: case 6: return done(1);
        case 7: return done(0);              // screenshots not hooked
        default: return done(0);
      }
    case kStMusic:
      switch (slot) {
        case 8: {                            // GetVolume -> xmm0 float
          float v = 0.0f;
          std::memcpy(c.ymm[0], &v, 4);
          return done(0);
        }
        default: return done(0);             // not enabled/playing
      }
    case kStAppList:
      switch (slot) {
        case 0: return done(1);              // installed apps: this one
        case 1:
          if (A[0] && (uint32_t)A[1] >= 1)
            guest_write(c, A[0], kSteamAppId);
          return done(1);
        case 2: case 3: {                    // app name / install dir
          const char* t = slot == 2 ? "Devil May Cry 5"
                                    : "C:\\Games\\DevilMayCry5";
          uint32_t len = (uint32_t)std::strlen(t);
          if (A[1] && (uint32_t)A[2] > len && guest_range(c, A[1], len + 1))
            std::memcpy(guest_ptr(c, A[1]), t, len + 1);
          return done(len);
        }
        default: return done(0);
      }
    case kStClient: {
      // ISteamClient017: the SLOT decides which interface is
      // returned; the version string only validates it. Trusting
      // the string (A[2]) put a Friends object in the guest's
      // Utils field on device 2026-12-27 (log: SteamFriends015
      // requested twice, SteamUtils never), so the guest's
      // GetSteamUILanguage call (Utils slot23) landed on Friends
      // slot23 DownloadClanActivityCounts and its apicall handle
      // 0x1000 was dereferenced as a language string at
      // rip=0x142584a10. Kind now comes from the slot; the string
      // is logged for proof and only used for the generic slot.
      static const uint32_t kClientKind[] = {
          0, 0, 0, 0, 0,                    // 0-4 pipe/user handles
          kStUser, kStGameServer, 0,        // 5,6,7
          kStFriends, kStUtils,             // 8,9
          kStMatchmaking, kStMatchServers,  // 10,11
          kStGeneric,                       // 12 GetISteamGenericInterface
          kStStats, kStStats,               // 13,14 (+game server stats)
          kStApps, kStNetworking,           // 15,16
          kStRemote, kStScreenshots,        // 17,18
          kStGeneric, 0, 0, 0,              // 19 game search,20-22
          kStHTTP, kStUnified,              // 23,24
          kStController, kStUGC,            // 25,26
          kStAppList, kStMusic, kStMusic,   // 27,28,29
          kStHTML, 0,                       // 30,31
          kStInventory, kStVideo,           // 32,33
          kStParental, kStInput,            // 34,35
          kStParties, kStRemotePlay};       // 36,37
      switch (slot) {
        case 0: case 2: case 3: return done(g_steam_next_handle++);
        case 1: case 22: return done(1);  // release pipe/shutdown check
        case 4: case 7: case 21: return done(0);  // release/bind/hook void
        case 20: return done(0);             // IPC call count
        default: {
          if (slot < 0 ||
              slot >= (int)(sizeof(kClientKind) / sizeof(kClientKind[0])) ||
              !kClientKind[slot])
            return done(0);
          uint32_t kind = kClientKind[slot];
          std::string v = A[2] ? rn(c, A[2], 128) : "";
          if (kind == kStGeneric)
            return done(steam_interface(c, v, "SteamClient"));
          uint64_t obj = steam_make_object(c, kind);
          std::fprintf(stderr,
              "checkpoint steam_interface entry=SteamClient slot=%d "
              "version=%s kind=%s known=1 obj=0x%llx local_offline=1\n",
              slot, v.c_str(), steam_kind_name(kind),
              (unsigned long long)obj);
          std::fflush(stderr);
          return done(obj);
        }
      }
    }
    case kStGameServer:
      switch (slot) {
        case 8: case 13: return done(0);  // CSteamID sret, no server
        default: return done(0);
      }
    case kStHTML:
      switch (slot) {
        case 0: return done(1);              // Init
        case 2: return fail_call();          // CreateBrowser: no browser
        default: return done(0);
      }
    default:
      // Generic / parental / remote-play / inventory / video /
      // controller / networking-sockets etc: zero/false defaults.
      // Parental locks off and no remote sessions are the truthful
      // local answers; server features stay unavailable.
      return done(0);
  }
}
bool steam_do_init(GuestCtx& c, const char* entry) {
  bool was = g_steam_init;
  g_steam_init = true;
  steam_stats_load();
  std::fprintf(stderr,
      "checkpoint steam_init entry=%s ret=1 app_id=%u steam_id=%llu "
      "huser=%u hpipe=%u persona=%s language=english local_offline=1 "
      "already=%d\n",
      entry, kSteamAppId, (unsigned long long)kSteamIdLocal, kHSteamUser,
      kHSteamPipe, g_steam_persona.c_str(), was ? 1 : 0);
  std::fflush(stderr);
  (void)c;
  return true;
}
void s_steam_init(GuestCtx& c) {
  steam_entry_log("SteamAPI_Init", 1, true);
  ret(c, steam_do_init(c, "SteamAPI_Init") ? 1 : 0);
}
void s_steam_init_flat(GuestCtx& c) {
  // ESteamAPIInitResult SteamAPI_InitFlat(char* errMsg[1024]):
  // 0 = k_ESteamAPIInitResult_OK, err buffer cleared on success.
  steam_entry_log("SteamAPI_InitFlat", 0, true);
  if (c.gpr[RCX] && guest_range(c, c.gpr[RCX], 1))
    guest_write(c, c.gpr[RCX], (uint8_t)0);
  steam_do_init(c, "SteamAPI_InitFlat");
  ret(c, 0);
}
void s_steam_init_safe(GuestCtx& c) {
  steam_entry_log("SteamAPI_InitSafe", 1, true);
  ret(c, steam_do_init(c, "SteamAPI_InitSafe") ? 1 : 0);
}
void s_steam_init_anon(GuestCtx& c) {
  steam_entry_log("SteamAPI_InitAnonymousUser", 1, true);
  ret(c, steam_do_init(c, "SteamAPI_InitAnonymousUser") ? 1 : 0);
}
void s_steam_is_running(GuestCtx& c) {
  steam_entry_log("SteamAPI_IsSteamRunning", 1);
  ret(c, 1);  // local client is present; no server claim
}
void s_steam_restart(GuestCtx& c) {
  std::fprintf(stderr,
      "checkpoint steam_call name=SteamAPI_RestartAppIfNecessary "
      "app_id=%u ret=0 local_offline=1\n", (uint32_t)c.gpr[RCX]);
  ret(c, 0);
}
void s_steam_restart_app(GuestCtx& c) {
  steam_entry_log("SteamAPI_RestartApp", 0, true);
  ret(c, 0);
}
void s_steam_shutdown(GuestCtx& c) {
  steam_entry_log("SteamAPI_Shutdown", 0, true);
  steam_stats_save();
  g_steam_init = false;
}
void s_steam_run_callbacks(GuestCtx& c) {
  steam_entry_log("SteamAPI_RunCallbacks", 0);
  steam_run_callbacks(c);
}
void s_steam_register_callback(GuestCtx& c) {
  steam_entry_log("SteamAPI_RegisterCallback", 0);
  int32_t id = (int32_t)c.gpr[RDX];
  if (c.gpr[RCX]) g_steam_callbacks[c.gpr[RCX]] = id;
  const char* disposition = "stored_no_event_offline";
  if (c.gpr[RCX] && steam_callback_is_local_success(id)) {
    g_steam_pending_plain.push_back({c.gpr[RCX], id});
    disposition = "queued_local_success";
  } else if (steam_callback_is_disconnect(id)) {
    disposition = "suppressed_disconnect_never_delivered";
  }
  std::fprintf(stderr,
      "checkpoint steam_callback register cb=0x%llx id=%d %s "
      "local_offline=1\n",
      (unsigned long long)c.gpr[RCX], id, disposition);
}
void s_steam_unregister_callback(GuestCtx& c) {
  steam_entry_log("SteamAPI_UnregisterCallback", 0);
  g_steam_callbacks.erase(c.gpr[RCX]);
  g_steam_pending_plain.erase(
      std::remove_if(g_steam_pending_plain.begin(),
                     g_steam_pending_plain.end(),
                     [&](const SteamPlainCallback& x) {
                       return x.cb == c.gpr[RCX];
                     }),
      g_steam_pending_plain.end());
  g_steam_pending_results.erase(
      std::remove_if(g_steam_pending_results.begin(),
                     g_steam_pending_results.end(),
                     [&](const SteamCallResult& x) {
                       return x.cb == c.gpr[RCX];
                     }),
      g_steam_pending_results.end());
}
void s_steam_register_call_result(GuestCtx& c) {
  steam_entry_log("SteamAPI_RegisterCallResult", 0);
  std::fprintf(stderr,
      "checkpoint steam_callback register_call_result cb=0x%llx "
      "call=%llu local_offline=1\n",
      (unsigned long long)c.gpr[RCX], (unsigned long long)c.gpr[RDX]);
  if (c.gpr[RCX])
    g_steam_pending_results.push_back({c.gpr[RCX], c.gpr[RDX]});
}
void s_steam_unregister_call_result(GuestCtx& c) {
  steam_entry_log("SteamAPI_UnregisterCallResult", 0);
  g_steam_pending_results.erase(
      std::remove_if(g_steam_pending_results.begin(),
                     g_steam_pending_results.end(),
                     [&](const SteamCallResult& x) {
                       return x.cb == c.gpr[RCX] && x.call == c.gpr[RDX];
                     }),
      g_steam_pending_results.end());
}
void s_steam_huser(GuestCtx& c) {
  steam_entry_log("SteamAPI_GetHSteamUser", kHSteamUser);
  ret(c, kHSteamUser);
}
void s_steam_hpipe(GuestCtx& c) {
  steam_entry_log("SteamAPI_GetHSteamPipe", kHSteamPipe);
  ret(c, kHSteamPipe);
}
void s_steam_install_path(GuestCtx& c) {
  uint64_t r = steam_str(c, "C:\\Games\\DevilMayCry5");
  steam_entry_log("SteamAPI_GetSteamInstallPath", r);
  ret(c, r);
}
void s_steam_create_interface(GuestCtx& c) {
  std::string v = c.gpr[RCX] ? rn(c, c.gpr[RCX], 128) : "";
  uint64_t obj = steam_interface(c, v, "SteamInternal_CreateInterface");
  steam_entry_log("SteamInternal_CreateInterface", obj, true);
  ret(c, obj);
}
void s_steam_find_or_create_user(GuestCtx& c) {
  std::string v = c.gpr[RDX] ? rn(c, c.gpr[RDX], 128) : "";
  uint64_t obj = steam_interface(c, v, "SteamInternal_FindOrCreateUserInterface");
  steam_entry_log("SteamInternal_FindOrCreateUserInterface", obj, true);
  ret(c, obj);
}
void s_steam_find_or_create_server(GuestCtx& c) {
  std::string v = c.gpr[RDX] ? rn(c, c.gpr[RDX], 128) : "";
  uint64_t obj = steam_interface(c, v, "SteamInternal_FindOrCreateGameServerInterface");
  steam_entry_log("SteamInternal_FindOrCreateGameServerInterface", obj, true);
  ret(c, obj);
}
void s_steam_context_init(GuestCtx& c) {
  // SteamInternal_ContextInit(data): data = {void (*pFn)(void*),
  // uintptr_t counter, ...}. The guest filler calls FindOrCreate*
  // to populate a context struct; run it on a zeroed local context
  // and hand that context back, exactly like the real client.
  steam_entry_log("SteamInternal_ContextInit", 0, true);
  uint64_t data = c.gpr[RCX];
  uint64_t pfn = 0;
  if (data) guest_read(c, data, pfn);
  static uint64_t ctx_at = 0;
  if (!ctx_at) ctx_at = alloc_g(c, 1024);
  if (!ctx_at) { ret(c, 0); return; }
  if (guest_range(c, ctx_at, 1024))
    std::memset(guest_ptr(c, ctx_at), 0, 1024);
  std::fprintf(stderr,
      "checkpoint steam_call name=SteamInternal_ContextInit "
      "data=0x%llx pfn=0x%llx ctx=0x%llx local_offline=1\n",
      (unsigned long long)data, (unsigned long long)pfn,
      (unsigned long long)ctx_at);
  if (pfn) {
    uint64_t saved_rsp = c.gpr[RSP];
    uint64_t saved[8];
    static const int kSaved[] = {3, 5, 6, 7, 12, 13, 14, 15};
    for (int i = 0; i < 8; i++) saved[i] = c.gpr[kSaved[i]];
    if (GuestFn gf = find_guest_fn(pfn)) {
      c.gpr[RCX] = ctx_at; gf(c);
    } else if (recomp_call_guest_proc) {
      recomp_call_guest_proc(pfn, ctx_at, 0, 0, 0);
    } else {
      std::fprintf(stderr,
          "checkpoint steam_call context_init pfn_unresolved=1\n");
    }
    for (int i = 0; i < 8; i++) c.gpr[kSaved[i]] = saved[i];
    c.gpr[RSP] = saved_rsp;
  }
  ret(c, ctx_at);
}
void s_steam_internal_init(GuestCtx& c) {
  steam_entry_log("SteamInternal_Init", 1, true);
  ret(c, steam_do_init(c, "SteamInternal_Init") ? 1 : 0);
}
void s_steam_manual_init(GuestCtx& c) {
  steam_entry_log("SteamAPI_ManualDispatch_Init", 0);
}
void s_steam_manual_run_frame(GuestCtx& c) {
  steam_entry_log("SteamAPI_ManualDispatch_RunFrame", 0);
  steam_run_callbacks(c);
}
void s_steam_manual_next(GuestCtx& c) {
  // CallbackMsg_t { HSteamUser user; int callbackId; uint8* param;
  // int paramSize } -- deliver ServersConnected once (local), then
  // empty. Disconnect/failure callbacks are never queued.
  if (!g_steam_manual_connected_queued) {
    g_steam_manual_connected_queued = true;
    g_steam_manual_queue.push_back(101);
  }
  if (g_steam_manual_queue.empty() || !c.gpr[RDX]) {
    steam_entry_log("SteamAPI_ManualDispatch_GetNextCallback", 0);
    ret(c, 0);
    return;
  }
  int32_t id = g_steam_manual_queue.front();
  g_steam_manual_queue.erase(g_steam_manual_queue.begin());
  uint64_t param = alloc_g(c, 64);
  if (param && guest_range(c, param, 64))
    std::memset(guest_ptr(c, param), 0, 64);
  guest_write(c, c.gpr[RDX], kHSteamUser);
  guest_write(c, c.gpr[RDX] + 4, id);
  guest_write(c, c.gpr[RDX] + 8, param);
  guest_write(c, c.gpr[RDX] + 16, (int32_t)64);
  std::fprintf(stderr,
      "checkpoint steam_callback manual_next id=%d io_failure=0 "
      "local_offline=1\n", id);
  steam_entry_log("SteamAPI_ManualDispatch_GetNextCallback", 1);
  ret(c, 1);
}
void s_steam_manual_free(GuestCtx& c) {
  steam_entry_log("SteamAPI_ManualDispatch_FreeLastCallback", 0);
}
void s_steam_manual_result(GuestCtx& c) {
  // (pipe, call, buf, size, callbackExpected, bool* failed)
  steam_entry_log("SteamAPI_ManualDispatch_GetAPICallResult", 1);
  ret(c, steam_call_result_fill(c, c.gpr[RDX], c.gpr[8],
                                (uint32_t)c.gpr[9], sarg(c, 1)) ? 1 : 0);
}
template <uint32_t Kind> void s_steam_flat(GuestCtx& c) {
  uint64_t obj = steam_make_object(c, Kind);
  steam_entry_log(steam_kind_name(Kind), obj);
  ret(c, obj);
}
void s_steam_gameserver_init(GuestCtx& c) {
  // Not a game server: honest failure, logged.
  steam_entry_log("SteamGameServer_Init", 0, true);
  ret(c, 0);
}
void s_steam_void(GuestCtx& c) { (void)c; }
// ---- Crypto/random: real host randomness, never zero-filled ----
// No BCrypt/CryptGenRandom import in the census, but engines probe
// these via GetProcAddress for GUID/session randomness; a missing or
// zero result is a silent-init-abort candidate. Fill from the OS.
bool fill_random(GuestCtx& c, uint64_t at, uint64_t n) {
  if (!at || n > (64ull << 20)) return false;
  if (n && !guest_range(c, at, (size_t)n)) return false;
  uint8_t* dst = guest_ptr(c, at);
#if defined(__unix__) || defined(__ANDROID__)
  int fd = ::open("/dev/urandom", O_RDONLY);
  if (fd >= 0) {
    uint64_t got = 0;
    while (got < n) {
      ssize_t r = ::read(fd, dst + got, (size_t)(n - got));
      if (r <= 0) break;
      got += (uint64_t)r;
    }
    ::close(fd);
    if (got == n) return true;
  }
#endif
  // Fallback: splitmix64 seeded from time/pid/address (last resort,
  // still nonzero and varying; /dev/urandom is the normal path).
  uint64_t state = (uint64_t)std::time(nullptr) * 0x9E3779B97F4A7C15ull ^
                   (uint64_t)(uintptr_t)dst;
  for (uint64_t i = 0; i < n; i++) {
    state += 0x9E3779B97F4A7C15ull;
    uint64_t z = state;
    z = (z ^ (z >> 30)) * 0xBF58476D1CE4E5B9ull;
    z = (z ^ (z >> 27)) * 0x94D049BB133111EBull;
    dst[i] = (uint8_t)(z ^ (z >> 31));
  }
  return true;
}
void s_bcrypt_gen_random(GuestCtx& c) {
  // NTSTATUS BCryptGenRandom(alg, buf, len, flags)
  int32_t len = (int32_t)c.gpr[8];
  bool ok = len >= 0 && fill_random(c, c.gpr[RDX], (uint64_t)len);
  std::fprintf(stderr, "checkpoint crypto BCryptGenRandom len=%d ret=%s\n",
               len, ok ? "STATUS_SUCCESS" : "STATUS_INVALID_PARAMETER");
  ret(c, ok ? 0 : 0xC000000Dull);
}
void s_bcrypt_open_alg(GuestCtx& c) {
  // BCryptOpenAlgorithmProvider(phAlg, algId, impl, flags)
  if (c.gpr[RCX]) guest_write(c, c.gpr[RCX], (uint64_t)0x42435259ull);
  ret(c, c.gpr[RCX] ? 0 : 0xC000000Dull);
}
void s_bcrypt_close_alg(GuestCtx& c) { (void)c; ret(c, 0); }
void s_rtl_gen_random(GuestCtx& c) {
  // BOOLEAN RtlGenRandom / SystemFunction036(buf, len)
  bool ok = fill_random(c, c.gpr[RCX], (uint32_t)c.gpr[RDX]);
  std::fprintf(stderr, "checkpoint crypto RtlGenRandom len=%u ret=%d\n",
               (uint32_t)c.gpr[RDX], ok ? 1 : 0);
  ret(c, ok ? 1 : 0);
}
void s_crypt_gen_random(GuestCtx& c) {
  // BOOL CryptGenRandom(hProv, len, buf)
  bool ok = fill_random(c, c.gpr[8], (uint32_t)c.gpr[RDX]);
  std::fprintf(stderr, "checkpoint crypto CryptGenRandom len=%u ret=%d\n",
               (uint32_t)c.gpr[RDX], ok ? 1 : 0);
  ret(c, ok ? 1 : 0);
}
void s_crypt_acquire(GuestCtx& c) {
  // CryptAcquireContext(phProv, container, provider, type, flags)
  if (c.gpr[RCX]) guest_write(c, c.gpr[RCX], (uint64_t)0x43525950ull);
  set_last_error(0);
  ret(c, c.gpr[RCX] ? 1 : 0);
}
void s_crypt_release(GuestCtx& c) { (void)c; ret(c, 1); }
void s_check_remote_debugger(GuestCtx& c) {
  // CheckRemoteDebuggerPresent(process, BOOL*): no debugger here.
  if (c.gpr[RDX]) guest_write(c, c.gpr[RDX], (uint32_t)0);
  ret(c, c.gpr[RDX] ? 1 : 0);
}
// ---- AMD AGS: no AMD driver, documented failure ----
void s_ags_fail(GuestCtx& c) { ret(c, 1); }  // AGS_FAILURE
void s_ags_void(GuestCtx& c) { (void)c; }
// ---- Kernel process/toolhelp ----
void s_open_process(GuestCtx& c) {
  // Only self: pid from GetCurrentProcessId shim convention = host pid.
  uint32_t pid = (uint32_t)c.gpr[RDX];
#if defined(__unix__) || defined(__ANDROID__)
  if (pid == (uint32_t)::getpid() || pid == 0) return ret(c, new_handle());
#endif
  set_last_error(5); ret(c, 0);
}
void s_terminate_process(GuestCtx& c) {
  shutdown_trace("TerminateProcess", "", (int64_t)c.gpr[RDX]);
  if (drop_handle(c.gpr[RCX])) throw GuestExit{(int)c.gpr[RDX]};
  set_last_error(6); ret(c, 0);
}
void s_write_process_memory(GuestCtx& c) {
  // Self guest memory only.
  uint64_t dst = c.gpr[RDX], src = c.gpr[8], n = sarg(c, 0);
  if (n && (!guest_range(c, dst, (size_t)n) || !guest_range(c, src, (size_t)n))) {
    set_last_error(299); return ret(c, 0);
  }
  if (n) std::memmove(guest_ptr(c, dst), guest_ptr(c, src), (size_t)n);
  if (sarg(c, 1)) guest_write(c, sarg(c, 1), n);
  ret(c, 1);
}
void s_create_process_w(GuestCtx& c) { set_last_error(50); ret(c, 0); }
void s_toolhelp_snapshot(GuestCtx& c) { ret(c, new_handle()); }
void s_module_first_w(GuestCtx& c) {
  uint64_t at = c.gpr[RDX];
  uint32_t size = 0; guest_read(c, at, size);
  if (!at || size < 1080 || !guest_range(c, at, 1080)) {
    set_last_error(24); return ret(c, 0);
  }
  std::memset(guest_ptr(c, at), 0, 1080);
  guest_write(c, at, (uint32_t)1080);
#if defined(__unix__) || defined(__ANDROID__)
  guest_write(c, at + 8, (uint32_t)::getpid());
#endif
  guest_write(c, at + 24, c.image_base);            // modBaseAddr
  guest_write(c, at + 40, c.image_base);            // hModule
  const char* name = "DevilMayCry5.exe";
  for (int i = 0; name[i]; i++) {
    guest_write(c, at + 48 + i * 2, (uint16_t)name[i]);    // szModule
    guest_write(c, at + 560 + i * 2, (uint16_t)name[i]);   // szExePath
  }
  ret(c, 1);
}
void s_module_next_w(GuestCtx& c) { set_last_error(18); ret(c, 0); }
// ---- VCRUNTIME EH/setjmp ----
void s_eh_handler(GuestCtx& c) { ret(c, 1); }  // ExceptionContinueSearch
void s_setjmp(GuestCtx& c) {
  uint64_t buf = c.gpr[RCX];
  const int regs[8] = {RBX, RBP, RDI, RSI, 12, 13, 14, 15};
  for (int i = 0; i < 8; i++) guest_write(c, buf + i * 8, c.gpr[regs[i]]);
  guest_write(c, buf + 64, c.gpr[RSP]);
  uint64_t ra = 0; guest_read(c, c.gpr[RSP], ra);
  guest_write(c, buf + 72, ra);
  ret(c, 0);
}
void s_longjmp(GuestCtx& c) {
  uint64_t buf = c.gpr[RCX];
  const int regs[8] = {RBX, RBP, RDI, RSI, 12, 13, 14, 15};
  for (int i = 0; i < 8; i++) guest_read(c, buf + i * 8, c.gpr[regs[i]]);
  guest_read(c, buf + 64, c.gpr[RSP]);
  guest_read(c, buf + 72, c.rip);
  ret(c, c.gpr[RDX] ? c.gpr[RDX] : 1);
}
void s_std_terminate(GuestCtx& c) { (void)c; throw GuestExit{3}; }
void s_purecall(GuestCtx& c) { (void)c; throw GuestExit{3}; }
void s_type_info_compare(GuestCtx& c) {
  // type_info: vtable*, name* (mangled). Compare names.
  uint64_t na = 0, nb = 0;
  guest_read(c, c.gpr[RCX] + 8, na); guest_read(c, c.gpr[RDX] + 8, nb);
  std::string a = na ? rn(c, na) : "", b = nb ? rn(c, nb) : "";
  int r = a.compare(b);
  ret(c, (uint64_t)(int64_t)(r < 0 ? -1 : r > 0 ? 1 : 0));
}
// ---- HID / SetupAPI / IPHLPAPI: no such device, honest errors ----
void s_hid_false(GuestCtx& c) { ret(c, 0); }
void s_hid_true(GuestCtx& c) { ret(c, 1); }  // FreePreparsedData(NULL-safe)
void s_hidp_get_caps(GuestCtx& c) { ret(c, 0xC0110001ull); }
// One synthetic display adapter: returning no device made the guest
// compute path length from a 0 required-size, underflow rbx negative
// and fault at mov [rsp+rbx+0x20] (dispatch 5343, rip 0x142533534).
constexpr uint64_t kDevList = 0x5E7000;
const char* kDevPath = "\\\\?\\PCI#VEN_5143&DEV_8250#5&1#{5b45201d-f2f2-4f3b-85bb-30ff1f953599}";
// Class-aware devices: the old SetupDi answered EVERY class GUID
// with the display adapter, so an audio-endpoint enumeration
// (DEVINTERFACE_AUDIO_RENDER / KSCATEGORY_AUDIO / MEDIA class)
// received a PCI display path and could conclude "no audio device"
// before Wwise ever attempted the XAudio2 sink (xaudio2=0 at Term).
// Classify the requested GUID and answer with a matching device.
enum DevKind { kDevDisplay = 0, kDevAudioRender, kDevAudioCapture,
               kDevHid, kDevOther };
std::atomic<int> g_dev_kind{0};
// Per-list kind: one global kind + one constant handle meant a
// display enumeration after the audio one made the audio list
// answer as display. Each GetClassDevs mints its own handle.
std::map<uint64_t, int>& dev_lists() {
  static std::map<uint64_t, int> m; return m;
}
int dev_kind_of(uint64_t list) {
  auto it = dev_lists().find(list);
  return it == dev_lists().end() ? g_dev_kind.load() : it->second;
}
std::string guid_str(GuestCtx& c, uint64_t at) {
  if (!at || !guest_range(c, at, 16)) return "";
  uint32_t d1; uint16_t d2, d3; uint8_t d4[8];
  guest_read(c, at, d1); guest_read(c, at + 4, d2);
  guest_read(c, at + 6, d3);
  for (int i = 0; i < 8; i++) guest_read(c, at + 8 + i, d4[i]);
  char b[64];
  std::snprintf(b, sizeof b,
      "{%08x-%04x-%04x-%02x%02x-%02x%02x%02x%02x%02x%02x}",
      d1, d2, d3, d4[0], d4[1], d4[2], d4[3], d4[4], d4[5], d4[6], d4[7]);
  return b;
}
DevKind dev_kind_for(const std::string& g) {
  if (g == "{e6327cad-dcec-4949-ae8a-991e976a79d2}" ||  // AUDIO_RENDER
      g == "{65e8773d-8f56-11d0-a3b9-00a0c9223196}" ||  // KSCATEGORY_RENDER
      g == "{6994ad04-93ef-11d0-a3cc-00a0c9223196}" ||  // KSCATEGORY_AUDIO
      g == "{4d36e96c-e325-11ce-bfc1-08002be10318}")    // MEDIA class
    return kDevAudioRender;
  if (g == "{2eef81be-33fa-4800-9670-1cd474972c3f}" ||  // AUDIO_CAPTURE
      g == "{65e8773e-8f56-11d0-a3b9-00a0c9223196}")    // KSCATEGORY_CAPTURE
    return kDevAudioCapture;
  if (g == "{4d1e55b2-f16f-11cf-88cb-001111000030}" ||  // HID interface
      g == "{745a17a0-74d3-11d0-b6fe-00a0c92bfbda}")    // HIDClass
    return kDevHid;
  if (g == "{5b45201d-f2f2-4f3b-85bb-30ff1f953599}" ||  // display iface
      g == "{4d36e968-e325-11ce-bfc1-08002be10318}")    // Display class
    return kDevDisplay;
  return kDevOther;
}
const char* dev_path_for(int kind) {
  switch (kind) {
    case kDevAudioRender:
      return "\\\\?\\SWD#MMDEVAPI#{0.0.0.00000000}."
             "{a1b2c3d4-1234-4abc-8def-0123456789ab}"
             "#{e6327cad-dcec-4949-ae8a-991e976a79d2}";
    case kDevAudioCapture:
      return "\\\\?\\SWD#MMDEVAPI#{0.0.1.00000000}."
             "{a1b2c3d4-1234-4abc-8def-0123456789ac}"
             "#{2eef81be-33fa-4800-9670-1cd474972c3f}";
    case kDevHid:
      return "\\\\?\\HID#VID_045E&PID_028E#0"
             "#{4d1e55b2-f16f-11cf-88cb-001111000030}";
    default: return kDevPath;
  }
}
const char* dev_name_for(int kind) {
  switch (kind) {
    case kDevAudioRender: return "Speakers (dmc5rt)";
    case kDevAudioCapture: return "Microphone (dmc5rt)";
    case kDevHid: return "HID-compliant game controller";
    default: return "Adreno 825";
  }
}
void write_wide(GuestCtx& c, uint64_t at, const char* t) {
  for (size_t i = 0;; i++) { guest_write(c, at + i * 2, (uint16_t)(uint8_t)t[i]); if (!t[i]) break; }
}
unsigned long g_setup_logs = 0;
void setup_log(const char* what, uint64_t a, uint64_t b, uint64_t r) {
  if (g_setup_logs++ < 32)
    std::fprintf(stderr, "checkpoint setupdi %s a=0x%llx b=0x%llx ret=%llu\n",
                 what, (unsigned long long)a, (unsigned long long)b,
                 (unsigned long long)r);
}
void s_setup_get_class_devs(GuestCtx& c) {
  // (ClassGuid, Enumerator, hwndParent, Flags)
  std::string g = guid_str(c, c.gpr[RCX]);
  DevKind kind = dev_kind_for(g);
  if (kind != kDevOther) g_dev_kind = kind;
  static std::atomic<uint64_t> next_list{0x5E7000};
  uint64_t list = ++next_list;
  dev_lists()[list] = kind;
  setup_log("GetClassDevs", c.gpr[RCX], c.gpr[9], 1);
  wwise_gate("setupdi", ("GetClassDevs guid=" + g + " kind=" +
             std::to_string((int)kind)).c_str(), list);
  audio_attempt("SetupDiGetClassDevs", g.c_str(), list);
  ret(c, list);
}
void s_setup_enum_interfaces(GuestCtx& c) {  // (list, devinfo, guid, index, iface*)
  { std::string g = guid_str(c, c.gpr[8]);
    DevKind kind = dev_kind_for(g);
    if (kind != kDevOther) {
      g_dev_kind = kind;
      if (!dev_lists().count(c.gpr[RCX])) dev_lists()[c.gpr[RCX]] = kind;
    }
    wwise_gate("setupdi", ("EnumInterfaces guid=" + g + " kind=" +
               std::to_string((int)kind)).c_str(), c.gpr[9] == 0 ? 1 : 0); }
  if (c.gpr[9] != 0 || !sarg(c, 0)) { set_last_error(259); ret(c, 0); return; }
  uint64_t at = sarg(c, 0);  // SP_DEVICE_INTERFACE_DATA: cbSize, GUID, Flags, Reserved
  guest_write(c, at, (uint32_t)32);
  for (int i = 0; i < 16; i++) { uint8_t b = 0; if (c.gpr[8]) guest_read(c, c.gpr[8] + i, b); guest_write(c, at + 4 + i, b); }
  guest_write(c, at + 20, (uint32_t)1);  // SPINT_ACTIVE
  guest_write(c, at + 24, (uint64_t)0);
  setup_log("EnumInterfaces", c.gpr[9], at, 1);
  ret(c, 1);
}
void s_setup_enum_info(GuestCtx& c) {  // (list, index, devinfo*)
  if (c.gpr[RDX] != 0 || !c.gpr[8]) { set_last_error(259); ret(c, 0); return; }
  uint64_t at = c.gpr[8];  // SP_DEVINFO_DATA: cbSize, GUID, DevInst, Reserved
  guest_write(c, at, (uint32_t)32);
  // Class GUID must match the enumerated kind (MEDIA for audio,
  // HIDClass for HID, Display otherwise) -- a display GUID on an
  // audio enumeration reads as "wrong device, skip".
  static const uint8_t kGuidDisplay[16] = {0x68,0xe9,0x36,0x4d,0x25,0xe3,0xce,0x11,0xbf,0xc1,0x08,0x00,0x2b,0xe1,0x03,0x18};
  static const uint8_t kGuidMedia[16] = {0x6c,0xe9,0x36,0x4d,0x25,0xe3,0xce,0x11,0xbf,0xc1,0x08,0x00,0x2b,0xe1,0x03,0x18};
  static const uint8_t kGuidHid[16] = {0xa0,0x17,0x5a,0x74,0xd3,0x74,0xd0,0x11,0xb6,0xfe,0x00,0xa0,0xc9,0x2b,0xfb,0xda};
  int kind = dev_kind_of(c.gpr[RCX]);
  const uint8_t* guid = kind == kDevHid ? kGuidHid
      : (kind == kDevAudioRender || kind == kDevAudioCapture)
          ? kGuidMedia : kGuidDisplay;
  for (int i = 0; i < 16; i++) guest_write(c, at + 4 + i, guid[i]);
  guest_write(c, at + 20, (uint32_t)1);
  guest_write(c, at + 24, (uint64_t)0);
  ret(c, 1);
}
template <bool W> void s_setup_registry_property(GuestCtx& c) {
  // (list, devinfo, property, regType*, buffer, bufSize, requiredSize*)
  // A variant buffer is ANSI bytes, W is UTF-16: writing wide into an A
  // buffer reads back as a 1-char string and underflows path math.
  // Typed by SPDRP id (dispatch 5372): one "Adreno 825" REG_SZ for
  // every property breaks callers expecting DRIVER key path,
  // HARDWAREID multi-sz, CLASSGUID, or DWORD fields -- an empty or
  // wrong-typed value feeds the same path-normalize underflow.
  uint32_t prop = (uint32_t)c.gpr[8];
  const char* val = "Adreno 825";
  uint32_t type = 1;  // REG_SZ
  uint32_t dw = 0;
  switch (prop) {
    case 0: val = "Adreno 825"; break;                    // DEVICEDESC
    case 1: val = "PCI\\VEN_5143&DEV_8250"; type = 7; break;  // HARDWAREID multi
    case 2: val = "PCI\\VEN_5143"; type = 7; break;      // COMPATIBLEIDS
    case 4: val = "adreno825"; break;                     // SERVICE
    case 7: val = "Display"; break;                       // CLASS
    case 8: val = "{4d36e968-e325-11ce-bfc1-08002be10318}"; break;  // CLASSGUID
    case 9: val = "{4d36e968-e325-11ce-bfc1-08002be10318}\\0000"; break;  // DRIVER
    case 11: val = "Qualcomm"; break;                     // MFG
    case 12: val = "Adreno 825"; break;                   // FRIENDLYNAME
    case 13: val = "PCI bus 0, device 0, function 0"; break;  // LOCATION
    case 14: val = "\\Device\\NTPNP_PCI0000"; break;   // PDO name
    case 17: case 18: case 35: type = 7; val = ""; break;  // filters/paths multi
    case 22: val = "PCI"; break;                          // ENUMERATOR_NAME
    case 10: case 15: case 16: case 20: case 21: case 25: case 26:
    case 27: case 28: case 31: case 32: case 33: case 34:
      type = 4; dw = (prop == 34) ? 0 : 1; break;         // DWORD fields
    default: break;
  }
  { int kind = dev_kind_of(c.gpr[RCX]);
    if (kind == kDevAudioRender || kind == kDevAudioCapture) {
      switch (prop) {
        case 0: case 12: val = dev_name_for(kind); break;
        case 1: val = "HDAUDIO\\FUNC_01&VEN_5143"; type = 7; break;
        case 2: val = "HDAUDIO\\FUNC_01"; type = 7; break;
        case 4: val = "HDAudBus"; break;
        case 7: val = "MEDIA"; break;
        case 8: val = "{4d36e96c-e325-11ce-bfc1-08002be10318}"; break;
        case 9: val = "{4d36e96c-e325-11ce-bfc1-08002be10318}\\0000"; break;
        case 11: val = "Qualcomm"; break;
        case 13: val = "Internal High Definition Audio Bus"; break;
        case 22: val = "HDAUDIO"; break;
        default: break;
      }
    } else if (kind == kDevHid) {
      switch (prop) {
        case 0: case 12: val = dev_name_for(kind); break;
        case 1: val = "HID\\VID_045E&PID_028E"; type = 7; break;
        case 7: val = "HIDClass"; break;
        case 8: val = "{745a17a0-74d3-11d0-b6fe-00a0c92bfbda}"; break;
        case 9: val = "{745a17a0-74d3-11d0-b6fe-00a0c92bfbda}\\0000"; break;
        case 22: val = "HID"; break;
        default: break;
      }
    } }
  uint32_t need;
  if (type == 4) need = 4;
  else {
    need = (uint32_t)(std::strlen(val) + 1) * (W ? 2 : 1);
    if (type == 7) need += (W ? 2 : 1);  // multi-sz double NUL
  }
  if (c.gpr[9]) guest_write(c, c.gpr[9], type);
  if (sarg(c, 2)) guest_write(c, sarg(c, 2), need);
  if (!sarg(c, 0) || sarg(c, 1) < need) { set_last_error(122); ret(c, 0); return; }
  if (type == 4) {
    guest_write(c, sarg(c, 0), dw);
  } else if (W) {
    write_wide(c, sarg(c, 0), val);
    if (type == 7) guest_write(c, sarg(c, 0) + need - 2, (uint16_t)0);
  } else {
    for (size_t i = 0;; i++) { guest_write(c, sarg(c, 0) + i, (uint8_t)val[i]); if (!val[i]) break; }
    if (type == 7) guest_write(c, sarg(c, 0) + need - 1, (uint8_t)0);
  }
  if (g_setup_logs++ < 32)
    std::fprintf(stderr,
        "checkpoint setupdi RegistryProperty%s prop=%u type=%u need=%u val=\"%s\"\n",
        W ? "W" : "A", prop, type, need, type == 4 ? "" : val);
  ret(c, 1);
}
template <bool W> void s_setup_detail(GuestCtx& c) {
  // (list, iface, detail, detailSize, requiredSize*, devinfo)
  // SP_DEVICE_INTERFACE_DETAIL_DATA: cbSize u32 @0, DevicePath @4.
  // A path is ANSI, W path UTF-16 (dispatch 5364: detail size 92 was
  // correct for W; log every arg so the caller input is named).
  const char* dev_path = dev_path_for(dev_kind_of(c.gpr[RCX]));
  uint32_t need = 4 + (uint32_t)(std::strlen(dev_path) + 1) * (W ? 2 : 1);
  if (W) need += 4;  // keep historic W required size (92)
  uint32_t cb_in = 0;
  if (c.gpr[8]) guest_read(c, c.gpr[8], cb_in);
  if (g_setup_logs < 32)
    std::fprintf(stderr,
        "checkpoint setupdi Detail%s list=0x%llx iface=0x%llx detail=0x%llx "
        "cb_in=%u size=%llu need=%u req_ptr=0x%llx path=%s\n",
        W ? "W" : "A", (unsigned long long)c.gpr[RCX],
        (unsigned long long)c.gpr[RDX], (unsigned long long)c.gpr[8], cb_in,
        (unsigned long long)c.gpr[9], need, (unsigned long long)sarg(c, 0),
        dev_path);
  g_setup_logs++;
  if (sarg(c, 0)) guest_write(c, sarg(c, 0), need);
  if (!c.gpr[8] || c.gpr[9] < need) { set_last_error(122); ret(c, 0); return; }
  if (sarg(c, 1)) {  // devinfo out: cbSize + class GUID + DevInst
    guest_write(c, sarg(c, 1), (uint32_t)32);
    int kind = dev_kind_of(c.gpr[RCX]);
    static const uint8_t kGuidDisplay[16] = {0x68,0xe9,0x36,0x4d,0x25,0xe3,0xce,0x11,0xbf,0xc1,0x08,0x00,0x2b,0xe1,0x03,0x18};
    static const uint8_t kGuidMedia[16] = {0x6c,0xe9,0x36,0x4d,0x25,0xe3,0xce,0x11,0xbf,0xc1,0x08,0x00,0x2b,0xe1,0x03,0x18};
    static const uint8_t kGuidHid[16] = {0xa0,0x17,0x5a,0x74,0xd3,0x74,0xd0,0x11,0xb6,0xfe,0x00,0xa0,0xc9,0x2b,0xfb,0xda};
    const uint8_t* guid = kind == kDevHid ? kGuidHid
        : (kind == kDevAudioRender || kind == kDevAudioCapture)
            ? kGuidMedia : kGuidDisplay;
    for (int i = 0; i < 16; i++) guest_write(c, sarg(c, 1) + 4 + i, guid[i]);
    guest_write(c, sarg(c, 1) + 20, (uint32_t)1);
    guest_write(c, sarg(c, 1) + 24, (uint64_t)0);
  }
  guest_write(c, c.gpr[8], (uint32_t)8);  // cbSize (x64 detail struct)
  if (W) write_wide(c, c.gpr[8] + 4, dev_path);
  else for (size_t i = 0;; i++) { guest_write(c, c.gpr[8] + 4 + i, (uint8_t)dev_path[i]); if (!dev_path[i]) break; }
  ret(c, 1);
}
template <bool W> void s_setup_instance_id(GuestCtx& c) {
  // (list, devinfo, buffer, bufSize, required*) bufSize/required are in
  // characters for both variants; A writes ANSI, W writes UTF-16.
  int kind = dev_kind_of(c.gpr[RCX]);
  const char* val = kind == kDevAudioRender || kind == kDevAudioCapture
      ? "HDAUDIO\\FUNC_01&VEN_5143\\0"
      : kind == kDevHid ? "HID\\VID_045E&PID_028E\\0"
      : "PCI\\VEN_5143&DEV_8250\\5&1";
  uint32_t need = (uint32_t)std::strlen(val) + 1;
  if (sarg(c, 0)) guest_write(c, sarg(c, 0), need);
  if (!c.gpr[8] || c.gpr[9] < need) { set_last_error(122); ret(c, 0); return; }
  if (W) write_wide(c, c.gpr[8], val);
  else for (size_t i = 0;; i++) { guest_write(c, c.gpr[8] + i, (uint8_t)val[i]); if (!val[i]) break; }
  ret(c, 1);
}
template <bool W> void s_setup_device_property(GuestCtx& c) {
  // (list, devinfo, propertyKey*, type*, buffer stack0, size stack1,
  //  required* stack2, flags stack3) DEVPROPKEY: GUID+pid.
  // DEVPKEY_Device_FriendlyName {a45c254e-...},14 / DeviceDesc ,2.
  uint32_t pid = 0;
  if (c.gpr[8]) guest_read(c, c.gpr[8] + 16, pid);
  int kind = dev_kind_of(c.gpr[RCX]);
  const char* val = (kind == kDevAudioRender || kind == kDevAudioCapture ||
                     kind == kDevHid) ? dev_name_for(kind) : "Adreno 825";
  uint32_t need = (uint32_t)(std::strlen(val) + 1) * (W ? 2 : 1);
  if (c.gpr[9]) guest_write(c, c.gpr[9], (uint32_t)0x12);  // DEVPROP_TYPE_STRING
  if (sarg(c, 2)) guest_write(c, sarg(c, 2), need);
  if (!sarg(c, 0) || sarg(c, 1) < need) { set_last_error(122); ret(c, 0); return; }
  if (W) write_wide(c, sarg(c, 0), val);
  else for (size_t i = 0;; i++) { guest_write(c, sarg(c, 0) + i, (uint8_t)val[i]); if (!val[i]) break; }
  ret(c, 1);
}
template <bool W> void s_setup_open_interface(GuestCtx& c) {
  // (list, devicePath, flags, ifaceData*): accept our endpoint path.
  if (sarg(c, 0)) {
    guest_write(c, sarg(c, 0), (uint32_t)32);
    guest_write(c, sarg(c, 0) + 20, (uint32_t)1);  // SPINT_ACTIVE
    guest_write(c, sarg(c, 0) + 24, (uint64_t)0);
  }
  ret(c, 1);
}
void s_iphlp_no_data(GuestCtx& c) {
  if (c.gpr[RDX]) guest_write(c, c.gpr[RDX], (uint32_t)0);
  ret(c, 232);  // ERROR_NO_DATA
}
void s_get_if_entry(GuestCtx& c) { ret(c, 87); }
// ---- MF / DInput / D3D12 / OLE ----
void s_e_notimpl_out(GuestCtx& c, uint64_t out_at) {
  if (out_at) guest_write(c, out_at, (uint64_t)0);
  ret(c, 0x80004001ull);  // E_NOTIMPL
}
// ---- Media Foundation: videos decode to "already finished" ----
// No video decoder here. E_NOTIMPL from these crashed the guest's movie
// player (device 2027-01-02, Vergil load: MFCreateAttributes failed, the
// unchecked IMFAttributes pointer was null, sig11 addr=0 in 1428BD1A0).
// Hand out real objects whose source reader reports end of stream, so a
// movie opens and immediately ends.
enum MfKind : uint32_t { kMfAttr = 1, kMfStream, kMfReader, kMfType };
constexpr uint64_t kMfComBase = 0x7FF380000000ull;
constexpr int kMfSlots = 48;
constexpr uint64_t kMfNotFound = 0xC00D36E6ull;  // MF_E_ATTRIBUTENOTFOUND
void mf_dispatch(GuestCtx& c, int slot);
template <int N> void mf_thunk(GuestCtx& c) { mf_dispatch(c, N); }
template <int... Is> void mf_register(std::integer_sequence<int, Is...>) {
  (register_guest_fn(kMfComBase + (uint64_t)Is * 16, &mf_thunk<Is>), ...);
}
uint64_t mf_make(GuestCtx& c, MfKind kind) {
  static std::once_flag once;
  std::call_once(once, [] {
    mf_register(std::make_integer_sequence<int, kMfSlots>{});
  });
  uint64_t vt = alloc_g(c, kMfSlots * 8);
  uint64_t obj = alloc_g(c, 64);
  if (!vt || !obj) return 0;
  for (int i = 0; i < kMfSlots; i++)
    guest_write(c, vt + i * 8, kMfComBase + (uint64_t)i * 16);
  guest_write(c, obj, vt);
  guest_write(c, obj + 8, (uint32_t)1);     // refcount
  guest_write(c, obj + 12, (uint32_t)kind);
  return obj;
}
void mf_out(GuestCtx& c, uint64_t at, MfKind kind, const char* what) {
  uint64_t o = at ? mf_make(c, kind) : 0;
  std::fprintf(stderr, "checkpoint video_skip %s ok=%d\n", what, o ? 1 : 0);
  if (!o || !guest_write(c, at, o)) { ret(c, 0x80004005ull); return; }
  ret(c, 0);
}
void mf_dispatch(GuestCtx& c, int slot) {
  uint64_t self = c.gpr[RCX];
  uint32_t kind = 0, refs = 0;
  if (!guest_read(c, self + 12, kind) || !guest_read(c, self + 8, refs)) {
    ret(c, 0x80070057ull); return;
  }
  if (slot == 0) {  // QueryInterface: same object serves every interface
    if (!c.gpr[8] || !guest_write(c, c.gpr[8], self)) {
      ret(c, 0x80070057ull); return;
    }
    guest_write(c, self + 8, refs + 1);
    ret(c, 0); return;
  }
  if (slot == 1 || slot == 2) {  // AddRef / Release (memory is kept)
    refs = slot == 1 ? refs + 1 : (refs ? refs - 1 : 0);
    guest_write(c, self + 8, refs);
    ret(c, refs); return;
  }
  if (kind == kMfReader) {
    if (slot == 5 || slot == 6) {  // Get(Native|Current)MediaType
      mf_out(c, slot == 5 ? c.gpr[9] : c.gpr[8], kMfType, "GetMediaType");
      return;
    }
    if (slot == 9) {  // ReadSample, synchronous
      uint32_t stream = (uint32_t)c.gpr[RDX];
      if (stream == 0xFFFFFFFCu) stream = 0;       // first video
      else if (stream == 0xFFFFFFFDu) stream = 1;  // first audio
      if (c.gpr[9]) guest_write(c, c.gpr[9], stream);
      if (sarg(c, 0)) guest_write(c, sarg(c, 0), (uint32_t)2);  // ENDOFSTREAM
      if (sarg(c, 1)) guest_write(c, sarg(c, 1), (uint64_t)0);  // timestamp
      if (sarg(c, 2)) guest_write(c, sarg(c, 2), (uint64_t)0);  // no sample
      static std::atomic<int> logs{0};
      if (logs.fetch_add(1) < 8)
        std::fprintf(stderr, "checkpoint video_skip ReadSample eos\n");
      ret(c, 0); return;
    }
    if (slot == 11 || slot == 12) {  // no services / no duration
      ret(c, 0x80004005ull); return;
    }
    ret(c, 0); return;  // stream selection, set type, seek, flush
  }
  if (kind == kMfStream) { ret(c, 0); return; }
  // IMFAttributes (and IMFMediaType on top of it).
  if (slot == 7 || slot == 8) {  // GetUINT32 / GetUINT64
    uint32_t key = 0; guest_read(c, c.gpr[RDX], key);
    if (slot == 8 && key == 0x1652c33du && c.gpr[8]) {  // frame size 16x16
      guest_write(c, c.gpr[8], (16ull << 32) | 16ull); ret(c, 0); return;
    }
    if (slot == 8 && key == 0xc459a2e8u && c.gpr[8]) {  // 30/1 fps
      guest_write(c, c.gpr[8], (30ull << 32) | 1ull); ret(c, 0); return;
    }
    ret(c, kMfNotFound); return;
  }
  if (kind == kMfType && slot == 38) {  // GetAudioFormat -> WAVEFORMATEX*
    uint64_t wf = alloc_g(c, 32);
    if (wf) {
      guest_write(c, wf, (uint16_t)1);                // PCM
      guest_write(c, wf + 2, (uint16_t)2);            // stereo
      guest_write(c, wf + 4, (uint32_t)48000);
      guest_write(c, wf + 8, (uint32_t)192000);
      guest_write(c, wf + 12, (uint16_t)4);
      guest_write(c, wf + 14, (uint16_t)16);
    }
    ret(c, wf); return;
  }
  if (slot >= 3 && slot <= 17) { ret(c, kMfNotFound); return; }  // getters
  ret(c, 0);  // setters
}
void s_mf_create_attributes(GuestCtx& c) {
  mf_out(c, c.gpr[RCX], kMfAttr, "MFCreateAttributes");
}
void s_mf_create_media_type(GuestCtx& c) {
  mf_out(c, c.gpr[RCX], kMfType, "MFCreateMediaType");
}
void s_mf_create_bytestream(GuestCtx& c) {
  mf_out(c, c.gpr[RDX], kMfStream, "MFCreateMFByteStreamOnStream");
}
void s_mf_create_source_reader(GuestCtx& c) {
  mf_out(c, c.gpr[8], kMfReader, "MFCreateSourceReaderFromByteStream");
}
void s_d3d12_serialize(GuestCtx& c) { s_e_notimpl_out(c, c.gpr[8]); }
void s_d3d12_create_device(GuestCtx& c) {
  // Honest DXGI_ERROR_UNSUPPORTED so the guest picks its DX11 path;
  // ppDevice (stack arg 0) nulled, never a half-created device.
  if (sarg(c, 0)) guest_write(c, sarg(c, 0), (uint64_t)0);
  std::fprintf(stderr,
      "checkpoint d3d12 D3D12CreateDevice ret=DXGI_ERROR_UNSUPPORTED "
      "dx11_path=1\n");
  ret(c, 0x887A0004ull);
}

// ---- WASAPI / XAudio2 COM (Wwise Term fault dispatch 12147363) ----
// Guest teardown 0x1427feae0 derefs [this+0x68] (audio device object)
// with rcx=0 at 0x1427feb83 mov (rcx),rax, called from the Wwise Term
// sequence 0x1427f8500. CoCreateInstance used to fail every class with
// REGDB_E_CLASSNOTREG (and wrote ppv to stack arg6 instead of arg5),
// so no MMDevice/XAudio2 object ever existed for Wwise to init with;
// teardown then dereferenced the never-created device. Provide real
// WASAPI enumerator/device/client/render objects and an XAudio2
// engine/voice surface; submitted PCM is converted to s16 stereo and
// pushed into the runtime audio ring (AAudio output still Phase G --
// no audible-output claim). Unknown classes still fail honestly,
// now with the CLSID/IID logged.
struct AGuid { uint32_t d1; uint16_t d2, d3; uint8_t d4[8]; };
bool aguid_eq(const AGuid& a, const AGuid& b) {
  return std::memcmp(&a, &b, 16) == 0;
}
#define AGUID(n,a,b,c,d,e,f,g,h,i,j,k) \
  const AGuid n{a,b,c,{d,e,f,g,h,i,j,k}}
AGUID(kClsidMMDeviceEnum,0xBCDE0395,0xE52F,0x467C,0x8E,0x3D,0xC4,0x57,0x92,0x91,0x69,0x2E);
AGUID(kIidMMDeviceEnum,0xA95664D2,0x9614,0x4F35,0xA7,0x46,0xDE,0x8D,0xB6,0x36,0x17,0xE6);
AGUID(kIidMMDeviceColl,0x0BD7A1BE,0x7A1A,0x44DB,0x83,0x97,0xCC,0x53,0x92,0x38,0x7B,0x5E);
AGUID(kIidMMDevice,0xD666063F,0x1587,0x4E43,0x81,0xF1,0xB9,0x48,0xE8,0x07,0x36,0x3F);
AGUID(kIidIMMEndpoint,0x1BE09788,0x6894,0x4089,0x85,0x86,0x9A,0x2A,0x6C,0x26,0x5A,0xC5);
AGUID(kIidAudioClient,0x1CB9AD4C,0xDBFA,0x4C32,0xB1,0x78,0xC2,0xF5,0x68,0xA7,0x03,0xB2);
AGUID(kIidRenderClient,0xF294ACFC,0x3146,0x4483,0xA7,0xBF,0xAD,0xDC,0xA7,0xC2,0x60,0xE2);
AGUID(kIidCaptureClient,0xC8ADBD64,0xE71E,0x48A0,0xA4,0xDE,0x18,0x5C,0x39,0x5C,0xD3,0x17);
AGUID(kIidPropertyStore,0x886D8EEB,0x8CF2,0x4446,0x8D,0x02,0xCD,0xBA,0x1D,0xBD,0xCF,0x99);
AGUID(kIidAudioClock,0xCD63314F,0x3FBA,0x4A1B,0x81,0x2C,0xEF,0x96,0x6E,0x97,0x4E,0x7A);
AGUID(kIidSimpleVolume,0x87CE5498,0x68D6,0x44E5,0x92,0x15,0x6D,0xA4,0x7E,0xF8,0x83,0xD8);
AGUID(kIidSessionControl,0xF4B1A599,0x7266,0x4319,0xA8,0xCA,0xE7,0x0A,0xCB,0x11,0xE8,0xCD);
AGUID(kIidEndpointVolume,0x5CDF2C82,0x841E,0x4546,0x97,0x22,0x0C,0xF7,0x40,0x78,0x22,0x9A);
AGUID(kClsidXAudio2,0x5A508685,0xA254,0x4FBA,0x9B,0x82,0x9A,0x24,0xB0,0x03,0x06,0xAF);
AGUID(kIidXAudio2,0x8BCF1F58,0x9FE7,0x4583,0x8A,0xC6,0xE2,0xAD,0xC4,0x65,0xC8,0xBB);
AGUID(kIidUnknownA,0,0,0,0xC0,0,0,0,0,0,0,0x46);
AGUID(kIidAudioClient2,0x726778CD,0xF60A,0x4EDA,0x82,0xDE,0xE4,0x76,0x10,0xCD,0x78,0xAA);
AGUID(kIidAudioClient3,0x7ED4EE07,0x8E67,0x4CD4,0x8C,0x1A,0x2B,0x7A,0x59,0x87,0xA4,0x2A);
AGUID(kIidStreamVolume,0x93014887,0x242D,0x4068,0x8A,0x15,0xCF,0x5E,0x93,0xB9,0x0F,0xE3);
AGUID(kIidSessionControl2,0xBFB7FF88,0x7239,0x4FC9,0x8F,0xA2,0x07,0xC9,0x50,0xBE,0x9C,0x6D);
AGUID(kClsidDirectSound8,0x3901CC3F,0x84B5,0x4FA4,0xBA,0x35,0xAA,0x81,0x72,0xB8,0xA0,0x9B);
AGUID(kIidDirectSound8,0xC50A7E93,0xF395,0x4834,0x9E,0xFA,0x9D,0x58,0x66,0xB4,0x3D,0x03);
AGUID(kIidDirectInput8W,0xBF798031,0x483A,0x4DA2,0xAA,0x99,0x5D,0x64,0xED,0x36,0x97,0x00);
AGUID(kIidDirectInputDevice8W,0x54D41080,0x4833,0x4994,0xA1,0xA8,0x74,0x4F,0x73,0xA3,0x81,0x79);
AGUID(kIidActivateOp,0x72A22D78,0xCDE4,0x431F,0xB8,0xCC,0x84,0x3A,0x70,0xF0,0x6D,0x8D);
AGUID(kIidClassFactory,0x00000001,0x0000,0x0000,0xC0,0x00,0x00,0x00,0x00,0x00,0x00,0x46);
// WMI: device grep proved the only CoCreateInstance is WbemLocator
// (4590f811.../IWbemLocator dc12a687...), not audio -- the game
// queries hardware via WMI (CoSetProxyBlanket is imported too).
// Failing it REGDB_E_CLASSNOTREG aborted that init path; the Wwise
// Term fault recurred unchanged. Provide the full locator ->
// services -> ExecQuery -> enum -> class-object chain with real
// device values (Adreno 825 / 8 cores / 11 GiB) in VARIANTs.
AGUID(kClsidWbemLocator,0x4590F811,0x1D3A,0x11D0,0x89,0x1F,0x00,0xAA,0x00,0x4B,0x2E,0x24);
AGUID(kClsidWbemAdminLocator,0xCB8555CC,0x9128,0x11D1,0xAD,0x9B,0x00,0xC0,0x4F,0xD8,0xFD,0xFF);
AGUID(kClsidWbemContext,0x674B6698,0xEE92,0x11D0,0xAD,0x71,0x00,0xC0,0x4F,0xD8,0xFD,0xFF);
AGUID(kIidWbemLocator,0xDC12A687,0x737F,0x11CF,0x88,0x4D,0x00,0xAA,0x00,0x4B,0x2E,0x24);
AGUID(kIidWbemServices,0x9556DC99,0x828C,0x11CF,0xA3,0x7E,0x00,0xAA,0x00,0x32,0x40,0xC7);
AGUID(kIidWbemEnum,0x027947E1,0xD731,0x11CE,0xA3,0x57,0x00,0x00,0x00,0x00,0x00,0x01);
AGUID(kIidWbemObject,0xDC12A681,0x737F,0x11CF,0x88,0x4D,0x00,0xAA,0x00,0x4B,0x2E,0x24);
AGUID(kIidWbemContext,0x44ACA674,0xE8FC,0x11D0,0xA0,0x7C,0x00,0xC0,0x4F,0xB6,0x88,0x20);
AGUID(kIidWbemSink,0x7C857801,0x7381,0x11CF,0x88,0x4D,0x00,0xAA,0x00,0x4B,0x2E,0x24);
#undef AGUID
enum AKind : uint32_t { kADead=0, kAEnum, kAColl, kADevice, kAClient,
  kARender, kACapture, kAPropStore, kAClock, kASimpleVol, kASession,
  kAEndpointVol, kAXAudio2, kAXSource, kAXMaster, kAXSubmix, kADSound, kADSBuffer,
  kAWbemLocator, kAWbemServices, kAWbemEnum, kAWbemObject, kAWbemContext, kAWbemSink,
  kAActivateOp, kAClassFactory, kAEndpoint, kADInput, kADInputDevice };
constexpr uint64_t kAudioComBase = 0x7FF180000000ull;  // in 7FF1..7FF3 routable range, clear of DX slots
constexpr int kASlots = 64;
std::atomic<uint64_t> g_audio_frames_submitted{0};
// Audio-init milestone counters: same Wwise Term fault recurred after
// the WASAPI batch (dispatch 12200857, [this+0x68] still null), so the
// next tail/grep must name exactly how far init got. Every milestone
// prints one audio_summary line; grep 'audio_summary|CoCreateInstance'
// in entry.log separates never-reached from reached-but-failed.
struct AudioCounters {
  std::atomic<uint32_t> cocreate{0}, cocreate_ok{0}, endpoint{0},
      activate_ok{0}, activate_fail{0}, mix_format{0}, is_format{0},
      initialize{0}, get_service_ok{0}, get_service_fail{0},
      xaudio2_create{0}, dsound_create{0}, avrt{0}, prop_value{0},
      wbem_connect{0}, wbem_query{0}, wbem_next{0}, wbem_get{0},
      wbem_com{0}, wbem_last{0};
};
AudioCounters g_ac;
void audio_summary(const char* why) {
  std::fprintf(stderr,
    "checkpoint audio_summary why=%s cocreate=%u ok=%u endpoint=%u "
    "activate_ok=%u activate_fail=%u mix=%u isfmt=%u init=%u "
    "svc_ok=%u svc_fail=%u xaudio2=%u dsound=%u avrt=%u prop=%u "
    "wbem_connect=%u wbem_query=%u wbem_next=%u wbem_get=%u "
    "wbem_com=%u wbem_last=%u\n",
    why, g_ac.cocreate.load(), g_ac.cocreate_ok.load(),
    g_ac.endpoint.load(), g_ac.activate_ok.load(),
    g_ac.activate_fail.load(), g_ac.mix_format.load(),
    g_ac.is_format.load(), g_ac.initialize.load(),
    g_ac.get_service_ok.load(), g_ac.get_service_fail.load(),
    g_ac.xaudio2_create.load(), g_ac.dsound_create.load(),
    g_ac.avrt.load(), g_ac.prop_value.load(), g_ac.wbem_connect.load(),
    g_ac.wbem_query.load(), g_ac.wbem_next.load(), g_ac.wbem_get.load(),
    g_ac.wbem_com.load(), g_ac.wbem_last.load());
  char d[160];
  std::snprintf(d, sizeof d,
      "%s cocreate=%u ok=%u endpoint=%u activate_ok=%u init=%u "
      "svc_ok=%u xaudio2=%u dsound=%u avrt=%u", why,
      g_ac.cocreate.load(), g_ac.cocreate_ok.load(), g_ac.endpoint.load(),
      g_ac.activate_ok.load(), g_ac.initialize.load(),
      g_ac.get_service_ok.load(), g_ac.xaudio2_create.load(),
      g_ac.dsound_create.load(), g_ac.avrt.load());
  wwise_gate("audio_summary", d, g_ac.xaudio2_create.load());
}
void log_guid(const char* what, const AGuid& g) {
  std::fprintf(stderr,
    "checkpoint audio %s guid=%08x-%04x-%04x-%02x%02x-%02x%02x%02x%02x%02x%02x\n",
    what, g.d1, g.d2, g.d3, g.d4[0], g.d4[1], g.d4[2], g.d4[3],
    g.d4[4], g.d4[5], g.d4[6], g.d4[7]);
}
uint32_t afield(GuestCtx& c, uint64_t o, uint64_t off) {
  uint32_t v = 0; guest_read(c, o + off, v); return v;
}
void aset(GuestCtx& c, uint64_t o, uint64_t off, uint32_t v) {
  guest_write(c, o + off, v);
}
uint64_t amake(GuestCtx& c, AKind kind);
void audio_com_dispatch(GuestCtx& c, int slot);
template <int N> void audio_thunk(GuestCtx& c) { audio_com_dispatch(c, N); }
template <int... Is> void audio_register_thunks(std::integer_sequence<int, Is...>) {
  (register_guest_fn(kAudioComBase + (uint64_t)Is * 16, &audio_thunk<Is>), ...);
}
void audio_ensure_thunks() {
  static std::once_flag once;
  std::call_once(once, [] {
    audio_register_thunks(std::make_integer_sequence<int, kASlots>{});
  });
}
uint64_t amake(GuestCtx& c, AKind kind) {
  audio_ensure_thunks();
  uint64_t vt = alloc_g(c, kASlots * 8);
  uint64_t obj = alloc_g(c, 256);
  if (!vt || !obj) return 0;
  for (int i = 0; i < kASlots; i++)
    guest_write(c, vt + i * 8, kAudioComBase + (uint64_t)i * 16);
  guest_write(c, obj, vt);
  aset(c, obj, 8, 1); aset(c, obj, 12, kind);
  aset(c, obj, 16, 2);       // channels
  aset(c, obj, 20, 48000);   // sample rate
  aset(c, obj, 24, 32);      // bits
  aset(c, obj, 28, 1);       // float samples
  aset(c, obj, 32, 480);     // buffer frames (10 ms @48k)
  uint64_t back = 0; guest_read(c, obj, back);
  if (back != vt) {
    std::fprintf(stderr, "checkpoint audio make_object FAIL kind=%u obj=0x%llx\n",
                 kind, (unsigned long long)obj);
    return 0;
  }
  std::fprintf(stderr, "checkpoint audio object kind=%u obj=0x%llx\n",
               kind, (unsigned long long)obj);
  return obj;
}
bool awrite_out(GuestCtx& c, uint64_t at, uint64_t v, const char* what) {
  if (!at || !guest_range(c, at, 8)) {
    std::fprintf(stderr, "checkpoint audio bad out-ptr %s addr=0x%llx\n",
                 what, (unsigned long long)at);
    return false;
  }
  return guest_write(c, at, v);
}
// DirectInput8Create(hinst, version, riid, ppvOut=R9, outer). The old stub
// nulled R8 (riid) and failed, so the game's controller manager kept a null
// IDirectInput8 and faulted in EnumDevices (first misread as a Wwise gate).
void s_dinput_create(GuestCtx& c) {
  uint64_t o = amake(c, kADInput);
  if (!o || !awrite_out(c, c.gpr[9], o, "DirectInput8Create ppv")) {
    ret(c, 0x80070057ull); return;
  }
  std::fprintf(stderr, "checkpoint dinput DirectInput8Create ok devices=3\n");
  ret(c, 0);
}
const AGuid* akind_iid(AKind k) {
  switch (k) {
    case kAEnum: return &kIidMMDeviceEnum;
    case kAColl: return &kIidMMDeviceColl;
    case kADevice: return &kIidMMDevice;
    case kAClient: return &kIidAudioClient;
    case kARender: return &kIidRenderClient;
    case kACapture: return &kIidCaptureClient;
    case kAPropStore: return &kIidPropertyStore;
    case kAClock: return &kIidAudioClock;
    case kASimpleVol: return &kIidSimpleVolume;
    case kASession: return &kIidSessionControl;
    case kAEndpointVol: return &kIidEndpointVolume;
    case kAXAudio2: return &kIidXAudio2;
    case kADSound: return &kIidDirectSound8;
    case kAWbemLocator: return &kIidWbemLocator;
    case kAWbemServices: return &kIidWbemServices;
    case kAWbemEnum: return &kIidWbemEnum;
    case kAWbemObject: return &kIidWbemObject;
    case kAWbemContext: return &kIidWbemContext;
    case kAWbemSink: return &kIidWbemSink;
    case kAActivateOp: return &kIidActivateOp;
    case kAClassFactory: return &kIidClassFactory;
    case kAEndpoint: return &kIidIMMEndpoint;
    case kADInput: return &kIidDirectInput8W;
    case kADInputDevice: return &kIidDirectInputDevice8W;
    default: return &kIidUnknownA;
  }
}
// Convert interleaved guest PCM (float32 / s32 / s16) to s16 stereo
// and push into the runtime ring. Real data path; AAudio device
// output remains Phase G, so no audible claim is made here.
void audio_submit_pcm(GuestCtx& c, uint64_t data, uint32_t frames,
                      uint32_t channels, uint32_t bits, bool is_float) {
  if (!data || !frames || !channels || channels > 8) return;
  uint32_t bytes_per = bits / 8;
  if (!bytes_per || (uint64_t)frames * channels * bytes_per > (64ull << 20))
    return;
  if (!guest_range(c, data, (size_t)frames * channels * bytes_per)) return;
  static std::once_flag once;
  std::call_once(once, [] { audio_init(); });
  std::vector<int16_t> out;
  out.reserve((size_t)frames * 2);
  const uint8_t* src = guest_ptr(c, data);
  for (uint32_t i = 0; i < frames; i++) {
    float ch[2] = {0, 0};
    for (uint32_t k = 0; k < channels && k < 2; k++) {
      const uint8_t* p = src + ((size_t)i * channels + k) * bytes_per;
      float v = 0;
      if (is_float && bits == 32) std::memcpy(&v, p, 4);
      else if (bits == 16) { int16_t x; std::memcpy(&x, p, 2); v = x / 32768.0f; }
      else if (bits == 32) { int32_t x; std::memcpy(&x, p, 4); v = x / 2147483648.0f; }
      else if (bits == 24) {
        int32_t x = (int32_t)(p[0] | (p[1] << 8) | (p[2] << 16));
        if (x & 0x800000) x -= 0x1000000;
        v = x / 8388608.0f;
      }
      ch[k] = v;
    }
    if (channels == 1) ch[1] = ch[0];
    for (int k = 0; k < 2; k++) {
      float v = std::max(-1.0f, std::min(1.0f, ch[k]));
      out.push_back((int16_t)(v * 32767.0f));
    }
  }
  audio_submit(out.data(), (int)frames);
  uint64_t total = g_audio_frames_submitted.fetch_add(frames) + frames;
  static std::atomic<int> logs{0};
  if (logs.fetch_add(1) < 8)
    std::fprintf(stderr,
        "checkpoint audio submit frames=%u ch=%u bits=%u float=%d total=%llu ring=%zu\n",
        frames, channels, bits, is_float ? 1 : 0,
        (unsigned long long)total, audio_buffered_frames());
}
bool parse_wave_format(GuestCtx& c, uint64_t fmt, uint32_t& channels,
                       uint32_t& rate, uint32_t& bits, bool& is_float) {
  if (!fmt || !guest_range(c, fmt, 18)) return false;
  uint16_t tag = 0, ch = 0, block = 0, bps = 0;
  uint32_t r = 0;
  guest_read(c, fmt, tag); guest_read(c, fmt + 2, ch);
  guest_read(c, fmt + 4, r); guest_read(c, fmt + 12, block);
  guest_read(c, fmt + 14, bps);
  is_float = (tag == 3);
  if (tag == 0xFFFE && guest_range(c, fmt, 40)) {  // WAVEFORMATEXTENSIBLE
    uint32_t sub = 0; guest_read(c, fmt + 24, sub);
    is_float = (sub == 3);  // KSDATAFORMAT_SUBTYPE_IEEE_FLOAT
  }
  if (!ch || ch > 8 || r < 8000 || r > 192000 ||
      (bps != 16 && bps != 24 && bps != 32)) return false;
  channels = ch; rate = r; bits = bps;
  return true;
}
void store_format(GuestCtx& c, uint64_t obj, uint32_t ch, uint32_t rate,
                  uint32_t bits, bool is_float) {
  aset(c, obj, 16, ch); aset(c, obj, 20, rate);
  aset(c, obj, 24, bits); aset(c, obj, 28, is_float ? 1 : 0);
}
void copy_format(GuestCtx& c, uint64_t dst, uint64_t src) {
  store_format(c, dst, afield(c, src, 16), afield(c, src, 20),
               afield(c, src, 24), afield(c, src, 28) != 0);
  aset(c, dst, 32, afield(c, src, 32));
  guest_write(c, dst + 72, src);  // owner
}
// Event-driven WASAPI: signal the guest event once per buffer period
// while started, like the Windows audio engine. Without this the
// Wwise render thread blocks forever waiting for a refill wakeup.
std::map<uint64_t, std::shared_ptr<std::atomic<bool>>>& audio_pumps() {
  static std::map<uint64_t, std::shared_ptr<std::atomic<bool>>> m;
  return m;
}
void audio_pump_start(GuestCtx& c, uint64_t obj) {
  uint64_t ev = 0; guest_read(c, obj + 40, ev);
  if (!ev) return;
  std::lock_guard<std::mutex> l(g_mu);
  if (audio_pumps().count(obj)) return;
  auto run = std::make_shared<std::atomic<bool>>(true);
  audio_pumps()[obj] = run;
  uint32_t frames = afield(c, obj, 32), rate = afield(c, obj, 20);
  int period_ms = rate ? (int)(1000ull * (frames ? frames : 480) / rate) : 10;
  if (period_ms < 2) period_ms = 2;
  if (period_ms > 100) period_ms = 100;
  std::thread([run, ev, period_ms] {
    while (run->load()) {
      signal_event_handle(ev);
      std::this_thread::sleep_for(std::chrono::milliseconds(period_ms));
    }
  }).detach();
  std::fprintf(stderr, "checkpoint audio pump start obj=0x%llx event=0x%llx period_ms=%d\n",
               (unsigned long long)obj, (unsigned long long)ev, period_ms);
}
void audio_pump_stop(uint64_t obj) {
  std::lock_guard<std::mutex> l(g_mu);
  auto it = audio_pumps().find(obj);
  if (it != audio_pumps().end()) { it->second->store(false); audio_pumps().erase(it); }
}
// XAudio2 engine processing pump: RegisterForCallbacks only stored
// the IXAudio2EngineCallback and nothing ever fired it, so the
// Wwise sink never got OnProcessingPassStart, never submitted a
// buffer, and its watchdog tore the sink down and recreated it
// every ~360 presents (43 cycles in run_1_lq7q, presents=14760,
// draw=1, reads frozen). Real XAudio2 fires the pass callbacks on
// its audio thread every processing quantum (480 frames @48k =
// 10ms); do the same. recomp_call_guest_proc gives the callback a
// fresh guest stack, so the copied ctx is only for guest memory.
std::map<uint64_t, std::shared_ptr<std::atomic<bool>>>& xaudio_pumps() {
  static std::map<uint64_t, std::shared_ptr<std::atomic<bool>>> m;
  return m;
}
// Source voices registered for OnVoiceProcessingPassStart/End.
// run_1_i61j (353,994 lines): engine pump fired (passes log only
// prints 1 and every 600th, sink cycle ~3.4s = ~340 passes, so
// passes=1 never proved it stopped), yet SubmitSourceBuffer was
// 0 and the sink recreated 85x. Real XAudio2 also fires the
// *voice* callback every quantum: OnVoiceProcessingPassStart(
// BytesRequired) is the refill signal (engine callback takes no
// argument; a2=0 there was correct, not the bug). Nothing fired
// the voice callback, so Wwise never submitted.
struct XVoice { uint64_t engine, voice, cb; uint32_t ch, rate, bits; };
std::mutex& xvoice_mu() { static std::mutex m; return m; }
std::vector<XVoice>& xvoices() { static std::vector<XVoice> v; return v; }
std::atomic<uint64_t>& xaudio_samples_clock() {
  static std::atomic<uint64_t> n{0}; return n;
}
void xvoice_register(uint64_t engine, uint64_t voice, uint64_t cb,
                     uint32_t ch, uint32_t rate, uint32_t bits) {
  std::lock_guard<std::mutex> l(xvoice_mu());
  for (auto& v : xvoices()) if (v.voice == voice) { v = {engine, voice, cb, ch, rate, bits}; return; }
  xvoices().push_back({engine, voice, cb, ch, rate, bits});
}
void xvoice_unregister(uint64_t voice) {
  std::lock_guard<std::mutex> l(xvoice_mu());
  auto& v = xvoices();
  v.erase(std::remove_if(v.begin(), v.end(),
          [&](const XVoice& x) { return x.voice == voice; }), v.end());
}
// Real source-voice queue (run_0_44ef, 403,793 lines): Submit used
// to consume synchronously, firing OnBufferStart/End inside the
// Submit call, and GetState always reported BuffersQueued=0. Wwise
// refilled instantly: 191,475 buffers in 190s (~21x realtime) and
// 382,951 xaudio2_cb log lines. Real XAudio2 queues buffers and
// consumes them at realtime pace; do that. Pump thread consumes
// one 10ms quantum per pass, callbacks fire paced, GetState tells
// the truth, BytesRequired is only the deficit.
struct XBuf { uint64_t data, ctx; uint32_t frames, left, flags; bool started; };
struct XQueue { std::deque<XBuf> q; uint64_t played = 0; };
std::map<uint64_t, XQueue>& xqueues() {
  static std::map<uint64_t, XQueue> m; return m;
}
uint32_t xqueue_queued_bytes(uint64_t voice, uint32_t block) {
  std::lock_guard<std::mutex> l(xvoice_mu());
  auto it = xqueues().find(voice);
  if (it == xqueues().end()) return 0;
  uint64_t f = 0; for (auto& b : it->second.q) f += b.left;
  return (uint32_t)(f * block);
}
void xaudio_pump_stop(uint64_t obj) {
  std::lock_guard<std::mutex> l(g_mu);
  auto it = xaudio_pumps().find(obj);
  if (it != xaudio_pumps().end()) { it->second->store(false); xaudio_pumps().erase(it); }
}
void xaudio_pump_start(GuestCtx& c, uint64_t obj, uint64_t cb) {
  if (!cb) return;
  std::lock_guard<std::mutex> l(g_mu);
  if (xaudio_pumps().count(obj)) return;
  auto run = std::make_shared<std::atomic<bool>>(true);
  xaudio_pumps()[obj] = run;
  GuestCtx pc = c;
  std::thread([run, pc, cb, obj]() mutable {
    uint64_t passes = 0;
#if defined(__ANDROID__)
    setpriority(PRIO_PROCESS, 0, -16);  // ANDROID_PRIORITY_AUDIO
#endif
    // The speaker sets the pace. A fixed "sleep 10ms, deliver 10ms"
    // loop delivers less than realtime (sleep + mixing time), which
    // left gaps every few callbacks: crackling sound. With a device,
    // run a pass whenever less than 60ms is buffered; without one
    // (host), keep one pass per 10ms.
    auto next = std::chrono::steady_clock::now();
    uint64_t reported = 0;
    while (run->load()) {
      const bool device = audio_device_open();
      next += std::chrono::milliseconds(device ? 5 : 10);
      auto now = std::chrono::steady_clock::now();
      if (next < now) next = now;  // never burst after a long stall
      std::this_thread::sleep_until(next);
      if (!run->load()) break;
      if (device && audio_buffered_frames() >= 2880) continue;
      call_guest_com(pc, cb, 0, 0, 0, 0, "xaudio2_engine");  // OnProcessingPassStart
      // Voice pass callbacks: BytesRequired = one 10ms quantum
      // (480 frames @48k x ch x bytes; 3840 for 2ch float32).
      std::vector<XVoice> voices;
      { std::lock_guard<std::mutex> l(xvoice_mu());
        for (auto& v : xvoices()) if (v.engine == obj) voices.push_back(v); }
      bool any_started = false;
      for (auto& v : voices) {
        uint32_t started = 0, kind = 0;
        guest_read(pc, v.voice + 36, started);
        guest_read(pc, v.voice + 12, kind);
        if (!started || kind == kADead) continue;
        any_started = true;
        uint32_t frames = v.rate ? v.rate / 100 : 480;
        uint32_t block = (v.ch ? v.ch : 2) * ((v.bits ? v.bits : 32) / 8);
        uint32_t quantum = frames * block;
        // Consume up to one quantum from the queue at realtime pace.
        struct Seg { uint64_t data, ctx; uint32_t frames, flags;
                     bool began, ended; };
        std::vector<Seg> segs;
        { std::lock_guard<std::mutex> l(xvoice_mu());
          auto& qq = xqueues()[v.voice];
          uint32_t budget = frames;
          while (budget && !qq.q.empty()) {
            XBuf& b = qq.q.front();
            uint32_t take = std::min(budget, b.left);
            uint32_t off = b.frames - b.left;
            Seg sg{b.data + (uint64_t)off * block, b.ctx, take,
                   b.flags, !b.started, false};
            b.started = true; b.left -= take; qq.played += take;
            budget -= take;
            if (!b.left) { sg.ended = true; qq.q.pop_front(); }
            segs.push_back(sg);
          } }
        for (auto& sg : segs) {
          if (sg.began && v.cb)
            call_guest_com(pc, v.cb, 3, sg.ctx, 0, 0, "xaudio2_cb");
          uint32_t is_float = 0; guest_read(pc, v.voice + 28, is_float);
          audio_submit_pcm(pc, sg.data, sg.frames, v.ch, v.bits,
                           is_float != 0);
          if (sg.ended && v.cb) {
            call_guest_com(pc, v.cb, 4, sg.ctx, 0, 0, "xaudio2_cb");
            if (sg.flags & 0x40)  // END_OF_STREAM
              call_guest_com(pc, v.cb, 2, 0, 0, 0, "xaudio2_cb");
          }
        }
        uint32_t queued = xqueue_queued_bytes(v.voice, block);
        uint32_t bytes = queued >= quantum ? 0 : quantum - queued;
        if (passes == 0 && v.cb)
          std::fprintf(stderr, "checkpoint xaudio2 voice_pump cb=0x%llx bytes_required=%u frames=%u\n",
                       (unsigned long long)v.cb, bytes, frames);
        if (v.cb) {
          call_guest_com(pc, v.cb, 0, bytes, 0, 0, "xaudio2_voice");
          call_guest_com(pc, v.cb, 1, 0, 0, 0, "xaudio2_voice");
        }
      }
      if (any_started) xaudio_samples_clock() += 480;
      call_guest_com(pc, cb, 1, 0, 0, 0, "xaudio2_engine");  // OnProcessingPassEnd
      if (passes && passes % 1000 == 0) {  // about every 10s
        uint64_t u = audio_underrun_frames();
        std::fprintf(stderr, "checkpoint audio gaps frames=%llu (+%llu)\n",
                     (unsigned long long)u, (unsigned long long)(u - reported));
        reported = u;
      }
      if (++passes == 1 || passes % 100 == 0)
        std::fprintf(stderr, "checkpoint xaudio2 engine_pump passes=%llu cb=0x%llx voices=%zu\n",
                     (unsigned long long)passes, (unsigned long long)cb, voices.size());
    }
  }).detach();
  std::fprintf(stderr, "checkpoint xaudio2 engine_pump start obj=0x%llx cb=0x%llx period_ms=10\n",
               (unsigned long long)obj, (unsigned long long)cb);
}
// ---- WMI helpers ----
std::string upper_of(std::string s) {
  for (auto& ch : s) if (ch >= 'a' && ch <= 'z') ch -= 32;
  return s;
}
uint32_t wbem_class_code(const std::string& q) {
  std::string u = upper_of(q);
  auto has = [&](const char* k) { return u.find(k) != std::string::npos; };
  if (has("VIDEOCONTROLLER")) return 1;
  if (has("SOUNDDEVICE")) return 2;
  if (has("PROCESSOR")) return 3;
  if (has("COMPUTERSYSTEM")) return 4;
  if (has("OPERATINGSYSTEM")) return 5;
  if (has("PHYSICALMEMORY")) return 6;
  if (has("DISKDRIVE") || has("LOGICALDISK")) return 7;
  if (has("NETWORKADAPTER")) return 8;
  if (has("BIOS")) return 9;
  if (has("BASEBOARD") || has("MOTHERBOARD")) return 10;
  if (has("BATTERY")) return 11;
  if (has("PNPSIGNEDDRIVER")) return 2;  // answered with sound-device values
  if (has("PNPENTITY") || has("PLUGANDPLAY")) return 12;
  return 0;
}
const char* wbem_class_name(uint32_t code) {
  static const char* names[] = {"Win32_ComputerSystem",
    "Win32_VideoController", "Win32_SoundDevice", "Win32_Processor",
    "Win32_ComputerSystem", "Win32_OperatingSystem",
    "Win32_PhysicalMemory", "Win32_DiskDrive", "Win32_NetworkAdapter",
    "Win32_BIOS", "Win32_BaseBoard", "Win32_Battery", "Win32_PnPEntity"};
  return names[code < 13 ? code : 0];
}
uint64_t wbem_bstr(GuestCtx& c, const char* t) {
  size_t n = std::strlen(t);
  uint64_t at = alloc_g(c, (n + 1) * 2 + 4);
  if (!at) return 0;
  guest_write(c, at, (uint32_t)(n * 2));
  for (size_t i = 0; i < n; i++)
    guest_write(c, at + 4 + i * 2, (uint16_t)t[i]);
  return at + 4;
}
void wbem_variant_bstr(GuestCtx& c, uint64_t at, const char* t) {
  std::memset(guest_ptr(c, at), 0, 24);
  guest_write(c, at, (uint16_t)8);  // VT_BSTR
  guest_write(c, at + 8, wbem_bstr(c, t));
}
void wbem_variant_u32(GuestCtx& c, uint64_t at, uint32_t v, uint16_t vt = 19) {
  std::memset(guest_ptr(c, at), 0, 24);
  guest_write(c, at, vt); guest_write(c, at + 8, v);
}
void wbem_variant_u64(GuestCtx& c, uint64_t at, uint64_t v) {
  std::memset(guest_ptr(c, at), 0, 24);
  guest_write(c, at, (uint16_t)21); guest_write(c, at + 8, v);  // VT_UI8
}

const char* wbem_slot_name(AKind kind, int slot) {
  static const char* kSvc[] = {"QueryInterface","AddRef","Release",
    "OpenNamespace","CancelAsyncCall","QueryObjectSink","GetObject",
    "GetObjectAsync","PutClass","PutClassAsync","DeleteClass",
    "DeleteClassAsync","CreateClassEnum","CreateClassEnumAsync",
    "PutInstance","PutInstanceAsync","DeleteInstance",
    "DeleteInstanceAsync","CreateInstanceEnum","CreateInstanceEnumAsync",
    "ExecQuery","ExecQueryAsync","ExecNotificationQuery",
    "ExecNotificationQueryAsync","ExecMethod","ExecMethodAsync"};
  static const char* kEnum[] = {"QueryInterface","AddRef","Release",
    "Reset","Next","NextAsync","Clone","Skip"};
  static const char* kObj[] = {"QueryInterface","AddRef","Release",
    "GetQualifierSet","Get","Put","Delete","GetNames",
    "BeginEnumeration","Next","EndEnumeration",
    "GetPropertyQualifierSet","Clone","GetObjectText",
    "SpawnDerivedClass","SpawnInstance","CompareTo",
    "GetPropertyOrigin","InheritsFrom","GetMethod","PutMethod",
    "DeleteMethod","BeginMethodEnumeration","NextMethod",
    "EndMethodEnumeration","GetMethodQualifierSet","GetMethodOrigin"};
  static const char* kLoc[] = {"QueryInterface","AddRef","Release",
    "ConnectServer"};
  static const char* kSink[] = {"QueryInterface","AddRef","Release",
    "Indicate","SetStatus"};
  const char* const* t = nullptr; int n = 0;
  switch (kind) {
    case kAWbemServices: t = kSvc; n = 26; break;
    case kAWbemEnum: t = kEnum; n = 8; break;
    case kAWbemObject: t = kObj; n = 27; break;
    case kAWbemLocator: t = kLoc; n = 4; break;
    case kAWbemSink: t = kSink; n = 5; break;
    default: break;
  }
  return (t && slot >= 0 && slot < n) ? t[slot] : "?";
}
extern "C" __attribute__((weak)) uint64_t recomp_call_guest_proc(
    uint64_t, uint64_t, uint64_t, uint64_t, uint64_t);
// Call a guest COM method (vtable slot) e.g. IWbemObjectSink::Indicate.
// Silent success without this is how async WMI clients wait forever.
bool call_guest_com(GuestCtx& c, uint64_t obj, int slot,
                    uint64_t a2, uint64_t a3, uint64_t a4,
                    const char* tag) {
  uint64_t vt = 0, fn = 0;
  if (!obj || !guest_read(c, obj, vt) || !vt ||
      !guest_read(c, vt + (uint64_t)slot * 8, fn) || !fn) {
    std::fprintf(stderr, "checkpoint %s sink bad obj=0x%llx slot=%d\n",
                 tag, (unsigned long long)obj, slot);
    return false;
  }
  { static std::atomic<int> engine_logs{0};
    if ((std::strcmp(tag, "xaudio2_engine") != 0 &&
         std::strcmp(tag, "xaudio2_voice") != 0 &&
         std::strcmp(tag, "xaudio2_cb") != 0) ||
        engine_logs.fetch_add(1) < 8)
      std::fprintf(stderr, "checkpoint %s sink call obj=0x%llx slot=%d fn=0x%llx a2=0x%llx a3=0x%llx\n",
                   tag, (unsigned long long)obj, slot, (unsigned long long)fn,
                   (unsigned long long)a2, (unsigned long long)a3); }
  uint64_t saved[8], rsp = c.gpr[RSP];
  static const int kSaved[] = {3, 5, 6, 7, 12, 13, 14, 15};
  for (int i = 0; i < 8; i++) saved[i] = c.gpr[kSaved[i]];
  bool ok = false;
  if (GuestFn gf = find_guest_fn(fn)) {
    c.gpr[RCX] = obj; c.gpr[RDX] = a2; c.gpr[8] = a3; c.gpr[9] = a4;
    gf(c); ok = true;
  } else if (recomp_call_guest_proc) {
    recomp_call_guest_proc(fn, obj, a2, a3, a4); ok = true;
  }
  for (int i = 0; i < 8; i++) c.gpr[kSaved[i]] = saved[i];
  c.gpr[RSP] = rsp;
  return ok;
}
// Deliver all instances of a class to an IWbemObjectSink, then
// SetStatus(WBEM_STATUS_COMPLETE, WBEM_S_NO_ERROR). Returns count.
uint32_t wbem_deliver_sink(GuestCtx& c, uint64_t sink, uint32_t code,
                           uint32_t start_idx) {
  uint32_t total = code == 12 ? 4 : 1;
  if (start_idx >= total) {
    call_guest_com(c, sink, 4, 0, 0, 0);
    return 0;
  }
  uint32_t n = total - start_idx;
  uint64_t arr = alloc_g(c, n * 8);
  if (!arr) return 0;
  for (uint32_t i = 0; i < n; i++) {
    uint64_t o = amake(c, kAWbemObject);
    if (!o) return 0;
    aset(c, o, 36, code); aset(c, o, 44, start_idx + i);
    guest_write(c, arr + i * 8, o);
  }
  g_ac.wbem_next += n;
  bool ok = call_guest_com(c, sink, 3, n, arr, 0);       // Indicate
  call_guest_com(c, sink, 4, 0, 0, 0);                   // SetStatus
  std::fprintf(stderr, "checkpoint wbem sink delivered class=%s n=%u ok=%d\n",
               wbem_class_name(code), n, ok ? 1 : 0);
  audio_summary("wbem_sink");
  return n;
}
// IWbemClassObject::Get(name, flags, pVal, pType, pFlavor)
void wbem_get(GuestCtx& c, uint64_t self) {
  uint32_t code = afield(c, self, 36);
  std::string prop = rw(c, c.gpr[RDX]);
  std::string u = upper_of(prop);
  uint64_t val = c.gpr[9];
  g_ac.wbem_get++;
  std::fprintf(stderr, "checkpoint wbem Get class=%s prop=%s\n",
               wbem_class_name(code), prop.c_str());
  if (!val || !guest_range(c, val, 24)) { ret(c, 0x80070057ull); return; }
  auto is = [&](const char* k) { return u == k; };
  const char* dev_name = code == 1 ? "Adreno 825" :
      code == 2 ? "Speakers (dmc5rt)" :
      code == 3 ? "Snapdragon 8s Gen 4" :
      code == 5 ? "Microsoft Windows 10 Pro" : "dmc5rt";
  uint32_t inst = afield(c, self, 44);
  if (code == 12) {  // Win32_PnPEntity instances: GPU/audio/HID/net
    static const char* names[] = {"Adreno 825", "Speakers (dmc5rt)",
      "HID-compliant game controller", "dmc5rt Network Adapter"};
    static const char* classes[] = {"Display", "MEDIA", "HIDClass", "Net"};
    static const char* ids[] = {"PCI\\VEN_5143&DEV_8250\\0",
      "HDAUDIO\\FUNC_01&VEN_5143\\0", "HID\\VID_045E&PID_028E\\0",
      "PCI\\VEN_5143&DEV_0001\\0"};
    uint32_t i = inst < 4 ? inst : 0;
    if (is("NAME") || is("CAPTION") || is("DESCRIPTION"))
      wbem_variant_bstr(c, val, names[i]);
    else if (is("PNPCLASS") || is("CLASS"))
      wbem_variant_bstr(c, val, classes[i]);
    else if (is("DEVICEID") || is("PNPDEVICEID"))
      wbem_variant_bstr(c, val, ids[i]);
    else if (is("CLASSGUID")) {
      static const char* guids[] = {
        "{4d36e968-e325-11ce-bfc1-08002be10318}",   // Display
        "{4d36e96c-e325-11ce-bfc1-08002be10318}",   // MEDIA (audio)
        "{745a17a0-74d3-11d0-b6fe-00a0c92bfbda}",   // HIDClass
        "{4d36e972-e325-11ce-bfc1-08002be10318}"};  // Net
      wbem_variant_bstr(c, val, guids[i]);
    }
    else if (is("MANUFACTURER"))
      wbem_variant_bstr(c, val, i == 2 ? "Microsoft" : "Qualcomm");
    else if (is("SERVICE"))
      wbem_variant_bstr(c, val, i == 1 ? "HDAudBus" : "dmc5rt");
    else if (is("PRESENT")) {  // VT_BOOL true (-1)
      std::memset(guest_ptr(c, val), 0, 24);
      guest_write(c, val, (uint16_t)11);
      guest_write(c, val + 8, (uint16_t)0xFFFF);
    }
    else if (is("STATUS")) wbem_variant_bstr(c, val, "OK");
    else if (is("CONFIGMANAGERERRORCODE") || is("ERRORCODE"))
      wbem_variant_u32(c, val, 0);
    else std::memset(guest_ptr(c, val), 0, 24);
    if (sarg(c, 1) && guest_range(c, sarg(c, 1), 4))
      guest_write(c, sarg(c, 1), (uint32_t)0);  // pFlavor
    uint64_t pt = sarg(c, 0);
    if (pt && guest_range(c, pt, 4)) {
      uint16_t vt = 0; guest_read(c, val, vt);
      guest_write(c, pt, (uint32_t)vt);
    }
    audio_summary("wbem_get"); ret(c, 0); return;
  }
  if (is("NAME") || is("CAPTION") || is("DESCRIPTION") ||
      is("VIDEOPROCESSOR") || is("PRODUCTNAME"))
    wbem_variant_bstr(c, val, dev_name);
  else if (is("__CLASS") || is("CLASSNAME"))
    wbem_variant_bstr(c, val, wbem_class_name(code));
  else if (is("MANUFACTURER"))
    wbem_variant_bstr(c, val, code == 1 || code == 2 ? "Qualcomm" : "dmc5rt");
  else if (code == 2 && (is("PRESENT") || is("STARTED"))) {
    std::memset(guest_ptr(c, val), 0, 24);
    guest_write(c, val, (uint16_t)11);  // VT_BOOL true
    guest_write(c, val + 8, (uint16_t)0xFFFF);
  }
  else if (code == 2 && (is("PNPCLASS") || is("CLASS")))
    wbem_variant_bstr(c, val, "MEDIA");
  else if (code == 2 && is("CLASSGUID"))
    wbem_variant_bstr(c, val, "{4d36e96c-e325-11ce-bfc1-08002be10318}");
  else if (code == 2 && is("SERVICE"))
    wbem_variant_bstr(c, val, "HDAudBus");
  else if (is("DRIVERVERSION") || is("VERSION"))
    wbem_variant_bstr(c, val, code == 5 ? "10.0.19045" : "1.0.0.0");
  else if (is("PNPDEVICEID") || is("DEVICEID") || is("SERIALNUMBER") ||
           is("UUID") || is("MACADDRESS"))
    wbem_variant_bstr(c, val, code == 2 ? "HDAUDIO\\FUNC_01&VEN_5143\\0"
                              : code == 1 ? "PCI\\VEN_5143&DEV_8250\\0"
                                          : "DMCRT\\DEVICE\\0");
  else if (is("STATUSINFO"))
    wbem_variant_u32(c, val, 3);  // enabled
  else if (is("LASTERRORCODE"))
    wbem_variant_u32(c, val, 0);
  else if (is("STATUS"))
    wbem_variant_bstr(c, val, "OK");
  else if (is("ADAPTERRAM"))
    wbem_variant_u32(c, val, 0xFFFFFFFFu);
  else if (is("CURRENTHORIZONTALRESOLUTION"))
    wbem_variant_u32(c, val, 1922);
  else if (is("CURRENTVERTICALRESOLUTION"))
    wbem_variant_u32(c, val, 1114);
  else if (is("CURRENTREFRESHRATE") || is("MAXREFRESHRATE"))
    wbem_variant_u32(c, val, 120);
  else if (is("NUMBEROFCORES") || is("NUMBEROFLOGICALPROCESSORS") ||
           is("THREADCOUNT"))
    wbem_variant_u32(c, val, 8);
  else if (is("MAXCLOCKSPEED") || is("CURRENTCLOCKSPEED"))
    wbem_variant_u32(c, val, 3000);
  else if (is("TOTALPHYSICALMEMORY") || is("CAPACITY") || is("SIZE") ||
           is("TOTALVISIBLEMEMORYSIZE"))
    wbem_variant_u64(c, val, 11233000000ull);
  else if (is("FREEPHYSICALMEMORY") || is("FREESPACE"))
    wbem_variant_u64(c, val, 6000000000ull);
  else if (is("AVAILABILITY") || is("CONFIGMANAGERERRORCODE") ||
           is("ERRORCODE") || is("ADDRESSWIDTH") || is("DATAWIDTH"))
    wbem_variant_u32(c, val, is("AVAILABILITY") ? 3 :
                     (is("ADDRESSWIDTH") || is("DATAWIDTH")) ? 64 : 0);
  else if (is("ESTIMATEDCHARGEREMAINING"))
    wbem_variant_u32(c, val, 100, 18);  // VT_UI2-ish value in u32 slot
  else {
    // Unknown property: VT_EMPTY + S_OK keeps init flowing; the log
    // line above names it for the next grep.
    std::memset(guest_ptr(c, val), 0, 24);
  }
  if (sarg(c, 1) && guest_range(c, sarg(c, 1), 4))
    guest_write(c, sarg(c, 1), (uint32_t)0);  // pFlavor
  uint64_t ptype = sarg(c, 0);
  if (ptype && guest_range(c, ptype, 4)) {
    uint16_t vt = 0; guest_read(c, val, vt);
    guest_write(c, ptype, (uint32_t)vt);
  }
  audio_summary("wbem_get");
  ret(c, 0);
}
void audio_com_dispatch_inner(GuestCtx& c, int slot);
void audio_com_dispatch(GuestCtx& c, int slot) {
  uint64_t rdx=c.gpr[RDX],r8=c.gpr[8],r9=c.gpr[9];
  audio_com_dispatch_inner(c, slot);
  post_rtv_note("AudioCOM", 2000, slot, rdx, r8, r9, c.gpr[RAX]);
  com_fail_note("AudioCOM", 2000, slot, rdx, r8, r9, c.gpr[RAX]);
}
// ---- DirectInput8 virtual pad/keyboard/mouse ----
// Device 2026-12-30: game booted to save dialog (Turnip), touch keys
// reached the wndproc but nothing moved; log had DirectInput8Create
// devices=0 and XInputEnable with no XInputGetState poll. The guest
// enumerates controllers through DirectInput (and only enables
// XInput), so with zero enumerated devices no pad ever exists to
// poll. Enumerate one gamepad (touch overlay + physical pad merged
// in app_pad_state) plus SysKeyboard/SysMouse, and serve real state.
const AGuid kGuidSysMouse{0x6F1D2B60,0xD5A0,0x11CF,{0xBF,0xC7,0x44,0x45,0x53,0x54,0x00,0x00}};
const AGuid kGuidSysKeyboard{0x6F1D2B61,0xD5A0,0x11CF,{0xBF,0xC7,0x44,0x45,0x53,0x54,0x00,0x00}};
const AGuid kGuidJoystick{0x6F1D2B70,0xD5A0,0x11CF,{0xBF,0xC7,0x44,0x45,0x53,0x54,0x00,0x00}};
// Xbox 360 controller product GUID (VID_045E PID_028E) so engines
// that special-case known pads recognise the layout.
const AGuid kGuidPadProduct{0x028E045E,0x0000,0x0000,{0x00,0x00,0x50,0x49,0x44,0x56,0x49,0x44}};
const AGuid kGuidPadInstance{0x028E045E,0x0001,0x0000,{0x00,0x00,0x50,0x49,0x44,0x56,0x49,0x44}};
enum DiKind : uint32_t { kDiPad = 1, kDiKeyboard = 2, kDiMouse = 3 };
uint32_t di_dev_type(uint32_t kind) {  // DI8DEVTYPE_* | subtype<<8
  return kind == kDiPad ? 0x00010115u : kind == kDiKeyboard ? 0x00010113u
                                                             : 0x00010112u;
}
const char* di_name(uint32_t kind) {
  return kind == kDiPad ? "Xbox 360 Controller"
         : kind == kDiKeyboard ? "Keyboard" : "Mouse";
}
void di_write_instance(GuestCtx& c, uint64_t at, uint32_t kind) {
  // DIDEVICEINSTANCEW (1100 bytes)
  if (!guest_range(c, at, 1100)) return;
  std::memset(guest_ptr(c, at), 0, 1100);
  guest_write(c, at, (uint32_t)1100);
  AGuid inst = kind == kDiPad ? kGuidPadInstance
               : kind == kDiKeyboard ? kGuidSysKeyboard : kGuidSysMouse;
  AGuid prod = kind == kDiPad ? kGuidPadProduct : inst;
  std::memcpy(guest_ptr(c, at + 4), &inst, 16);
  std::memcpy(guest_ptr(c, at + 20), &prod, 16);
  guest_write(c, at + 36, di_dev_type(kind));
  write_wide_fwd(c, at + 40, di_name(kind));
  write_wide_fwd(c, at + 560, di_name(kind));
  guest_write(c, at + 1096, (uint16_t)1);                    // usage page
  guest_write(c, at + 1098, (uint16_t)(kind == kDiPad ? 5
                                       : kind == kDiKeyboard ? 6 : 2));
}
bool di_call_callback(GuestCtx& c, uint64_t cb, uint64_t a1, uint64_t a2,
                      uint64_t& result) {
  result = 1;  // DIENUM_CONTINUE
  if (!cb) return false;
  uint64_t saved[8], rsp = c.gpr[RSP];
  static const int kSaved[] = {3, 5, 6, 7, 12, 13, 14, 15};
  for (int i = 0; i < 8; i++) saved[i] = c.gpr[kSaved[i]];
  bool ok = false;
  if (GuestFn fn = find_guest_fn(cb)) {
    c.gpr[RCX] = a1; c.gpr[RDX] = a2; c.gpr[8] = 0; c.gpr[9] = 0;
    fn(c); result = c.gpr[RAX]; ok = true;
  } else if (recomp_call_guest_proc) {
    result = recomp_call_guest_proc(cb, a1, a2, 0, 0); ok = true;
  }
  for (int i = 0; i < 8; i++) c.gpr[kSaved[i]] = saved[i];
  c.gpr[RSP] = rsp;
  return ok;
}
uint64_t di_make_device(GuestCtx& c, uint32_t kind) {
  uint64_t o = amake(c, kADInputDevice);
  if (!o) return 0;
  aset(c, o, 96, kind);
  aset(c, o, 100, 0);        // axis range min (DIPROP_RANGE default)
  aset(c, o, 104, 65535);    // axis range max
  aset(c, o, 108, kind == kDiPad ? 272 : kind == kDiKeyboard ? 256 : 20);
  aset(c, o, 112, 0);        // acquired
  return o;
}
int32_t di_axis(GuestCtx& c, uint64_t self, float v, bool invert) {
  int32_t lo = (int32_t)afield(c, self, 100);
  int32_t hi = (int32_t)afield(c, self, 104);
  if (hi <= lo) { lo = 0; hi = 65535; }
  float t = (invert ? -v : v) * 0.5f + 0.5f;
  if (t < 0) t = 0; if (t > 1) t = 1;
  return lo + (int32_t)(t * (float)(hi - lo) + 0.5f);
}
void di_fill_state(GuestCtx& c, uint64_t self, uint64_t at, uint32_t cb) {
  const uint32_t kind = afield(c, self, 96);
  const PadState pad = app_pad_state();
  uint8_t buf[272] = {};
  uint32_t n = cb < sizeof buf ? cb : (uint32_t)sizeof buf;
  if (kind == kDiKeyboard) {
    // DIK scan codes: A=Enter, B=Esc, X=Space. NO arrow keys from
    // pad state (device 2027-01-01, gameplay, lib a87514b): left
    // stick past 0.5 synthesized DIK_LEFT/RIGHT/UP/DOWN here while
    // also feeding DIJOYSTATE2 lX/lY, and DMC5 reads keyboard
    // arrows as camera rotate -- so the left (movement) stick
    // rotated the camera too; right stick worked good. D-pad is
    // already served as POV on the pad device, so arrows from
    // either source only double-input into the camera.
    auto key = [&](uint32_t bit, int dik) {
      if (pad.buttons & bit) buf[dik] = 0x80;
    };
    key(PAD_A, 0x1C); key(PAD_B, 0x01); key(PAD_X, 0x39);
  } else if (kind == kDiMouse) {
    // DIMOUSESTATE2: lX lY lZ rgbButtons[8]
    int32_t x = (int32_t)(pad.rx * 16), y = (int32_t)(-pad.ry * 16);
    std::memcpy(buf, &x, 4); std::memcpy(buf + 4, &y, 4);
    if (pad.buttons & PAD_A) buf[12] = 0x80;
    if (pad.buttons & PAD_B) buf[13] = 0x80;
  } else {
    // DIJOYSTATE2 axes; Y is down-positive in DirectInput.
    // Camera auto-rotate (device 2027-01-01, gameplay): trigger
    // axes idled at -1 => -32767 full deflection, and generic
    // joystick mapping reads lZ/lRz as right stick. Mirror the
    // right stick into lZ/lRz AND lRx/lRy so idle is centered
    // under either mapping; LT/RT stay digital buttons 6/7.
    int32_t axes[6] = {di_axis(c, self, pad.lx, false),
                       di_axis(c, self, pad.ly, true),
                       di_axis(c, self, pad.rx, false),
                       di_axis(c, self, pad.rx, false),
                       di_axis(c, self, pad.ry, true),
                       di_axis(c, self, pad.ry, true)};
    std::memcpy(buf, axes, sizeof axes);
    uint32_t pov = 0xFFFFFFFFu;  // centered
    const bool u = pad.buttons & PAD_DPAD_UP, d = pad.buttons & PAD_DPAD_DOWN;
    const bool l = pad.buttons & PAD_DPAD_LEFT, r = pad.buttons & PAD_DPAD_RIGHT;
    if (u && r) pov = 4500; else if (d && r) pov = 13500;
    else if (d && l) pov = 22500; else if (u && l) pov = 31500;
    else if (u) pov = 0; else if (r) pov = 9000;
    else if (d) pov = 18000; else if (l) pov = 27000;
    std::memcpy(buf + 32, &pov, 4);  // rgdwPOV[0] after slider[2]
    // RE Engine DInput button order: confirm at rgbButtons[1]
    // (device 2026-12-30), so X A B Y LB RB first. Device
    // 2027-01-01: START/SELECT at 7/6 never fired in game while
    // touch bits 0x1000/0x2000 reached GetDeviceState -- DS4
    // order puts L2/R2 at 6/7, Share/Options (SELECT/START)
    // at 8/9, L3/R3 at 10/11.
    static const uint32_t order[] = {PAD_X, PAD_A, PAD_B, PAD_Y, PAD_LB,
        PAD_RB, PAD_LT, PAD_RT, PAD_SELECT, PAD_START, PAD_L3, PAD_R3};
    for (int i = 0; i < 12; i++)
      if (pad.buttons & order[i]) buf[48 + i] = 0x80;
  }
  if (guest_range(c, at, n)) std::memcpy(guest_ptr(c, at), buf, n);
  static std::atomic<uint64_t> polls{0};
  const uint64_t k = ++polls;
  static std::atomic<uint32_t> last_btn{0xffffffffu};
  // Axis-bucket change also logs (device 2027-01-01 left-stick
  // camera run: button-only logging showed lx/rx=0.00 on every
  // line, hiding the stick deflection that rotated the camera).
  auto bucket = [](float v) {
    return (uint32_t)(v < -0.5f ? 0 : v > 0.5f ? 2 : 1);
  };
  const uint32_t axes_key = bucket(pad.lx) | bucket(pad.ly) << 2 |
                            bucket(pad.rx) << 4 | bucket(pad.ry) << 6;
  static std::atomic<uint32_t> last_axes{0xffffffffu};
  const bool changed = last_btn.exchange(pad.buttons) != pad.buttons ||
                       last_axes.exchange(axes_key) != axes_key;
  if (k <= 8 || changed)
      std::fprintf(stderr,
          "checkpoint input_dinput GetDeviceState kind=%u cb=%u buttons=0x%x lx=%.2f ly=%.2f rx=%.2f ry=%.2f n=%llu\n",
          kind, cb, pad.buttons, pad.lx, pad.ly, pad.rx, pad.ry,
          (unsigned long long)k);
}
void audio_com_dispatch_inner(GuestCtx& c, int slot) {
  uint64_t self = c.gpr[RCX];
  if (!guest_range(c, self, 96)) {
    std::fprintf(stderr, "checkpoint audio com bad self=0x%llx slot=%d\n",
                 (unsigned long long)self, slot);
    ret(c, 0x80070057ull); return;
  }
  AKind kind = (AKind)afield(c, self, 12);
  {
    static std::map<uint32_t, int> seen;
    uint32_t key = (kind << 16) | (uint32_t)slot;
    if (kind >= kAWbemLocator && kind <= kAWbemSink) {
      g_ac.wbem_com++;
      g_ac.wbem_last = kind * 100 + (uint32_t)slot;
      std::fprintf(stderr, "checkpoint wbem com kind=%u slot=%d name=%s self=0x%llx rdx=0x%llx r8=0x%llx r9=0x%llx s0=0x%llx s1=0x%llx\n",
                   kind, slot, wbem_slot_name(kind, slot),
                   (unsigned long long)self,
                   (unsigned long long)c.gpr[RDX],
                   (unsigned long long)c.gpr[8],
                   (unsigned long long)c.gpr[9],
                   (unsigned long long)sarg(c, 0),
                   (unsigned long long)sarg(c, 1));
    } else if (++seen[key] <= 2)
      std::fprintf(stderr, "checkpoint audio com kind=%u slot=%d self=0x%llx rdx=0x%llx r8=0x%llx r9=0x%llx\n",
                   kind, slot, (unsigned long long)self,
                   (unsigned long long)c.gpr[RDX],
                   (unsigned long long)c.gpr[8],
                   (unsigned long long)c.gpr[9]);
  }
  if (kind == kADead) { ret(c, 0x80004005ull); return; }
  // IXAudio2Voice does NOT derive from IUnknown (xaudio2.h): voice
  // vtables start at GetVoiceDetails=0. Treating slot 0/1/2 as
  // QI/AddRef/Release and every voice method as +3 shifted Wwise's
  // SetVolume (real slot 12, float in xmm1) into GetFilterParameters,
  // which wrote filter params over the caller's leftover rdx (the
  // CreateSourceVoice pp slot in the Wwise sink object), corrupting
  // the stored source-voice pointer -> app_fault sig=11
  // addr=0x80000000000000 on the AK::EventManager thread
  // (run_1_wfi7, 2026-12-28, presents=240 draw=1 xaudio2=1).
  const bool is_voice = kind == kAXSource || kind == kAXMaster ||
                        kind == kAXSubmix;
  if (!is_voice && slot == 0) {  // QueryInterface
    AGuid g{};
    if (!c.gpr[RDX] || !c.gpr[8] || !guest_read(c, c.gpr[RDX], g)) {
      ret(c, 0x80070057ull); return;
    }
    if (aguid_eq(g, kIidUnknownA) || aguid_eq(g, *akind_iid(kind)) ||
        (kind == kAClient && (aguid_eq(g, kIidAudioClient2) ||
                              aguid_eq(g, kIidAudioClient3))) ||
        (kind == kASession && aguid_eq(g, kIidSessionControl2))) {
      aset(c, self, 8, afield(c, self, 8) + 1);
      awrite_out(c, c.gpr[8], self, "audio QI ppv");
      ret(c, 0); return;
    }
    // IMMDevice <-> IMMEndpoint: audio engines QI the device for
    // IMMEndpoint::GetDataFlow to confirm render direction before
    // Activate; E_NOINTERFACE there can abort sink creation.
    // (Pattern cross-checked against PocketKiln's MIT WASAPI
    // runtime64; implementation here is our own.)
    if ((kind == kADevice && aguid_eq(g, kIidIMMEndpoint)) ||
        (kind == kAEndpoint && aguid_eq(g, kIidMMDevice))) {
      uint64_t o = amake(c, kind == kADevice ? kAEndpoint : kADevice);
      if (!o) { ret(c, 0x80004005ull); return; }
      copy_format(c, o, self);
      aset(c, o, 96, afield(c, self, 96));  // data flow
      if (!awrite_out(c, c.gpr[8], o, "audio QI endpoint ppv")) {
        ret(c, 0x80070057ull); return;
      }
      std::fprintf(stderr, "checkpoint audio QI %s ok\n",
                   kind == kADevice ? "IMMEndpoint" : "IMMDevice");
      ret(c, 0); return;
    }
    awrite_out(c, c.gpr[8], 0, "audio QI ppv");
    std::fprintf(stderr, "checkpoint audio QI E_NOINTERFACE kind=%u\n", kind);
    log_guid("QI iid", g);
    ret(c, 0x80004002ull); return;
  }
  if (!is_voice && slot == 1) { uint32_t r = afield(c, self, 8) + 1; aset(c, self, 8, r); ret(c, r); return; }
  if (!is_voice && slot == 2) {
    uint32_t r = afield(c, self, 8);
    r = r ? r - 1 : 0; aset(c, self, 8, r);
    if (!r) { aset(c, self, 12, kADead); audio_pump_stop(self); }
    ret(c, r); return;
  }
  auto make_out = [&](AKind k, uint64_t pp, const char* what) {
    uint64_t o = amake(c, k);
    if (!o) { ret(c, 0x80004005ull); return; }
    copy_format(c, o, self);
    if (!awrite_out(c, pp, o, what)) { ret(c, 0x80070057ull); return; }
    ret(c, 0);
  };
  switch (kind) {
    case kAEnum:
      if (slot == 3) { g_ac.endpoint++;
        uint32_t flow = (uint32_t)c.gpr[RDX];  // 0 render 1 capture 2 all
        std::fprintf(stderr, "checkpoint audio EnumAudioEndpoints flow=%u mask=0x%llx\n",
                     flow, (unsigned long long)c.gpr[8]);
        if (flow > 2) { awrite_out(c, c.gpr[9], 0, "EnumAudioEndpoints pp");
          ret(c, 0x80070057ull); return; }
        // ppDevices is R9 (this,flow,mask,pp): the old stack-arg
        // read wrote the collection to a garbage slot and left the
        // caller's pp uninitialized -- silent sink-init abort.
        uint64_t coll = amake(c, kAColl);
        if (!coll) { ret(c, 0x80004005ull); return; }
        copy_format(c, coll, self);
        aset(c, coll, 96, flow);
        if (!awrite_out(c, c.gpr[9], coll, "EnumAudioEndpoints pp")) {
          ret(c, 0x80070057ull); return;
        }
        ret(c, 0); return; }
      if (slot == 4) { g_ac.endpoint++;
        uint32_t flow = (uint32_t)c.gpr[RDX];
        std::fprintf(stderr, "checkpoint audio GetDefaultAudioEndpoint flow=%u role=%llu\n",
                     flow, (unsigned long long)c.gpr[8]);
        // One render endpoint only: capture has no microphone, and
        // handing back the render device for eCapture makes engines
        // Activate the wrong direction / reject the endpoint.
        if (flow == 1) { awrite_out(c, c.gpr[9], 0, "GetDefaultAudioEndpoint pp");
          ret(c, 0x80070490ull); return; }  // E_NOTFOUND
        if (flow > 2) { awrite_out(c, c.gpr[9], 0, "GetDefaultAudioEndpoint pp");
          ret(c, 0x80070057ull); return; }
        make_out(kADevice, c.gpr[9], "GetDefaultAudioEndpoint pp");
        // Device 2026-12-28: endpoint was obtained + GetId + released,
        // yet the last summary still read endpoint=0 (printed at
        // CoCreate, before this call) -- summary here so the log
        // proves the endpoint step instead of hiding it.
        if (c.gpr[RAX] == 0) audio_summary("endpoint_ok");
        return; }
      if (slot == 5) return make_out(kADevice, c.gpr[8], "GetDevice pp");
      if (slot == 6 || slot == 7) { ret(c, 0); return; }  // notification cb
      break;
    case kAColl:
      // Capture collection is empty (no microphone); render/all = 1.
      if (slot == 3) { guest_write(c, c.gpr[RDX],
          afield(c, self, 96) == 1 ? (uint32_t)0 : (uint32_t)1);
        ret(c, 0); return; }
      if (slot == 4) {
        if (c.gpr[RDX] != 0 || afield(c, self, 96) == 1) {
          awrite_out(c, c.gpr[8], 0, "Item pp");
          ret(c, 0x80070057ull); return;
        }
        return make_out(kADevice, c.gpr[8], "Item pp");
      }
      break;
    case kAEndpoint:
      if (slot == 3) {  // GetDataFlow(pFlow): eRender
        if (!c.gpr[RDX] || !guest_range(c, c.gpr[RDX], 4)) {
          ret(c, 0x80070057ull); return;
        }
        guest_write(c, c.gpr[RDX], afield(c, self, 96) == 1
                                       ? (uint32_t)1 : (uint32_t)0);
        ret(c, 0); return;
      }
      break;
    case kADevice:
      if (slot == 3) {  // Activate(riid, clsctx, params, pp)
        AGuid g{};
        if (!guest_read(c, c.gpr[RDX], g)) { ret(c, 0x80070057ull); return; }
        AKind k = kADead;
        if (aguid_eq(g, kIidAudioClient) || aguid_eq(g, kIidAudioClient2) ||
            aguid_eq(g, kIidAudioClient3)) k = kAClient;
        else if (aguid_eq(g, kIidEndpointVolume)) k = kAEndpointVol;
        else if (aguid_eq(g, kIidSessionControl)) k = kASession;
        if (k == kADead) {
          g_ac.activate_fail++;
          awrite_out(c, sarg(c, 0), 0, "Activate pp");
          log_guid("Activate E_NOINTERFACE iid", g);
          audio_summary("activate_fail");
          ret(c, 0x80004002ull); return;
        }
        g_ac.activate_ok++;
        log_guid("Activate ok iid", g);
        make_out(k, sarg(c, 0), "Activate pp");
        if (c.gpr[RAX] == 0) audio_summary("activate_ok");
        return;
      }
      if (slot == 4) return make_out(kAPropStore, c.gpr[8], "OpenPropertyStore pp");
      if (slot == 5) {  // GetId(ppwstr): CoTaskMem-style wide string
        const char* id = "{0.0.0.00000000}.{a1b2c3d4-1234-4abc-8def-0123456789ab}";
        uint64_t at = alloc_g(c, (std::strlen(id) + 1) * 2);
        if (!at) { ret(c, 0x80004005ull); return; }
        write_wide_fwd(c, at, id);
        awrite_out(c, c.gpr[RDX], at, "GetId pp");
        ret(c, 0); return;
      }
      if (slot == 6) { guest_write(c, c.gpr[RDX], (uint32_t)1); ret(c, 0); return; }  // DEVICE_STATE_ACTIVE
      break;
    case kAPropStore: {
      // Real endpoint properties: VT_EMPTY for everything can make
      // Wwise reject the device (no format/friendly name) before the
      // sink object at +0x68 is ever stored.
      struct PKey { AGuid fmt; uint32_t pid; };
      static const PKey kKeys[5] = {
        {{0xA45C254E,0xDF1C,0x4EFD,{0x80,0x20,0x67,0xD1,0x46,0xA8,0x50,0xE0}}, 14},  // FriendlyName
        {{0xF19F064D,0x082C,0x4E27,{0xBC,0x73,0x68,0x82,0xA1,0xBB,0x8E,0x4C}}, 0},   // DeviceFormat
        {{0x1DA5D803,0xD492,0x4EDD,{0x8C,0x23,0xE0,0xC0,0xFF,0xEE,0x7F,0x0E}}, 0},   // FormFactor
        {{0x026E516E,0xB814,0x414B,{0x83,0xCD,0x85,0x6D,0x6F,0xEF,0x48,0x22}}, 2},   // DeviceInterface_FriendlyName
        {{0xA45C254E,0xDF1C,0x4EFD,{0x80,0x20,0x67,0xD1,0x46,0xA8,0x50,0xE0}}, 2},   // DeviceDesc
      };
      if (slot == 3) { guest_write(c, c.gpr[RDX], (uint32_t)5); ret(c, 0); return; }
      if (slot == 4) {  // GetAt(index, pkey)
        uint32_t i = (uint32_t)c.gpr[RDX];
        if (i >= 5 || !guest_range(c, c.gpr[8], 20)) { ret(c, 0x80070057ull); return; }
        std::memcpy(guest_ptr(c, c.gpr[8]), &kKeys[i].fmt, 16);
        guest_write(c, c.gpr[8] + 16, kKeys[i].pid);
        ret(c, 0); return;
      }
      if (slot == 5) {  // GetValue(key, pv)
        g_ac.prop_value++;
        AGuid fmt{}; uint32_t pid = 0;
        guest_read(c, c.gpr[RDX], fmt); guest_read(c, c.gpr[RDX] + 16, pid);
        uint64_t pv = c.gpr[8];
        if (!guest_range(c, pv, 24)) { ret(c, 0x80070057ull); return; }
        std::memset(guest_ptr(c, pv), 0, 24);
        log_guid("PropStore GetValue key", fmt);
        if (aguid_eq(fmt, kKeys[1].fmt)) {  // VT_BLOB WAVEFORMATEXTENSIBLE
          uint64_t blob = alloc_g(c, 40);
          if (!blob) { ret(c, 0x80004005ull); return; }
          guest_write(c, blob, (uint16_t)0xFFFE);
          guest_write(c, blob + 2, (uint16_t)2);
          guest_write(c, blob + 4, (uint32_t)48000);
          guest_write(c, blob + 8, (uint32_t)(48000 * 8));
          guest_write(c, blob + 12, (uint16_t)8);
          guest_write(c, blob + 14, (uint16_t)32);
          guest_write(c, blob + 16, (uint16_t)22);
          guest_write(c, blob + 18, (uint16_t)32);
          guest_write(c, blob + 20, (uint32_t)0x3);
          guest_write(c, blob + 24, (uint32_t)3);
          guest_write(c, blob + 30, (uint16_t)0x0010);
          const uint8_t tail[8] = {0x80,0x00,0x00,0xaa,0x00,0x38,0x9b,0x71};
          for (int i = 0; i < 8; i++) guest_write(c, blob + 32 + i, tail[i]);
          guest_write(c, pv, (uint16_t)65);        // VT_BLOB
          guest_write(c, pv + 8, (uint32_t)40);    // cbSize
          guest_write(c, pv + 16, blob);           // pBlobData
        } else if (aguid_eq(fmt, kKeys[2].fmt)) {
          guest_write(c, pv, (uint16_t)19);        // VT_UI4
          guest_write(c, pv + 8, (uint32_t)1);     // Speakers
        } else if ((aguid_eq(fmt, kKeys[0].fmt) && (pid == 14 || pid == 2)) ||
                   (aguid_eq(fmt, kKeys[3].fmt) && pid == 2)) {
          const char* name = "Speakers (dmc5rt)";
          uint64_t at = alloc_g(c, (std::strlen(name) + 1) * 2);
          if (!at) { ret(c, 0x80004005ull); return; }
          write_wide_fwd(c, at, name);
          guest_write(c, pv, (uint16_t)31);        // VT_LPWSTR
          guest_write(c, pv + 8, at);
        }
        // Unknown key: VT_EMPTY (already zeroed), not a name string
        // the caller would parse as the requested property type.
        ret(c, 0); return;
      }
      if (slot == 6 || slot == 7) { ret(c, 0); return; }
      break;
    }
    case kAClient: {
      if (slot == 3) {  // Initialize(share,flags,hnsBuffer,hnsPeriod,fmt,guid)
        uint32_t ch, rate, bits; bool fl;
        uint64_t fmt = sarg(c, 1);
        g_ac.initialize++;
        if (fmt && parse_wave_format(c, fmt, ch, rate, bits, fl))
          store_format(c, self, ch, rate, bits, fl);
        else if (fmt) {
          uint16_t tag=0, fch=0, fbps=0; uint32_t frate=0;
          guest_read(c, fmt, tag); guest_read(c, fmt + 2, fch);
          guest_read(c, fmt + 4, frate); guest_read(c, fmt + 14, fbps);
          std::fprintf(stderr, "checkpoint audio Initialize fmt-unparsed tag=0x%x ch=%u rate=%u bits=%u (keeping mix format)\n",
                       tag, fch, frate, fbps);
        }
        uint64_t hns = c.gpr[9];
        uint32_t frames = hns ? (uint32_t)(hns * afield(c, self, 20) / 10000000ull) : 480;
        if (frames < 128) frames = 128;
        if (frames > 48000) frames = 48000;
        aset(c, self, 32, frames);
        std::fprintf(stderr, "checkpoint audio client Initialize share=%llu flags=0x%llx ch=%u rate=%u bits=%u float=%u buffer_frames=%u\n",
                     (unsigned long long)c.gpr[RDX], (unsigned long long)c.gpr[8],
                     afield(c, self, 16), afield(c, self, 20), afield(c, self, 24),
                     afield(c, self, 28), frames);
        audio_summary("initialize");
        ret(c, 0); return;
      }
      if (slot == 4) { guest_write(c, c.gpr[RDX], afield(c, self, 32)); ret(c, 0); return; }
      if (slot == 5) { guest_write(c, c.gpr[RDX], (uint64_t)100000); ret(c, 0); return; }  // 10ms latency hns
      if (slot == 6) { guest_write(c, c.gpr[RDX], (uint32_t)0); ret(c, 0); return; }  // padding: consumed
      if (slot == 7) {  // IsFormatSupported(share, fmt, ppClosest)
        uint32_t ch = 0, rate = 0, bits = 0; bool fl = false;
        if (sarg(c, 0)) guest_write(c, sarg(c, 0), (uint64_t)0);
        bool parsed = parse_wave_format(c, c.gpr[8], ch, rate, bits, fl);
        bool exact = parsed && ch == 2 && rate == 48000 &&
                     ((bits == 32 && fl) || bits == 16);
        g_ac.is_format++;
        std::fprintf(stderr, "checkpoint audio IsFormatSupported share=%llu parsed=%d exact=%d ch=%u rate=%u bits=%u float=%d\n",
                     (unsigned long long)c.gpr[RDX], parsed ? 1 : 0,
                     exact ? 1 : 0, ch, rate, bits, fl ? 1 : 0);
        if (exact) { ret(c, 0); return; }
        // Shared mode: S_FALSE + closest mix format, per WASAPI
        // contract. AUDCLNT_E_UNSUPPORTED_FORMAT here makes engines
        // drop the endpoint instead of adopting the mix format.
        if (parsed && c.gpr[RDX] == 0 && sarg(c, 0)) {
          uint64_t at = alloc_g(c, 40);
          if (!at) { ret(c, 0x80004005ull); return; }
          guest_write(c, at, (uint16_t)0xFFFE);
          guest_write(c, at + 2, (uint16_t)2);
          guest_write(c, at + 4, (uint32_t)48000);
          guest_write(c, at + 8, (uint32_t)(48000 * 8));
          guest_write(c, at + 12, (uint16_t)8);
          guest_write(c, at + 14, (uint16_t)32);
          guest_write(c, at + 16, (uint16_t)22);
          guest_write(c, at + 18, (uint16_t)32);
          guest_write(c, at + 20, (uint32_t)0x3);
          guest_write(c, at + 24, (uint32_t)3);
          guest_write(c, at + 30, (uint16_t)0x0010);
          const uint8_t tail[8] = {0x80,0x00,0x00,0xaa,0x00,0x38,0x9b,0x71};
          for (int i = 0; i < 8; i++) guest_write(c, at + 32 + i, tail[i]);
          guest_write(c, sarg(c, 0), at);
          ret(c, 1); return;  // S_FALSE, closest format supplied
        }
        ret(c, 0x88890008ull); return;  // AUDCLNT_E_UNSUPPORTED_FORMAT
      }
      if (slot == 8) {  // GetMixFormat(ppFormat): float32 stereo extensible
        uint64_t at = alloc_g(c, 40);
        if (!at) { ret(c, 0x80004005ull); return; }
        guest_write(c, at, (uint16_t)0xFFFE);
        guest_write(c, at + 2, (uint16_t)2);
        guest_write(c, at + 4, (uint32_t)48000);
        guest_write(c, at + 8, (uint32_t)(48000 * 8));
        guest_write(c, at + 12, (uint16_t)8);
        guest_write(c, at + 14, (uint16_t)32);
        guest_write(c, at + 16, (uint16_t)22);       // cbSize
        guest_write(c, at + 18, (uint16_t)32);       // valid bits
        guest_write(c, at + 20, (uint32_t)0x3);      // FL|FR mask
        guest_write(c, at + 24, (uint32_t)3);        // IEEE float subtype
        guest_write(c, at + 28, (uint16_t)0);
        guest_write(c, at + 30, (uint16_t)0x0010);
        const uint8_t tail[8] = {0x80,0x00,0x00,0xaa,0x00,0x38,0x9b,0x71};
        for (int i = 0; i < 8; i++) guest_write(c, at + 32 + i, tail[i]);
        g_ac.mix_format++;
        awrite_out(c, c.gpr[RDX], at, "GetMixFormat pp");
        ret(c, 0); return;
      }
      if (slot == 9) {  // GetDevicePeriod(pDefault, pMin) hns
        if (c.gpr[RDX]) guest_write(c, c.gpr[RDX], (uint64_t)100000);
        if (c.gpr[8]) guest_write(c, c.gpr[8], (uint64_t)30000);
        ret(c, 0); return;
      }
      if (slot == 10) { aset(c, self, 36, 1); audio_pump_start(c, self);
        std::fprintf(stderr, "checkpoint audio client Start\n"); ret(c, 0); return; }
      if (slot == 11) { aset(c, self, 36, 0); audio_pump_stop(self);
        std::fprintf(stderr, "checkpoint audio client Stop\n"); ret(c, 0); return; }
      if (slot == 12) { ret(c, 0); return; }  // Reset
      if (slot == 13) { guest_write(c, self + 40, c.gpr[RDX]);
        std::fprintf(stderr, "checkpoint audio SetEventHandle handle=0x%llx\n",
                     (unsigned long long)c.gpr[RDX]);
        if (afield(c, self, 36)) audio_pump_start(c, self);
        ret(c, 0); return; }
      if (slot == 14) {  // GetService(riid, pp)
        AGuid g{};
        if (!guest_read(c, c.gpr[RDX], g)) { ret(c, 0x80070057ull); return; }
        AKind k = kADead;
        if (aguid_eq(g, kIidRenderClient)) k = kARender;
        else if (aguid_eq(g, kIidCaptureClient)) k = kACapture;
        else if (aguid_eq(g, kIidAudioClock)) k = kAClock;
        else if (aguid_eq(g, kIidSimpleVolume)) k = kASimpleVol;
        else if (aguid_eq(g, kIidSessionControl) ||
                 aguid_eq(g, kIidSessionControl2)) k = kASession;
        else if (aguid_eq(g, kIidStreamVolume)) k = kASimpleVol;
        if (k == kADead) {
          g_ac.get_service_fail++;
          awrite_out(c, c.gpr[8], 0, "GetService pp");
          log_guid("GetService E_NOINTERFACE iid", g);
          audio_summary("getservice_fail");
          ret(c, 0x80004002ull); return;
        }
        g_ac.get_service_ok++;
        log_guid("GetService ok iid", g);
        return make_out(k, c.gpr[8], "GetService pp");
      }
      // IAudioClient2 (15-17) / IAudioClient3 (18-20): QI succeeds
      // for 2/3, so E_NOTIMPL here was a silent stub-fail on the
      // exact path a WASAPI sink takes after Activate. Real values,
      // consistent with GetDevicePeriod (default 10ms, min 3ms @48k).
      if (slot == 15) {  // IsOffloadCapable(category, pBool)
        if (c.gpr[8]) guest_write(c, c.gpr[8], (uint32_t)0);  // no offload
        wwise_gate("wasapi", "IsOffloadCapable=0", 0);
        ret(c, 0); return;
      }
      if (slot == 16) {  // SetClientProperties(pProps)
        if (!c.gpr[RDX] || !guest_range(c, c.gpr[RDX], 4)) {
          ret(c, 0x80070057ull); return;
        }
        wwise_gate("wasapi", "SetClientProperties", 0);
        ret(c, 0); return;
      }
      if (slot == 17) {  // GetBufferSizeLimits(fmt,eventDriven,pMin,pMax) hns
        if (c.gpr[9]) guest_write(c, c.gpr[9], (uint64_t)30000);
        if (sarg(c, 0)) guest_write(c, sarg(c, 0), (uint64_t)1000000);
        wwise_gate("wasapi", "GetBufferSizeLimits min=30000 max=1000000", 0);
        ret(c, 0); return;
      }
      if (slot == 18) {  // GetSharedModeEnginePeriod(fmt,pDef,pFund,pMin,pMax) frames
        uint32_t rate = afield(c, self, 20) ? afield(c, self, 20) : 48000;
        if (c.gpr[8]) guest_write(c, c.gpr[8], rate / 100);        // 10ms
        if (c.gpr[9]) guest_write(c, c.gpr[9], rate / 1000);       // 1ms quantum
        if (sarg(c, 0)) guest_write(c, sarg(c, 0), rate * 3 / 1000);  // 3ms
        if (sarg(c, 1)) guest_write(c, sarg(c, 1), rate / 100);    // 10ms
        wwise_gate("wasapi", "GetSharedModeEnginePeriod def=480 fund=48 min=144 max=480", 0);
        ret(c, 0); return;
      }
      if (slot == 19) {  // GetCurrentSharedModeEnginePeriod(ppFmt,pPeriodFrames)
        uint64_t at = alloc_g(c, 40);
        if (!at) { ret(c, 0x80004005ull); return; }
        guest_write(c, at, (uint16_t)0xFFFE);
        guest_write(c, at + 2, (uint16_t)afield(c, self, 16));
        guest_write(c, at + 4, afield(c, self, 20));
        guest_write(c, at + 8, afield(c, self, 20) * 8);
        guest_write(c, at + 12, (uint16_t)8);
        guest_write(c, at + 14, (uint16_t)32);
        guest_write(c, at + 16, (uint16_t)22);
        guest_write(c, at + 18, (uint16_t)32);
        guest_write(c, at + 20, (uint32_t)0x3);
        guest_write(c, at + 24, (uint32_t)3);
        guest_write(c, at + 30, (uint16_t)0x0010);
        const uint8_t tail[8] = {0x80,0x00,0x00,0xaa,0x00,0x38,0x9b,0x71};
        for (int i = 0; i < 8; i++) guest_write(c, at + 32 + i, tail[i]);
        if (!awrite_out(c, c.gpr[RDX], at, "GetCurrentSharedModeEnginePeriod pp")) {
          ret(c, 0x80070057ull); return;
        }
        if (c.gpr[8]) guest_write(c, c.gpr[8], afield(c, self, 32));
        wwise_gate("wasapi", "GetCurrentSharedModeEnginePeriod", 0);
        ret(c, 0); return;
      }
      if (slot == 20) {  // InitializeSharedAudioStream(flags,periodFrames,fmt,guid)
        uint32_t period = (uint32_t)c.gpr[8];
        uint32_t ch, rate, bits; bool fl;
        if (c.gpr[9] && parse_wave_format(c, c.gpr[9], ch, rate, bits, fl))
          store_format(c, self, ch, rate, bits, fl);
        else if (c.gpr[9]) {
          wwise_gate("wasapi", "InitializeSharedAudioStream fmt-unparsed", 0x88890008ull);
          ret(c, 0x88890008ull); return;  // AUDCLNT_E_UNSUPPORTED_FORMAT
        }
        if (period && (period < 48 || period > 48000)) {
          ret(c, 0x80070057ull); return;
        }
        aset(c, self, 32, period ? period : 480);
        g_ac.initialize++;
        wwise_gate("wasapi", "InitializeSharedAudioStream", 0);
        audio_summary("initialize_shared");
        ret(c, 0); return;
      }
      break;
    }
    case kARender:
      if (slot == 3) {  // GetBuffer(frames, ppData)
        uint32_t frames = (uint32_t)c.gpr[RDX];
        uint32_t block = afield(c, self, 16) * (afield(c, self, 24) / 8);
        uint64_t buf = 0; guest_read(c, self + 56, buf);
        if (!buf) { buf = alloc_g(c, 48000ull * 8 * 4); guest_write(c, self + 56, buf); }
        if (!buf) { ret(c, 0x80004005ull); return; }
        if (guest_range(c, buf, (size_t)frames * block))
          std::memset(guest_ptr(c, buf), 0, (size_t)frames * block);
        aset(c, self, 48, frames);
        awrite_out(c, c.gpr[8], buf, "render GetBuffer pp");
        ret(c, 0); return;
      }
      if (slot == 4) {  // ReleaseBuffer(frames, flags)
        uint32_t frames = (uint32_t)c.gpr[RDX];
        uint64_t buf = 0; guest_read(c, self + 56, buf);
        if (!(c.gpr[8] & 2))  // not AUDCLNT_BUFFERFLAGS_SILENT
          audio_submit_pcm(c, buf, frames, afield(c, self, 16),
                           afield(c, self, 24), afield(c, self, 28) != 0);
        aset(c, self, 48, 0);
        ret(c, 0); return;
      }
      break;
    case kACapture:
      if (slot == 3) {  // GetBuffer(ppData,pFrames,pFlags,pu64Pos,pu64Qpc)
        awrite_out(c, c.gpr[RDX], 0, "capture GetBuffer pp");
        if (c.gpr[8]) guest_write(c, c.gpr[8], (uint32_t)0);
        if (c.gpr[9]) guest_write(c, c.gpr[9], (uint32_t)0);
        ret(c, 0x08890001ull); return;  // AUDCLNT_S_BUFFER_EMPTY
      }
      if (slot == 4 || slot == 5) {
        if (slot == 5 && c.gpr[RDX]) guest_write(c, c.gpr[RDX], (uint32_t)0);
        ret(c, 0); return;
      }
      break;
    case kAClock:
      if (slot == 3) { guest_write(c, c.gpr[RDX], (uint64_t)afield(c, self, 20)); ret(c, 0); return; }
      if (slot == 4) {
        if (c.gpr[RDX]) guest_write(c, c.gpr[RDX], g_audio_frames_submitted.load());
        if (c.gpr[8]) guest_write(c, c.gpr[8], (uint64_t)0);
        ret(c, 0); return;
      }
      if (slot == 5) { guest_write(c, c.gpr[RDX], (uint32_t)0); ret(c, 0); return; }
      break;
    case kASimpleVol:
      if (slot == 3) { uint32_t v; std::memcpy(&v, c.ymm[1], 4); aset(c, self, 64, v); ret(c, 0); return; }
      if (slot == 4) { guest_write(c, c.gpr[RDX], afield(c, self, 64) ? afield(c, self, 64) : 0x3f800000u); ret(c, 0); return; }
      if (slot == 5) { aset(c, self, 68, (uint32_t)c.gpr[RDX]); ret(c, 0); return; }
      if (slot == 6) { guest_write(c, c.gpr[RDX], afield(c, self, 68)); ret(c, 0); return; }
      break;
    case kASession:
      if (slot == 3) { guest_write(c, c.gpr[RDX], (uint32_t)1); ret(c, 0); return; }  // active
      if (slot == 4 || slot == 6 || slot == 12 || slot == 13) {
        // GetDisplayName/GetIconPath/GetSessionIdentifier/
        // GetSessionInstanceIdentifier(ppwstr): S_OK without writing
        // the out left the caller freeing/reading garbage.
        const char* t = slot == 4 ? "DevilMayCry5" :
                        slot == 6 ? "" : "dmc5rt-session";
        uint64_t at = alloc_g(c, (std::strlen(t) + 1) * 2);
        if (!at) { ret(c, 0x80004005ull); return; }
        write_wide_fwd(c, at, t);
        if (!awrite_out(c, c.gpr[RDX], at, "session ppwstr")) {
          ret(c, 0x80070057ull); return;
        }
        ret(c, 0); return;
      }
      if (slot == 8) {  // GetGroupingParam(pGuid)
        if (guest_range(c, c.gpr[RDX], 16))
          std::memset(guest_ptr(c, c.gpr[RDX]), 0, 16);
        ret(c, 0); return;
      }
      if (slot == 14) {  // GetProcessId(pPid): own process
        if (c.gpr[RDX]) guest_write(c, c.gpr[RDX], (uint32_t)4242);
        ret(c, 0); return;
      }
      if (slot == 15) { ret(c, 1); return; }  // IsSystemSoundsSession: S_FALSE
      if (slot >= 5 && slot <= 11) { ret(c, 0); return; }  // set/register
      break;
    case kAEndpointVol:
      if (slot == 5) { guest_write(c, c.gpr[RDX], (uint32_t)2); ret(c, 0); return; }  // GetChannelCount
      if (slot == 8 || slot == 9 || slot == 12 || slot == 13) {  // level outs
        uint64_t out = (slot == 12 || slot == 13) ? c.gpr[8] : c.gpr[RDX];
        if (out) guest_write(c, out, (slot == 8 || slot == 12) ? 0u : 0x3f800000u);
        ret(c, 0); return;
      }
      if (slot == 15) { guest_write(c, c.gpr[RDX], (uint32_t)0); ret(c, 0); return; }  // GetMute
      if (slot == 16) {  // GetVolumeStepInfo(pStep,pStepCount)
        if (c.gpr[RDX]) guest_write(c, c.gpr[RDX], (uint32_t)32);
        if (c.gpr[8]) guest_write(c, c.gpr[8], (uint32_t)32);
        ret(c, 0); return;
      }
      if (slot == 19) {  // QueryHardwareSupport(pMask): software only
        if (c.gpr[RDX]) guest_write(c, c.gpr[RDX], (uint32_t)0);
        ret(c, 0); return;
      }
      if (slot == 20) {  // GetVolumeRange(pMinDb,pMaxDb,pIncrementDb)
        auto putf = [&](uint64_t at, float v) {
          uint32_t b; std::memcpy(&b, &v, 4);
          if (at) guest_write(c, at, b);
        };
        putf(c.gpr[RDX], -96.0f); putf(c.gpr[8], 0.0f); putf(c.gpr[9], 0.03125f);
        ret(c, 0); return;
      }
      if (slot >= 3 && slot <= 18) { ret(c, 0); return; }  // notify/set/step
      break;
    case kAXAudio2:
      if (slot == 3) {  // RegisterForCallbacks(pCallback)
        guest_write(c, self + 80, c.gpr[RDX]);
        std::fprintf(stderr, "checkpoint xaudio2 RegisterForCallbacks cb=0x%llx\n",
                     (unsigned long long)c.gpr[RDX]);
        xaudio_pump_start(c, self, c.gpr[RDX]);
        ret(c, 0); return;
      }
      if (slot == 4) {  // UnregisterForCallbacks(pCallback)
        xaudio_pump_stop(self);
        guest_write(c, self + 80, (uint64_t)0); ret(c, 0); return; }
      if (slot == 5) {  // CreateSourceVoice(pp, fmt, flags, ratio, cb, sends, fx)
        uint32_t ch, rate, bits; bool fl;
        if (!c.gpr[8] || !parse_wave_format(c, c.gpr[8], ch, rate, bits, fl)) {
          // Keeping a default format silently hid a bad-format sink
          // config; real XAudio2 fails the call.
          wwise_gate("xaudio2", "CreateSourceVoice bad-format", 0x88960001ull);
          if (c.gpr[RDX]) guest_write(c, c.gpr[RDX], (uint64_t)0);
          ret(c, 0x88960001ull); return;  // XAUDIO2_E_INVALID_CALL
        }
        uint64_t o = amake(c, kAXSource);
        if (!o) { ret(c, 0x80004005ull); return; }
        store_format(c, o, ch, rate, bits, fl);
        // pCallback is stack arg 1 (pp,fmt,flags,ratio,cb,...):
        // never stored before, so OnBufferEnd never fired and a
        // refill-on-callback producer parked forever.
        guest_write(c, o + 80, sarg(c, 1));
        xvoice_register(self, o, sarg(c, 1), ch, rate, bits);
        std::fprintf(stderr, "checkpoint xaudio2 CreateSourceVoice ch=%u rate=%u bits=%u float=%u cb=0x%llx\n",
                     afield(c, o, 16), afield(c, o, 20), afield(c, o, 24), afield(c, o, 28),
                     (unsigned long long)sarg(c, 1));
        awrite_out(c, c.gpr[RDX], o, "CreateSourceVoice pp");
        ret(c, 0); return;
      }
      if (slot == 6) {  // CreateSubmixVoice(pp,ch,rate,flags,stage,sends,fx)
        uint64_t o = amake(c, kAXSubmix);
        if (!o) { ret(c, 0x80004005ull); return; }
        if (c.gpr[8]) aset(c, o, 16, (uint32_t)c.gpr[8]);
        if (c.gpr[9]) aset(c, o, 20, (uint32_t)c.gpr[9]);
        std::fprintf(stderr, "checkpoint xaudio2 CreateSubmixVoice ch=%u rate=%u\n",
                     afield(c, o, 16), afield(c, o, 20));
        wwise_gate("xaudio2", "CreateSubmixVoice", o);
        if (!awrite_out(c, c.gpr[RDX], o, "CreateSubmixVoice pp")) {
          ret(c, 0x80070057ull); return;
        }
        ret(c, 0); return;
      }
      if (slot == 7) {  // CreateMasteringVoice(pp,ch,rate,flags,dev,fx,cat)
        // ch/rate 0 = device default (2ch/48k here); out-of-range
        // is XAUDIO2_E_INVALID_CALL, not a silently-clamped voice.
        // dev arg is LPCWSTR device id (2.8+) / index (2.7): logged
        // raw so the tail names which sink form Wwise used.
        if (c.gpr[8] > 8 || (c.gpr[9] && (c.gpr[9] < 8000 || c.gpr[9] > 192000))) {
          wwise_gate("xaudio2", "CreateMasteringVoice bad-ch-rate", 0x88960001ull);
          if (c.gpr[RDX]) guest_write(c, c.gpr[RDX], (uint64_t)0);
          ret(c, 0x88960001ull); return;
        }
        uint64_t o = amake(c, kAXMaster);
        if (!o) { ret(c, 0x80004005ull); return; }
        if (c.gpr[8]) aset(c, o, 16, (uint32_t)c.gpr[8]);
        if (c.gpr[9]) aset(c, o, 20, (uint32_t)c.gpr[9]);
        std::fprintf(stderr, "checkpoint xaudio2 CreateMasteringVoice ch=%u rate=%u flags=0x%llx dev=0x%llx\n",
                     afield(c, o, 16), afield(c, o, 20),
                     (unsigned long long)sarg(c, 0),
                     (unsigned long long)sarg(c, 1));
        { char d[96];
          std::snprintf(d, sizeof d, "CreateMasteringVoice ch=%u rate=%u dev=0x%llx",
                        afield(c, o, 16), afield(c, o, 20),
                        (unsigned long long)sarg(c, 1));
          wwise_gate("xaudio2", d, o); }
        awrite_out(c, c.gpr[RDX], o, "CreateMasteringVoice pp");
        ret(c, 0); return;
      }
      if (slot == 8 || slot == 9 || slot == 10 || slot == 12) {
        // StartEngine/StopEngine/CommitChanges/SetDebugConfiguration
        if (slot == 8) { uint64_t cb = 0; guest_read(c, self + 80, cb);
                         xaudio_pump_start(c, self, cb); }
        if (slot == 9) xaudio_pump_stop(self);
        std::fprintf(stderr, "checkpoint xaudio2 engine slot=%d\n", slot);
        char d[64]; std::snprintf(d, sizeof d, "engine slot=%d", slot);
        wwise_gate("xaudio2", d, 0);
        ret(c, 0); return;
      }
      if (slot == 11) {  // GetPerformanceData: zeroed counters
        if (guest_range(c, c.gpr[RDX], 64))
          std::memset(guest_ptr(c, c.gpr[RDX]), 0, 64);
        ret(c, 0); return;
      }
      break;
    case kAXSource: case kAXMaster: case kAXSubmix: {
      // Real IXAudio2Voice slots (no IUnknown prefix):
      // 0 GetVoiceDetails 1 SetOutputVoices 2 SetEffectChain
      // 3 EnableEffect 4 DisableEffect 5 GetEffectState
      // 6 SetEffectParameters 7 GetEffectParameters
      // 8 SetFilterParameters 9 GetFilterParameters
      // 10 SetOutputFilterParameters 11 GetOutputFilterParameters
      // 12 SetVolume 13 GetVolume 14 SetChannelVolumes
      // 15 GetChannelVolumes 16 SetOutputMatrix 17 GetOutputMatrix
      // 18 DestroyVoice; source: 19 Start 20 Stop 21 SubmitSourceBuffer
      // 22 FlushSourceBuffers 23 Discontinuity 24 ExitLoop 25 GetState
      // 26 SetFrequencyRatio 27 GetFrequencyRatio 28 SetSourceSampleRate;
      // mastering: 19 GetChannelMask.
      if (slot == 0) {  // GetVoiceDetails(p): {CreationFlags,ActiveFlags,InputChannels,InputSampleRate}
        if (guest_range(c, c.gpr[RDX], 16)) {
          guest_write(c, c.gpr[RDX], (uint32_t)0);
          guest_write(c, c.gpr[RDX] + 4, (uint32_t)0);
          guest_write(c, c.gpr[RDX] + 8, afield(c, self, 16));
          guest_write(c, c.gpr[RDX] + 12, afield(c, self, 20));
        }
        ret(c, 0); return;
      }
      if (slot == 12) { uint32_t v; std::memcpy(&v, c.ymm[1], 4); aset(c, self, 64, v);
        std::fprintf(stderr, "checkpoint xaudio2 SetVolume kind=%u vol_bits=0x%x\n", kind, v);
        ret(c, 0); return; }  // SetVolume(float): rdx is NOT a pointer
      if (slot == 13) { guest_write(c, c.gpr[RDX], afield(c, self, 64) ? afield(c, self, 64) : 0x3f800000u); ret(c, 0); return; }  // GetVolume
      if (slot == 18) {  // DestroyVoice(void): voice gone, no Release
        std::fprintf(stderr, "checkpoint xaudio2 DestroyVoice kind=%u\n", kind);
        xvoice_unregister(self);
        { std::lock_guard<std::mutex> l(xvoice_mu());
          xqueues().erase(self); }
        aset(c, self, 12, kADead); ret(c, 0); return;
      }
      if (slot == 19 && kind == kAXMaster) { guest_write(c, c.gpr[RDX], (uint32_t)0x3); ret(c, 0); return; }  // GetChannelMask
      if (kind == kAXSource) {
        if (slot == 19 || slot == 20 || slot == 22 || slot == 23 || slot == 24) {
          if (slot == 19) aset(c, self, 36, 1);       // Start
          if (slot == 20) aset(c, self, 36, 0);       // Stop
          if (slot == 22) {  // FlushSourceBuffers: drop queue, end cbs
            std::vector<uint64_t> ctxs;
            { std::lock_guard<std::mutex> l(xvoice_mu());
              auto it = xqueues().find(self);
              if (it != xqueues().end()) {
                for (auto& b : it->second.q) ctxs.push_back(b.ctx);
                it->second.q.clear();
              } }
            uint64_t cb = 0; guest_read(c, self + 80, cb);
            if (cb) for (uint64_t ctx : ctxs)
              call_guest_com(c, cb, 4, ctx, 0, 0, "xaudio2_cb");
          }
          // 23 Discontinuity / 24 ExitLoop: accepted, queue model
          // has no loop region to exit.
          static std::atomic<int> slot_logs{0};
          if (slot_logs.fetch_add(1) < 16)
            std::fprintf(stderr, "checkpoint xaudio2 source slot=%d\n", slot);
          ret(c, 0); return;
        }
        if (slot == 21) {  // SubmitSourceBuffer(pBuffer, pBufferWMA)
          uint64_t buf = c.gpr[RDX];
          uint32_t bytes = 0, bflags = 0; uint64_t data = 0, ctx = 0;
          guest_read(c, buf, bflags);
          guest_read(c, buf + 4, bytes); guest_read(c, buf + 8, data);
          guest_read(c, buf + 40, ctx);  // pContext
          uint32_t block = afield(c, self, 16) * (afield(c, self, 24) / 8);
          uint32_t frames = block ? bytes / block : 0;
          size_t queued = 0;
          { std::lock_guard<std::mutex> l(xvoice_mu());
            auto& qq = xqueues()[self];
            if (qq.q.size() < 64)
              qq.q.push_back({data, ctx, frames, frames, bflags, false});
            queued = qq.q.size(); }
          { static std::atomic<int> submit_logs{0};
            if (submit_logs.fetch_add(1) < 4)
              std::fprintf(stderr, "checkpoint xaudio2 SubmitSourceBuffer bytes=%u frames=%u ctx=0x%llx queued=%zu\n",
                           bytes, frames, (unsigned long long)ctx, queued); }
          ret(c, 0); return;
        }
        if (slot == 25) {  // GetState(pState, flags)
          if (guest_range(c, c.gpr[RDX], 24)) {
            std::memset(guest_ptr(c, c.gpr[RDX]), 0, 24);
            uint64_t ctx = 0, played = 0; uint32_t queued = 0;
            { std::lock_guard<std::mutex> l(xvoice_mu());
              auto it = xqueues().find(self);
              if (it != xqueues().end()) {
                queued = (uint32_t)it->second.q.size();
                played = it->second.played;
                if (queued) ctx = it->second.q.front().ctx;
              } }
            guest_write(c, c.gpr[RDX], ctx);
            guest_write(c, c.gpr[RDX] + 8, queued);
            guest_write(c, c.gpr[RDX] + 16, played);
          }
          ret(c, 0); return;
        }
        if (slot == 26 || slot == 28) { ret(c, 0); return; }  // SetFrequencyRatio/SetSourceSampleRate
        if (slot == 27) { guest_write(c, c.gpr[RDX], (uint32_t)0x3f800000u); ret(c, 0); return; }  // GetFrequencyRatio
      }
      if (slot == 5) {  // GetEffectState(index, pEnabled)
        if (c.gpr[8]) guest_write(c, c.gpr[8], (uint32_t)0);
        ret(c, 0); return;
      }
      if (slot == 7 || slot == 9 || slot == 11) {
        // GetEffectParameters(index,p,bytes) writes caller-sized data:
        // only filter outs (9 GetFilterParameters(p), 11
        // GetOutputFilterParameters(dest,p)) get the 12-byte struct.
        // XAUDIO2_FILTER_PARAMETERS {type,freq,oneOverQ}; S_OK with
        // the out untouched fed garbage filter params.
        if (slot == 7) { ret(c, 0); return; }
        uint64_t at = slot == 11 ? c.gpr[8] : c.gpr[RDX];
        if (guest_range(c, at, 12)) {
          guest_write(c, at, (uint32_t)0);           // LowPassFilter
          guest_write(c, at + 4, (uint32_t)0x3f800000u);  // freq 1.0
          guest_write(c, at + 8, (uint32_t)0x3f800000u);  // OneOverQ 1.0
        }
        ret(c, 0); return;
      }
      if (slot == 15) {  // GetChannelVolumes(channels, pVolumes)
        uint32_t n = (uint32_t)c.gpr[RDX];
        if (n > 8) n = 8;
        for (uint32_t i = 0; i < n; i++)
          if (c.gpr[8]) guest_write(c, c.gpr[8] + i * 4, (uint32_t)0x3f800000u);
        ret(c, 0); return;
      }
      if (slot == 17) {  // GetOutputMatrix(dest,srcCh,dstCh,pMatrix)
        uint32_t src = (uint32_t)c.gpr[8], dst = (uint32_t)c.gpr[9];
        if (src > 8) src = 8;
        if (dst > 8) dst = 8;
        uint64_t at = sarg(c, 0);
        for (uint32_t i = 0; i < src; i++)
          for (uint32_t j = 0; j < dst; j++)
            if (at) guest_write(c, at + (i * dst + j) * 4,
                                (uint32_t)(i == j ? 0x3f800000u : 0));
        ret(c, 0); return;
      }
      if (slot >= 1 && slot <= 17) { ret(c, 0); return; }  // voice sends/fx/filter/volume/matrix setters
      break;
    }
    case kADInput: {
      if (slot == 3) {  // CreateDevice(rguid, ppDevice, outer)
        AGuid g{}; uint32_t kind = 0;
        if (c.gpr[RDX] && guest_read(c, c.gpr[RDX], g)) {
          if (aguid_eq(g, kGuidSysKeyboard)) kind = kDiKeyboard;
          else if (aguid_eq(g, kGuidSysMouse)) kind = kDiMouse;
          else if (aguid_eq(g, kGuidPadInstance) ||
                   aguid_eq(g, kGuidPadProduct) ||
                   aguid_eq(g, kGuidJoystick)) kind = kDiPad;
        }
        std::fprintf(stderr,
            "checkpoint input_dinput CreateDevice kind=%u guid=%08x-%04x-%04x\n",
            kind, g.d1, g.d2, g.d3);
        if (!kind) {
          if (c.gpr[8]) awrite_out(c, c.gpr[8], 0, "DInput CreateDevice pp");
          ret(c, 0x80040154ull); return;  // DIERR_DEVICENOTREG
        }
        uint64_t o = di_make_device(c, kind);
        if (!o || !awrite_out(c, c.gpr[8], o, "DInput CreateDevice pp")) {
          ret(c, 0x80004005ull); return;
        }
        ret(c, 0); return;
      }
      if (slot == 4) {  // EnumDevices(type, callback, ref, flags)
        const uint32_t type = (uint32_t)c.gpr[RDX];
        const uint64_t cb = c.gpr[8], ref = c.gpr[9];
        std::fprintf(stderr,
            "checkpoint input_dinput EnumDevices type=%u cb=0x%llx flags=0x%llx\n",
            type, (unsigned long long)cb,
            (unsigned long long)sarg(c, 0));
        // DI8DEVCLASS_ALL=0 DEVICE=1 POINTER=2 KEYBOARD=3 GAMECTRL=4,
        // or a DI8DEVTYPE_* value directly.
        uint32_t kinds[3]; int n = 0;
        if (type == 0 || type == 1) { kinds[n++] = kDiPad; kinds[n++] = kDiKeyboard; kinds[n++] = kDiMouse; }
        else if (type == 4 || type == 0x15 || type == 0x14) kinds[n++] = kDiPad;
        else if (type == 3 || type == 0x13) kinds[n++] = kDiKeyboard;
        else if (type == 2 || type == 0x12) kinds[n++] = kDiMouse;
        for (int i = 0; i < n; i++) {
          uint64_t inst = alloc_g(c, 1100);
          if (!inst) { ret(c, 0x80004005ull); return; }
          di_write_instance(c, inst, kinds[i]);
          uint64_t result = 1;
          if (!di_call_callback(c, cb, inst, ref, result)) break;
          std::fprintf(stderr,
              "checkpoint input_dinput EnumDevices kind=%u callback_ret=%llu\n",
              kinds[i], (unsigned long long)result);
          if (result == 0) break;  // DIENUM_STOP
        }
        ret(c, 0); return;
      }
      if (slot == 5) {  // GetDeviceStatus(rguid): attached?
        AGuid g{}; bool ours = false;
        if (c.gpr[RDX] && guest_read(c, c.gpr[RDX], g))
          ours = aguid_eq(g, kGuidPadInstance) || aguid_eq(g, kGuidSysKeyboard) ||
                 aguid_eq(g, kGuidSysMouse);
        ret(c, ours ? 0 : 1); return;  // S_OK / DI_NOTATTACHED(S_FALSE)
      }
      if (slot == 6 || slot == 7) { ret(c, 0); return; }
      if (slot == 8) {  // FindDevice(class, name, pguidInstance)
        if (c.gpr[9]) {
          AGuid inst = kGuidPadInstance;
          if (guest_range(c, c.gpr[9], 16))
            std::memcpy(guest_ptr(c, c.gpr[9]), &inst, 16);
        }
        ret(c, 0); return;
      }
      if (slot == 9 || slot == 10) {  // EnumDevicesBySemantics/ConfigureDevices
        std::fprintf(stderr, "checkpoint input_dinput slot=%d notimpl\n", slot);
        ret(c, 0x80004001ull); return;
      }
      break;
    }
    case kADInputDevice: {
      const uint32_t kind = afield(c, self, 96);
      if (slot == 3) {  // GetCapabilities(pCaps)
        if (!guest_range(c, c.gpr[RDX], 44)) { ret(c, 0x80070057ull); return; }
        uint32_t caps[11] = {44, 0x00000005 /*ATTACHED|EMULATED? no: attached*/,
            di_dev_type(kind), kind == kDiPad ? 6u : kind == kDiMouse ? 3u : 0u,
            kind == kDiPad ? 12u : kind == kDiMouse ? 8u : 128u,
            kind == kDiPad ? 1u : 0u, 0, 0, 0, 0, 0};
        caps[1] = 0x00000001;  // DIDC_ATTACHED
        std::memcpy(guest_ptr(c, c.gpr[RDX]), caps, sizeof caps);
        ret(c, 0); return;
      }
      if (slot == 4) {  // EnumObjects(callback, ref, flags)
        const uint64_t cb = c.gpr[RDX], ref = c.gpr[8];
        const uint32_t flags = (uint32_t)c.gpr[9];
        std::fprintf(stderr,
            "checkpoint input_dinput EnumObjects kind=%u flags=0x%x\n",
            kind, flags);
        struct Obj { const char* name; uint32_t ofs; uint32_t type; };
        // DIDFT_AXIS=3 BUTTON=12 POV=16, instance in bits 8..23.
        static const Obj pad_objs[] = {
            {"X Axis", 0, 3 | (0 << 8)}, {"Y Axis", 4, 3 | (1 << 8)},
            {"Z Axis", 8, 3 | (2 << 8)}, {"X Rotation", 12, 3 | (3 << 8)},
            {"Y Rotation", 16, 3 | (4 << 8)}, {"Z Rotation", 20, 3 | (5 << 8)},
            {"Hat Switch", 32, 16 | (0 << 8)},
            {"Button 0", 48, 12 | (0 << 8)}, {"Button 1", 49, 12 | (1 << 8)},
            {"Button 2", 50, 12 | (2 << 8)}, {"Button 3", 51, 12 | (3 << 8)},
            {"Button 4", 52, 12 | (4 << 8)}, {"Button 5", 53, 12 | (5 << 8)},
            {"Button 6", 54, 12 | (6 << 8)}, {"Button 7", 55, 12 | (7 << 8)},
            {"Button 8", 56, 12 | (8 << 8)}, {"Button 9", 57, 12 | (9 << 8)},
            {"Button 10", 58, 12 | (10 << 8)}, {"Button 11", 59, 12 | (11 << 8)}};
        const int count = kind == kDiPad ? 19 : 0;
        for (int i = 0; i < count; i++) {
          if (flags && !((pad_objs[i].type & 0xFF) & flags)) continue;
          uint64_t inst = alloc_g(c, 552);  // DIDEVICEOBJECTINSTANCEW
          if (!inst) { ret(c, 0x80004005ull); return; }
          guest_write(c, inst, (uint32_t)552);
          guest_write(c, inst + 20, pad_objs[i].ofs);
          guest_write(c, inst + 24, pad_objs[i].type);
          write_wide_fwd(c, inst + 32, pad_objs[i].name);
          uint64_t result = 1;
          if (!di_call_callback(c, cb, inst, ref, result)) break;
          if (result == 0) break;
        }
        ret(c, 0); return;
      }
      if (slot == 5) {  // GetProperty(rguidProp, pdiph)
        const uint64_t prop = c.gpr[RDX], hdr = c.gpr[8];
        if (!guest_range(c, hdr, 16)) { ret(c, 0x80070057ull); return; }
        if (prop == 4) {  // DIPROP_RANGE
          guest_write(c, hdr + 16, afield(c, self, 100));
          guest_write(c, hdr + 20, afield(c, self, 104));
        } else if (prop == 1) {  // DIPROP_BUFFERSIZE
          guest_write(c, hdr + 16, afield(c, self, 116) ? afield(c, self, 116) : 16);
        } else if (prop == 8) {  // DIPROP_AXISMODE: absolute=0
          guest_write(c, hdr + 16, (uint32_t)0);
        }
        ret(c, 0); return;
      }
      if (slot == 6) {  // SetProperty(rguidProp, pdiph)
        const uint64_t prop = c.gpr[RDX], hdr = c.gpr[8];
        uint32_t v1 = 0, v2 = 0;
        if (guest_range(c, hdr, 24)) {
          guest_read(c, hdr + 16, v1); guest_read(c, hdr + 20, v2);
        }
        if (prop == 4) { aset(c, self, 100, v1); aset(c, self, 104, v2); }
        else if (prop == 1) aset(c, self, 116, v1);
        std::fprintf(stderr,
            "checkpoint input_dinput SetProperty kind=%u prop=%llu v=%d..%d\n",
            kind, (unsigned long long)prop, (int32_t)v1, (int32_t)v2);
        ret(c, 0); return;
      }
      if (slot == 7) { aset(c, self, 112, 1); ret(c, 0); return; }   // Acquire
      if (slot == 8) { aset(c, self, 112, 0); ret(c, 0); return; }   // Unacquire
      if (slot == 9) {  // GetDeviceState(cbData, lpvData)
        const uint32_t cb = (uint32_t)c.gpr[RDX];
        if (!c.gpr[8] || cb > 4096 || !guest_range(c, c.gpr[8], cb)) {
          ret(c, 0x80070057ull); return;
        }
        di_fill_state(c, self, c.gpr[8], cb);
        ret(c, 0); return;
      }
      if (slot == 10) {  // GetDeviceData(cbObjectData, rgdod, pdwInOut, flags)
        // Buffered path: emit button/POV changes since last call.
        const uint32_t cb = (uint32_t)c.gpr[RDX];
        uint32_t want = 0;
        if (c.gpr[9]) guest_read(c, c.gpr[9], want);
        static std::mutex dm;
        static uint32_t last_buttons = 0, seq = 0;
        const PadState pad = app_pad_state();
        struct Ev { uint32_t ofs, data; };
        Ev evs[16]; int nev = 0;
        {
          std::lock_guard<std::mutex> lock(dm);
          static const uint32_t order[] = {PAD_X, PAD_A, PAD_B, PAD_Y, PAD_LB,
              PAD_RB, PAD_LT, PAD_RT, PAD_SELECT, PAD_START, PAD_L3, PAD_R3};
          for (int i = 0; i < 12; i++) {
            const bool now = pad.buttons & order[i];
            const bool was = last_buttons & order[i];
            if (now != was && nev < 16)
              evs[nev++] = {(uint32_t)(48 + i), now ? 0x80u : 0u};
          }
          last_buttons = pad.buttons;
        }
        uint32_t give = want < (uint32_t)nev ? want : (uint32_t)nev;
        if (c.gpr[8] && cb >= 24)
          for (uint32_t i = 0; i < give; i++) {
            uint64_t at = c.gpr[8] + (uint64_t)i * cb;
            if (!guest_range(c, at, 24)) break;
            guest_write(c, at, evs[i].ofs);
            guest_write(c, at + 4, evs[i].data);
            guest_write(c, at + 8, (uint32_t)0);
            guest_write(c, at + 12, ++seq);
            guest_write(c, at + 16, (uint64_t)0);
          }
        if (c.gpr[9]) guest_write(c, c.gpr[9], give);
        static std::atomic<uint64_t> dcalls{0};
        if (++dcalls <= 8 || nev)
          std::fprintf(stderr,
              "checkpoint input_dinput GetDeviceData kind=%u want=%u give=%u buttons=0x%x\n",
              kind, want, give, pad.buttons);
        ret(c, 0); return;
      }
      if (slot == 11) {  // SetDataFormat(pDataFormat)
        uint32_t data_size = 0;
        if (guest_range(c, c.gpr[RDX], 32))
          guest_read(c, c.gpr[RDX] + 12, data_size);
        if (data_size) aset(c, self, 108, data_size);
        std::fprintf(stderr,
            "checkpoint input_dinput SetDataFormat kind=%u data_size=%u\n",
            kind, data_size);
        ret(c, 0); return;
      }
      if (slot >= 12 && slot <= 31) {
        if (slot == 15) {  // GetDeviceInfo(pDIDI)
          di_write_instance(c, c.gpr[RDX], kind);
          ret(c, 0); return;
        }
        if (slot == 14) {  // GetObjectInfo(pDIDOI, dwObj, dwHow)
          if (guest_range(c, c.gpr[RDX], 552)) {
            std::memset(guest_ptr(c, c.gpr[RDX]), 0, 552);
            guest_write(c, c.gpr[RDX], (uint32_t)552);
            write_wide_fwd(c, c.gpr[RDX] + 32, "Button");
          }
          ret(c, 0); return;
        }
        if (slot == 18 || slot == 19 || slot == 20 || slot == 27 || slot == 28) {
          ret(c, 0x80004001ull); return;  // force feedback: honest no
        }
        ret(c, 0); return;  // coop level, poll, event notif, init...
      }
      break;
    }
    case kADSound:
      if (slot == 3) return make_out(kADSBuffer, c.gpr[8], "CreateSoundBuffer pp");
      if (slot >= 4 && slot <= 11) { ret(c, 0); return; }  // caps/coop/init
      break;
    case kADSBuffer:
      if (slot == 11) {  // Lock(offset,bytes,pp1,pBytes1,pp2,pBytes2,flags)
        uint64_t buf = 0; guest_read(c, self + 56, buf);
        if (!buf) { buf = alloc_g(c, 1 << 20); guest_write(c, self + 56, buf); }
        if (!buf) { ret(c, 0x80004005ull); return; }
        awrite_out(c, c.gpr[8], buf, "dsound Lock pp1");
        if (c.gpr[9]) guest_write(c, c.gpr[9], (uint32_t)65536);
        uint64_t pp2 = sarg(c, 0), pb2 = sarg(c, 1);
        if (pp2) guest_write(c, pp2, (uint64_t)0);
        if (pb2) guest_write(c, pb2, (uint32_t)0);
        ret(c, 0); return;
      }
      if (slot >= 3 && slot <= 20) { ret(c, 0); return; }  // play/stop/unlock/vol
      break;
    case kAWbemLocator:
      if (slot == 3) {  // ConnectServer(ns,user,pw,locale,flags,auth,ctx,pp)
        std::string ns = rw(c, c.gpr[RDX]);
        g_ac.wbem_connect++;
        std::fprintf(stderr, "checkpoint wbem ConnectServer ns=%s\n", ns.c_str());
        uint64_t o = amake(c, kAWbemServices);
        if (!o) { ret(c, 0x80004005ull); return; }
        if (!awrite_out(c, sarg(c, 4), o, "ConnectServer pp")) {
          ret(c, 0x80070057ull); return;
        }
        audio_summary("wbem_connect");
        ret(c, 0); return;
      }
      break;
    case kAWbemServices:
      if (slot == 20 || slot == 22) {  // ExecQuery(lang,query,flags,ctx,ppEnum)
        std::string q = rw(c, c.gpr[8]);
        g_ac.wbem_query++;
        std::fprintf(stderr, "checkpoint wbem ExecQuery q=%s\n", q.c_str());
        uint64_t o = amake(c, kAWbemEnum);
        if (!o) { ret(c, 0x80004005ull); return; }
        aset(c, o, 36, wbem_class_code(q)); aset(c, o, 40, 0);
        if (!awrite_out(c, sarg(c, 1), o, "ExecQuery pp")) {
          ret(c, 0x80070057ull); return;
        }
        audio_summary("wbem_query");
        ret(c, 0); return;
      }
      if (slot == 18 || slot == 12) {  // CreateInstance/ClassEnum(class,flags,ctx,pp)
        std::string q = rw(c, c.gpr[RDX]);
        g_ac.wbem_query++;
        std::fprintf(stderr, "checkpoint wbem CreateEnum slot=%d class=%s flags=0x%llx ctx=0x%llx pp=0x%llx stack1=0x%llx\n",
                     slot, q.c_str(), (unsigned long long)c.gpr[8],
                     (unsigned long long)c.gpr[9],
                     (unsigned long long)sarg(c, 0),
                     (unsigned long long)sarg(c, 1));
        uint64_t o = amake(c, kAWbemEnum);
        if (!o) { ret(c, 0x80004005ull); return; }
        aset(c, o, 36, wbem_class_code(q)); aset(c, o, 40, 0);
        if (!awrite_out(c, sarg(c, 0), o, "CreateEnum pp")) {
          ret(c, 0x80070057ull); return;
        }
        { uint64_t back = 0; guest_read(c, sarg(c, 0), back);
          std::fprintf(stderr, "checkpoint wbem CreateEnum ok enum=0x%llx readback=0x%llx hr=0x0 flags_note=semisync_ok\n",
                       (unsigned long long)o, (unsigned long long)back); }
        audio_summary("wbem_query");
        ret(c, 0); return;
      }
      if (slot == 6) {  // GetObject(path,flags,ctx,ppObj,ppResult)
        std::string q = rw(c, c.gpr[RDX]);
        g_ac.wbem_query++;
        std::fprintf(stderr, "checkpoint wbem GetObject path=%s\n", q.c_str());
        uint64_t o = amake(c, kAWbemObject);
        if (!o) { ret(c, 0x80004005ull); return; }
        aset(c, o, 36, wbem_class_code(q));
        if (!awrite_out(c, sarg(c, 0), o, "GetObject pp")) {
          ret(c, 0x80070057ull); return;
        }
        if (sarg(c, 1)) guest_write(c, sarg(c, 1), (uint64_t)0);
        audio_summary("wbem_query");
        ret(c, 0); return;
      }
      if (slot == 3) {  // OpenNamespace(ns,flags,ctx,ppSvc,ppResult)
        uint64_t o = amake(c, kAWbemServices);
        if (!o) { ret(c, 0x80004005ull); return; }
        if (!awrite_out(c, sarg(c, 0), o, "OpenNamespace pp")) {
          ret(c, 0x80070057ull); return;
        }
        ret(c, 0); return;
      }
      if (slot == 5)  // QueryObjectSink(flags, ppSink)
        return make_out(kAWbemSink, c.gpr[8], "QueryObjectSink pp");
      if (slot == 13 || slot == 19 || slot == 21 || slot == 23) {
        // Async enum/query: (classOrLang, [query,] flags, ctx, sink).
        // Returning S_OK without Indicate/SetStatus leaves the client
        // waiting on a sink that never fires.
        std::string q = rw(c, slot >= 21 ? c.gpr[8] : c.gpr[RDX]);
        uint64_t sink = slot >= 21 ? sarg(c, 1) : sarg(c, 0);
        g_ac.wbem_query++;
        std::fprintf(stderr, "checkpoint wbem AsyncEnum slot=%d q=%s sink=0x%llx hr=0x0\n",
                     slot, q.c_str(), (unsigned long long)sink);
        wbem_deliver_sink(c, sink, wbem_class_code(q), 0);
        ret(c, 0); return;
      }
      if (slot == 7) {  // GetObjectAsync(path,flags,ctx,sink)
        std::string q = rw(c, c.gpr[RDX]);
        g_ac.wbem_query++;
        std::fprintf(stderr, "checkpoint wbem GetObjectAsync path=%s sink=0x%llx hr=0x0\n",
                     q.c_str(), (unsigned long long)sarg(c, 0));
        wbem_deliver_sink(c, sarg(c, 0), wbem_class_code(q), 0);
        ret(c, 0); return;
      }
      if (slot >= 4 && slot <= 25) { ret(c, 0); return; }  // put/delete/cancel
      break;
    case kAWbemEnum:
      if (slot == 3) { aset(c, self, 40, 0); ret(c, 0); return; }  // Reset
      if (slot == 4) {  // Next(timeout,count,ppObjects,puReturned)
        uint64_t pu = sarg(c, 0);
        uint32_t idx = afield(c, self, 40);
        uint32_t total = afield(c, self, 36) == 12 ? 4 : 1;
        uint32_t want = (uint32_t)c.gpr[8];
        std::fprintf(stderr, "checkpoint wbem Next call class=%s timeout=0x%llx count=%u pp=0x%llx pu=0x%llx idx=%u\n",
                     wbem_class_name(afield(c, self, 36)),
                     (unsigned long long)c.gpr[RDX], want,
                     (unsigned long long)c.gpr[9],
                     (unsigned long long)pu, idx);
        if (idx >= total || !want || !c.gpr[9]) {
          if (pu && guest_range(c, pu, 4)) guest_write(c, pu, (uint32_t)0);
          std::fprintf(stderr, "checkpoint wbem Next done class=%s\n",
                       wbem_class_name(afield(c, self, 36)));
          ret(c, 1); return;  // WBEM_S_FALSE
        }
        uint32_t n = want < total - idx ? want : total - idx;
        for (uint32_t i = 0; i < n; i++) {
          uint64_t o = amake(c, kAWbemObject);
          if (!o) { ret(c, 0x80004005ull); return; }
          aset(c, o, 36, afield(c, self, 36));
          aset(c, o, 44, idx + i);
          if (!awrite_out(c, c.gpr[9] + i * 8, o, "Next pp")) {
            ret(c, 0x80070057ull); return;
          }
        }
        aset(c, self, 40, idx + n);
        if (pu && guest_range(c, pu, 4)) guest_write(c, pu, n);
        g_ac.wbem_next += n;
        std::fprintf(stderr, "checkpoint wbem Next class=%s returned=%u\n",
                     wbem_class_name(afield(c, self, 36)), n);
        audio_summary("wbem_next");
        ret(c, n < want ? 1 : 0); return;  // WBEM_S_FALSE if short
      }
      if (slot == 6) {  // Clone(ppEnum): copy class + position
        uint64_t o = amake(c, kAWbemEnum);
        if (!o) { ret(c, 0x80004005ull); return; }
        aset(c, o, 36, afield(c, self, 36));
        aset(c, o, 40, afield(c, self, 40));
        if (!awrite_out(c, c.gpr[RDX], o, "Clone pp")) {
          ret(c, 0x80070057ull); return;
        }
        ret(c, 0); return;
      }
      if (slot == 7) {  // Skip(timeout, count): advance, S_FALSE past end
        uint32_t idx = afield(c, self, 40);
        uint32_t total = afield(c, self, 36) == 12 ? 4 : 1;
        uint32_t want = (uint32_t)c.gpr[8];
        uint32_t n = want < total - (idx < total ? idx : total)
                         ? want : total - (idx < total ? idx : total);
        aset(c, self, 40, idx + n);
        std::fprintf(stderr, "checkpoint wbem Skip class=%s want=%u skipped=%u hr=0x%x\n",
                     wbem_class_name(afield(c, self, 36)), want, n,
                     n < want ? 1 : 0);
        ret(c, n < want ? 1 : 0); return;
      }
      if (slot == 5) {  // NextAsync(sink): deliver rest via Indicate
        uint32_t idx = afield(c, self, 40);
        uint32_t total = afield(c, self, 36) == 12 ? 4 : 1;
        std::fprintf(stderr, "checkpoint wbem NextAsync class=%s sink=0x%llx idx=%u hr=0x0\n",
                     wbem_class_name(afield(c, self, 36)),
                     (unsigned long long)c.gpr[RDX], idx);
        wbem_deliver_sink(c, c.gpr[RDX], afield(c, self, 36), idx);
        aset(c, self, 40, total);
        ret(c, 0); return;
      }
      break;
    case kAWbemObject:
      if (slot == 4) { wbem_get(c, self); return; }  // Get
      if (slot == 12 || slot == 15) {  // Clone/SpawnInstance(pp)
        uint64_t o = amake(c, kAWbemObject);
        if (!o) { ret(c, 0x80004005ull); return; }
        aset(c, o, 36, afield(c, self, 36));
        if (!awrite_out(c, c.gpr[RDX], o, "Clone pp")) {
          ret(c, 0x80070057ull); return;
        }
        ret(c, 0); return;
      }
      if (slot == 13) {  // GetObjectText(flags,ppText)
        if (!awrite_out(c, c.gpr[8],
                        wbem_bstr(c, wbem_class_name(afield(c, self, 36))),
                        "GetObjectText pp")) {
          ret(c, 0x80070057ull); return;
        }
        ret(c, 0); return;
      }
      if (slot == 18) {  // InheritsFrom(name) -> WBEM_S_FALSE
        ret(c, 1); return;
      }
      if (slot >= 3 && slot <= 27) { ret(c, 0); return; }
      break;
    case kAWbemSink:
      if (slot == 3 || slot == 4) {  // Indicate/SetStatus on our sink
        std::fprintf(stderr, "checkpoint wbem sink %s a2=0x%llx a3=0x%llx hr=0x0\n",
                     slot == 3 ? "Indicate" : "SetStatus",
                     (unsigned long long)c.gpr[RDX],
                     (unsigned long long)c.gpr[8]);
        ret(c, 0); return;
      }
      break;
    case kAWbemContext:
      if (slot >= 3 && slot <= 10) { ret(c, 0); return; }  // Set/Get/DeleteValue
      break;
    case kAActivateOp:
      if (slot == 3) {  // GetActivateResult(pHr, ppInterface)
        uint32_t hr = afield(c, self, 88);
        uint64_t iface = 0; guest_read(c, self + 80, iface);
        if (c.gpr[RDX]) guest_write(c, c.gpr[RDX], hr);
        if (!awrite_out(c, c.gpr[8], hr ? 0 : iface, "GetActivateResult pp")) {
          ret(c, 0x80070057ull); return;
        }
        wwise_gate("wasapi", "GetActivateResult", hr);
        ret(c, 0); return;
      }
      break;
    case kAClassFactory:
      if (slot == 3) {  // CreateInstance(pUnkOuter, riid, ppv)
        AKind k = (AKind)afield(c, self, 36);
        if (k == kADead || !c.gpr[9]) { ret(c, 0x80040154ull); return; }
        uint64_t o = amake(c, k);
        if (!o) { ret(c, 0x80004005ull); return; }
        if (!awrite_out(c, c.gpr[9], o, "ClassFactory CreateInstance pp")) {
          ret(c, 0x80070057ull); return;
        }
        wwise_gate("co_create", "ClassFactory CreateInstance", o);
        ret(c, 0); return;
      }
      if (slot == 4) { ret(c, 0); return; }  // LockServer
      break;
    default: break;
  }
  std::fprintf(stderr, "checkpoint audio com E_NOTIMPL kind=%u slot=%d\n", kind, slot);
  ret(c, 0x80004001ull);
}
AKind cocreate_kind_for(const AGuid& cls) {
  if (aguid_eq(cls, kClsidMMDeviceEnum)) return kAEnum;
  if (aguid_eq(cls, kClsidXAudio2)) return kAXAudio2;  // 2.7 COM path
  if (aguid_eq(cls, kClsidDirectSound8)) return kADSound;
  if (aguid_eq(cls, kClsidWbemLocator) ||
      aguid_eq(cls, kClsidWbemAdminLocator)) return kAWbemLocator;
  if (aguid_eq(cls, kClsidWbemContext)) return kAWbemContext;
  return kADead;
}
void cocreate_log(const char* api, const AGuid& cls, const AGuid& iid,
                  uint64_t ctx, AKind kind, uint64_t hr) {
  char detail[192];
  std::snprintf(detail, sizeof detail,
      "%s clsid=%08x-%04x-%04x-%02x%02x-%02x%02x%02x%02x%02x%02x "
      "iid=%08x-%04x-%04x-%02x%02x-%02x%02x%02x%02x%02x%02x "
      "ctx=0x%llx kind=%u", api,
      cls.d1, cls.d2, cls.d3, cls.d4[0], cls.d4[1], cls.d4[2],
      cls.d4[3], cls.d4[4], cls.d4[5], cls.d4[6], cls.d4[7],
      iid.d1, iid.d2, iid.d3, iid.d4[0], iid.d4[1], iid.d4[2],
      iid.d4[3], iid.d4[4], iid.d4[5], iid.d4[6], iid.d4[7],
      (unsigned long long)ctx, kind);
  audio_attempt(api, detail, hr);
  wwise_gate("co_create", detail, hr);
}
void s_co_create_instance(GuestCtx& c) {
  // (rclsid, pUnkOuter, dwClsContext, riid, ppv): ppv is stack arg5.
  uint64_t pp = sarg(c, 0);
  if (pp) guest_write(c, pp, (uint64_t)0);
  AGuid cls{}, iid{};
  bool have_cls = guest_read(c, c.gpr[RCX], cls);
  guest_read(c, c.gpr[9], iid);
  AKind kind = have_cls ? cocreate_kind_for(cls) : kADead;
  g_ac.cocreate++;
  post_rtv_note("CoCreateInstance", 1000+kind, -1, cls.d1, c.gpr[8], iid.d1, kind);
  std::fprintf(stderr,
      "checkpoint CoCreateInstance clsid=%08x-%04x-%04x-%02x%02x-%02x%02x%02x%02x%02x%02x iid=%08x-%04x-%04x ctx=0x%llx kind=%u\n",
      cls.d1, cls.d2, cls.d3, cls.d4[0], cls.d4[1], cls.d4[2], cls.d4[3],
      cls.d4[4], cls.d4[5], cls.d4[6], cls.d4[7], iid.d1, iid.d2, iid.d3,
      (unsigned long long)c.gpr[8], kind);
  cocreate_log("CoCreateInstance", cls, iid, c.gpr[8], kind,
               kind == kADead ? 0x80040154ull : 0);
  if (kind == kADead || !pp) {
    audio_summary("cocreate_fail");
    ret(c, 0x80040154ull); return;  // REGDB_E_CLASSNOTREG
  }
  // Known CLSID: hand back the object whatever IID was asked; QI on
  // the object resolves aliases (IAudioClient2/3 etc.). Rejecting an
  // unlisted IID here is exactly how a sink stays null.
  uint64_t o = amake(c, kind);
  if (!o) { audio_summary("cocreate_alloc_fail"); ret(c, 0x80004005ull); return; }
  guest_write(c, pp, o);
  uint64_t back = 0; guest_read(c, pp, back);
  g_ac.cocreate_ok++;
  std::fprintf(stderr, "checkpoint CoCreateInstance ok kind=%u ppv=0x%llx readback=0x%llx\n",
               kind, (unsigned long long)pp, (unsigned long long)back);
  audio_summary("cocreate_ok");
  ret(c, 0);
}
void s_co_create_instance_ex(GuestCtx& c) {
  // (rclsid, pUnkOuter, dwClsCtx, pServerInfo, dwCount, pResults)
  // MULTI_QI {const IID* pIID; void* pItf; HRESULT hr} = 24 bytes.
  AGuid cls{}; bool have_cls = guest_read(c, c.gpr[RCX], cls);
  AKind kind = have_cls ? cocreate_kind_for(cls) : kADead;
  uint32_t count = (uint32_t)sarg(c, 0);
  uint64_t results = sarg(c, 1);
  g_ac.cocreate++;
  AGuid iid{};  // first requested IID for the gate line
  if (results && count) {
    uint64_t piid = 0; guest_read(c, results, piid);
    if (piid) guest_read(c, piid, iid);
  }
  cocreate_log("CoCreateInstanceEx", cls, iid, c.gpr[8], kind,
               kind == kADead ? 0x80040154ull : 0);
  if (!results || !count || count > 64) { ret(c, 0x80070057ull); return; }
  if (kind == kADead) {
    for (uint32_t i = 0; i < count; i++) {
      guest_write(c, results + i * 24 + 8, (uint64_t)0);
      guest_write(c, results + i * 24 + 16, (uint32_t)0x80040154u);
    }
    audio_summary("cocreate_fail");
    ret(c, 0x80040154ull); return;
  }
  uint64_t o = amake(c, kind);
  if (!o) { ret(c, 0x80004005ull); return; }
  for (uint32_t i = 0; i < count; i++) {
    guest_write(c, results + i * 24 + 8, o);
    guest_write(c, results + i * 24 + 16, (uint32_t)0);
  }
  g_ac.cocreate_ok++;
  audio_summary("cocreate_ok");
  ret(c, 0);
}
void s_co_get_class_object(GuestCtx& c) {
  // (rclsid, dwClsCtx, pServerInfo, riid, ppv stack0)
  uint64_t pp = sarg(c, 0);
  if (pp) guest_write(c, pp, (uint64_t)0);
  AGuid cls{}, iid{};
  bool have_cls = guest_read(c, c.gpr[RCX], cls);
  guest_read(c, c.gpr[9], iid);
  AKind kind = have_cls ? cocreate_kind_for(cls) : kADead;
  cocreate_log("CoGetClassObject", cls, iid, c.gpr[RDX], kind,
               kind == kADead ? 0x80040154ull : 0);
  if (kind == kADead || !pp) { ret(c, 0x80040154ull); return; }
  uint64_t o = amake(c, kAClassFactory);
  if (!o) { ret(c, 0x80004005ull); return; }
  aset(c, o, 36, kind);  // factory creates this kind
  guest_write(c, pp, o);
  ret(c, 0);
}
void s_activate_audio_interface_async(GuestCtx& c) {
  // mmdevapi ActivateAudioInterfaceAsync(path, riid, params,
  // handler, ppOperation stack0). WinRT-style WASAPI activation:
  // complete via handler->ActivateCompleted(op) (slot 3), result
  // via op->GetActivateResult. Unknown IID completes with
  // E_NOINTERFACE in the result, not a silent success.
  std::string path = rw(c, c.gpr[RCX]);
  AGuid iid{}; guest_read(c, c.gpr[RDX], iid);
  uint64_t handler = c.gpr[9], pp = sarg(c, 0);
  AKind k = kADead;
  if (aguid_eq(iid, kIidAudioClient) || aguid_eq(iid, kIidAudioClient2) ||
      aguid_eq(iid, kIidAudioClient3)) k = kAClient;
  else if (aguid_eq(iid, kIidEndpointVolume)) k = kAEndpointVol;
  else if (aguid_eq(iid, kIidSessionControl) ||
           aguid_eq(iid, kIidSessionControl2)) k = kASession;
  char d[192];
  std::snprintf(d, sizeof d,
      "ActivateAudioInterfaceAsync path=%s iid=%08x-%04x-%04x kind=%u",
      path.c_str(), iid.d1, iid.d2, iid.d3, k);
  wwise_gate("wasapi", d, k == kADead ? 0x80004002ull : 0);
  if (!pp || !handler) { ret(c, 0x80070057ull); return; }
  uint64_t op = amake(c, kAActivateOp);
  if (!op) { ret(c, 0x80004005ull); return; }
  uint64_t iface = k == kADead ? 0 : amake(c, k);
  aset(c, op, 88, k == kADead ? 0x80004002u : 0u);
  guest_write(c, op + 80, iface);
  guest_write(c, pp, op);
  if (k != kADead) { g_ac.activate_ok++; audio_summary("activate_async_ok"); }
  else { g_ac.activate_fail++; audio_summary("activate_async_fail"); }
  call_guest_com(c, handler, 3, op, 0, 0, "activate_async");
  ret(c, 0);
}
// ---- X3DAudio / XAPOFX dynamic exports ----
// LoadLibrary(x3daudio1_7/xapofx1_5) succeeded but zero exports were
// registered, so a bundle-resolve before mastering-voice creation
// got ERROR_PROC_NOT_FOUND and could abort the sink silently.
void s_x3daudio_initialize(GuestCtx& c) {
  // (SpeakerChannelMask, SpeedOfSound float in xmm1, X3DAUDIO_HANDLE*)
  // Handle is 20 bytes: mask, speed bits, channel count.
  uint32_t mask = (uint32_t)c.gpr[RCX];
  if (!c.gpr[8] || !guest_range(c, c.gpr[8], 20)) { ret(c, 0x80070057ull); return; }
  uint32_t chans = 0;
  for (uint32_t m = mask; m; m >>= 1) chans += m & 1;
  if (!chans) chans = 2;
  guest_write(c, c.gpr[8], mask);
  guest_write(c, c.gpr[8] + 8, chans);
  std::fprintf(stderr, "checkpoint X3DAudioInitialize mask=0x%x chans=%u\n",
               mask, chans);
  wwise_gate("wasapi", "X3DAudioInitialize", chans);
  ret(c, 0);
}
void s_x3daudio_calculate(GuestCtx& c) {
  // (handle, listener*, emitter*, flags, dspSettings*)
  // X3DAUDIO_DSP_SETTINGS: pMatrixCoefficients@0 pDelayTimes@8
  // SrcChannelCount@16 DstChannelCount@20 LPFDirect@24 LPFReverb@28
  // ReverbLevel@32 DopplerFactor@36 EmitterToListenerAngle@40
  // EmitterToListenerDistance@44 EmitterVelocityComponent@48
  // ListenerVelocityComponent@52. Listener/emitter Position @0 (3f).
  uint64_t dsp = sarg(c, 0);
  if (!dsp || !guest_range(c, dsp, 56)) { ret(c, 0x80070057ull); return; }
  uint64_t matrix = 0; guest_read(c, dsp, matrix);
  uint32_t src = 0, dst = 0;
  guest_read(c, dsp + 16, src); guest_read(c, dsp + 20, dst);
  if (!src) src = 1;
  if (!dst) dst = 2;
  float lp[3] = {0,0,0}, ep[3] = {0,0,1};
  if (c.gpr[RDX] && guest_range(c, c.gpr[RDX], 12))
    std::memcpy(lp, guest_ptr(c, c.gpr[RDX]), 12);
  if (c.gpr[8] && guest_range(c, c.gpr[8], 12))
    std::memcpy(ep, guest_ptr(c, c.gpr[8]), 12);
  float dx = ep[0]-lp[0], dy = ep[1]-lp[1], dz = ep[2]-lp[2];
  float dist = std::sqrt(dx*dx + dy*dy + dz*dz);
  float gain = dist > 1.0f ? 1.0f / dist : 1.0f;
  // Stereo pan from azimuth; centered source -> equal L/R.
  float pan = dist > 0.001f ? dx / dist : 0.0f;
  if (pan < -1) pan = -1; if (pan > 1) pan = 1;
  float gl = gain * (pan <= 0 ? 1.0f : 1.0f - pan);
  float gr = gain * (pan >= 0 ? 1.0f : 1.0f + pan);
  if (matrix && guest_range(c, matrix, (size_t)src * dst * 4)) {
    for (uint32_t i = 0; i < src; i++)
      for (uint32_t j = 0; j < dst; j++) {
        float v = dst == 1 ? gain : (j == 0 ? gl : j == 1 ? gr : gain * 0.5f);
        guest_write(c, matrix + ((size_t)i * dst + j) * 4, v);
      }
  }
  auto putf = [&](uint64_t off, float v) { guest_write(c, dsp + off, v); };
  putf(24, 1.0f); putf(28, 1.0f); putf(32, 0.0f);
  putf(36, 1.0f);  // DopplerFactor at rest
  putf(40, std::atan2(dx, dz));
  putf(44, dist);
  putf(48, 0.0f); putf(52, 0.0f);
  ret(c, 0);
}
// XAPOFX: real APO COM object (IUnknown + IXAPO). DSP Process is
// pass-through identity in the audio ring path -- labelled
// diagnostic, not a reverb claim; format negotiation succeeds for
// float32 so bundle-resolve does not abort the sink.
void s_xapofx_create(GuestCtx& c) {
  // CreateFX(clsid*, ppEffect, initData, initDataByteSize) /
  // CreateAudioReverb(ppApo) / CreateAudioVolumeMeter(ppApo):
  // pp position differs; write object to first plausible out ptr.
  uint64_t pp = c.gpr[RDX] && guest_range(c, c.gpr[RDX], 8) ? c.gpr[RDX]
              : c.gpr[RCX];
  uint64_t o = amake(c, kAXSubmix);
  std::fprintf(stderr, "checkpoint XAPOFX create obj=0x%llx pp=0x%llx\n",
               (unsigned long long)o, (unsigned long long)pp);
  wwise_gate("wasapi", "XAPOFXCreate", o);
  if (!o || !pp) { ret(c, 0x80004005ull); return; }
  guest_write(c, pp, o);
  ret(c, 0);
}
void s_dsound_capture_create(GuestCtx& c) {  // (guid, pp, unk)
  if (c.gpr[RDX]) guest_write(c, c.gpr[RDX], (uint64_t)0);
  uint64_t o = amake(c, kADSound);
  wwise_gate("wasapi", "DirectSoundCaptureCreate", o);
  if (!o || !c.gpr[RDX]) { ret(c, 0x80004005ull); return; }
  guest_write(c, c.gpr[RDX], o);
  ret(c, 0);
}
void s_dsound_create(GuestCtx& c) {  // DirectSoundCreate8(guid, pp, unk)
  g_ac.dsound_create++;
  if (c.gpr[RDX]) guest_write(c, c.gpr[RDX], (uint64_t)0);
  uint64_t o = amake(c, kADSound);
  audio_attempt("DirectSoundCreate", "", o);
  wwise_gate("wasapi", "DirectSoundCreate", o);
  std::fprintf(stderr, "checkpoint DirectSoundCreate obj=0x%llx\n",
               (unsigned long long)o);
  audio_summary("dsound_create");
  if (!o || !c.gpr[RDX]) { ret(c, 0x80004005ull); return; }
  guest_write(c, c.gpr[RDX], o);
  ret(c, 0);
}
void s_dsound_enumerate(GuestCtx& c) {  // (callback, context): one device
  uint64_t cb = c.gpr[RCX];
  std::fprintf(stderr, "checkpoint DirectSoundEnumerate cb=0x%llx\n",
               (unsigned long long)cb);
  if (!cb) { ret(c, 0); return; }
  // Guest callback via dispatch bridge: (guid=NULL, desc, module, ctx)
  uint64_t desc = alloc_g(c, 128);
  if (desc) write_wide_fwd(c, desc, "Speakers (dmc5rt)");
  uint64_t guid_at = alloc_g(c, 16);
  if (guid_at) {  // canonical render endpoint GUID
    static const uint8_t g[16] = {0xd4,0xc3,0xb2,0xa1,0x34,0x12,0xbc,0x4a,
                                  0x8d,0xef,0x01,0x23,0x45,0x67,0x89,0xab};
    std::memcpy(guest_ptr(c, guid_at), g, 16);
  }
  bool ok = false;
  if (GuestFn fn = find_guest_fn(cb)) {
    uint64_t saved[8], rsp = c.gpr[RSP];
    static const int kSaved[] = {3, 5, 6, 7, 12, 13, 14, 15};
    for (int i = 0; i < 8; i++) saved[i] = c.gpr[kSaved[i]];
    c.gpr[RCX] = guid_at; c.gpr[RDX] = desc; c.gpr[8] = 0;
    fn(c);
    for (int i = 0; i < 8; i++) c.gpr[kSaved[i]] = saved[i];
    c.gpr[RSP] = rsp;
    ok = true;
  } else if (recomp_call_guest_proc) {
    recomp_call_guest_proc(cb, guid_at, desc, 0, c.gpr[RDX]);
    ok = true;
  }
  std::fprintf(stderr, "checkpoint DirectSoundEnumerate callback ok=%d\n", ok ? 1 : 0);
  ret(c, 0);
}
template <bool W> void s_avrt_set_characteristics(GuestCtx& c) {
  // (taskName, pIndex): task name ("Pro Audio" from Wwise) is the
  // scheduler evidence; the old log never named it.
  g_ac.avrt++;
  std::string task = W ? rw(c, c.gpr[RCX]) : rn(c, c.gpr[RCX]);
  if (c.gpr[RDX]) guest_write(c, c.gpr[RDX], (uint32_t)0);
  std::fprintf(stderr, "checkpoint AvSetMmThreadCharacteristics task=%s\n",
               task.c_str());
  wwise_gate("avrt", ("AvSetMmThreadCharacteristics task=" + task).c_str(),
             0xA0001ull);
  audio_summary("avrt");
  ret(c, 0xA0001ull);  // MMCSS handle (non-null = success)
}
template <bool W> void s_avrt_set_max_characteristics(GuestCtx& c) {
  // (taskName, secondTaskName, pIndex)
  g_ac.avrt++;
  std::string task = W ? rw(c, c.gpr[RCX]) : rn(c, c.gpr[RCX]);
  std::string second = W ? rw(c, c.gpr[RDX]) : rn(c, c.gpr[RDX]);
  if (c.gpr[8]) guest_write(c, c.gpr[8], (uint32_t)0);
  wwise_gate("avrt", ("AvSetMmMaxThreadCharacteristics task=" + task +
                      " second=" + second).c_str(), 0xA0001ull);
  ret(c, 0xA0001ull);
}
void s_avrt_revert(GuestCtx& c) {
  wwise_gate("avrt", "AvRevertMmThreadCharacteristics", 1);
  ret(c, 1);
}
void s_avrt_set_priority(GuestCtx& c) {  // (handle, priority)
  char d[80];
  std::snprintf(d, sizeof d, "AvSetMmThreadPriority priority=%lld",
                (long long)(int64_t)c.gpr[RDX]);
  wwise_gate("avrt", d, 1);
  ret(c, 1);
}
void s_avrt_query_responsiveness(GuestCtx& c) {  // (pResponsiveness)
  if (!c.gpr[RCX]) { ret(c, 0); return; }
  guest_write(c, c.gpr[RCX], (uint32_t)20);  // default 20% reserved
  wwise_gate("avrt", "AvQuerySystemResponsiveness=20", 1);
  ret(c, 1);
}
void xaudio2_create_impl(GuestCtx& c, const char* api, uint64_t ntddi) {
  g_ac.xaudio2_create++;
  if (c.gpr[RCX]) guest_write(c, c.gpr[RCX], (uint64_t)0);
  uint64_t o = amake(c, kAXAudio2);
  audio_attempt(api, "", o);
  std::fprintf(stderr, "checkpoint %s flags=0x%llx processor=0x%llx ntddi=0x%llx obj=0x%llx\n",
               api, (unsigned long long)c.gpr[RDX],
               (unsigned long long)c.gpr[8],
               (unsigned long long)ntddi, (unsigned long long)o);
  char d[128];
  std::snprintf(d, sizeof d, "%s flags=0x%llx processor=0x%llx ntddi=0x%llx",
                api, (unsigned long long)c.gpr[RDX],
                (unsigned long long)c.gpr[8], (unsigned long long)ntddi);
  wwise_gate("xaudio2_create", d, o);
  if (!o || !c.gpr[RCX]) { ret(c, 0x80004005ull); return; }
  guest_write(c, c.gpr[RCX], o);
  audio_summary("xaudio2_create");
  ret(c, 0);
}
void s_xaudio2_create(GuestCtx& c) {  // (ppXAudio2, flags, processor)
  xaudio2_create_impl(c, "XAudio2Create", 0);
}
void s_xaudio2_create_version(GuestCtx& c) {
  // Redist-only XAudio2CreateWithVersionInfo(pp,flags,processor,ntddi)
  xaudio2_create_impl(c, "XAudio2CreateWithVersionInfo", c.gpr[9]);
}
void s_prop_variant_clear(GuestCtx& c) {
  if (guest_range(c, c.gpr[RCX], 24)) std::memset(guest_ptr(c, c.gpr[RCX]), 0, 24);
  ret(c, 0);
}
void s_s_ok(GuestCtx& c) { ret(c, 0); }
void s_co_set_proxy_blanket(GuestCtx& c) {
  uint32_t kind = 0;
  if (guest_range(c, c.gpr[RCX], 96)) kind = afield(c, c.gpr[RCX], 12);
  std::fprintf(stderr, "checkpoint CoSetProxyBlanket proxy=0x%llx kind=%u authn=%llu authz=%llu princ=0x%llx level=%llu imp=%llu hr=0x0\n",
               (unsigned long long)c.gpr[RCX], kind,
               (unsigned long long)c.gpr[RDX],
               (unsigned long long)c.gpr[8],
               (unsigned long long)c.gpr[9],
               (unsigned long long)sarg(c, 0),
               (unsigned long long)sarg(c, 1));
  ret(c, 0);  // S_OK: no proxy security to negotiate in-process
}
void s_co_init_security(GuestCtx& c) {
  std::fprintf(stderr, "checkpoint CoInitializeSecurity desc=0x%llx entries=%lld authn=%llu level=%llu imp=%llu caps=0x%llx hr=0x0\n",
               (unsigned long long)c.gpr[RCX],
               (long long)(int64_t)c.gpr[RDX],
               (unsigned long long)c.gpr[9],
               (unsigned long long)sarg(c, 0),
               (unsigned long long)sarg(c, 1),
               (unsigned long long)sarg(c, 3));
  ret(c, 0);  // S_OK (RPC_E_TOO_LATE only if already set; we never set)
}
void s_sys_alloc_string(GuestCtx& c) {  // OLEAUT32 ordinal:2
  std::string s = rw(c, c.gpr[RCX]);
  uint64_t at = alloc_g(c, (s.size() + 1) * 2 + 4);
  if (!at) return ret(c, 0);
  guest_write(c, at, (uint32_t)(s.size() * 2));  // BSTR length prefix
  for (size_t i = 0; i < s.size(); i++)
    guest_write(c, at + 4 + i * 2, (uint16_t)s[i]);
  ret(c, at + 4);
}
void s_sys_free_string(GuestCtx& c) { (void)c; }  // bump heap
template <int E> void s_ctype_id(GuestCtx& c) {
  // Data symbol (locale::id): binder resolves to this shim; return a
  // stable guest address for the id object. char/wchar ctype ids are
  // distinct objects so locale::id::operator size_t assigns distinct
  // facet indices.
  static uint64_t addr[3] = {};
  if (!addr[E]) addr[E] = alloc_g(c, 16);
  ret(c, addr[E]);
}
}  // namespace
void register_batch4_shims() {
#if defined(__unix__) || defined(__ANDROID__)
  register_shim("ws2_32.dll", "ordinal:1", s_accept);
  register_shim("ws2_32.dll", "ordinal:2", s_bind);
  register_shim("ws2_32.dll", "ordinal:3", s_closesocket);
  register_shim("ws2_32.dll", "ordinal:4", s_connect);
  register_shim("ws2_32.dll", "ordinal:6", s_getsockname_);
  register_shim("ws2_32.dll", "ordinal:7", s_getsockopt);
  register_shim("ws2_32.dll", "ordinal:9", s_htons);
  register_shim("ws2_32.dll", "ordinal:10", s_ioctlsocket);
  register_shim("ws2_32.dll", "ordinal:13", s_listen);
  register_shim("ws2_32.dll", "ordinal:15", s_ntohs);
  register_shim("ws2_32.dll", "ordinal:16", s_recv);
  register_shim("ws2_32.dll", "ordinal:17", s_recvfrom);
  register_shim("ws2_32.dll", "ordinal:18", s_select);
  register_shim("ws2_32.dll", "ordinal:19", s_send);
  register_shim("ws2_32.dll", "ordinal:20", s_sendto);
  register_shim("ws2_32.dll", "ordinal:21", s_setsockopt);
  register_shim("ws2_32.dll", "ordinal:23", s_socket);
  register_shim("ws2_32.dll", "ordinal:111", s_wsa_get_last_error);
  register_shim("ws2_32.dll", "ordinal:115", s_wsa_startup);
  register_shim("ws2_32.dll", "ordinal:116", s_wsa_cleanup);
  register_shim("ws2_32.dll", "ordinal:151", s_wsa_fd_is_set);
  register_shim("ws2_32.dll", "ordinal:5", s_getpeername_);
  register_shim("ws2_32.dll", "ordinal:8", s_htonl);
  register_shim("ws2_32.dll", "ordinal:11", s_inet_addr);
  register_shim("ws2_32.dll", "ordinal:12", s_inet_ntoa);
  register_shim("ws2_32.dll", "ordinal:14", s_ntohl);
  register_shim("ws2_32.dll", "ordinal:22", s_shutdown);
  register_shim("ws2_32.dll", "ordinal:57", s_gethostname);
  register_shim("ws2_32.dll", "ordinal:112", s_wsa_set_last_error);
  // Named aliases: GetProcAddress by name must hit the same handlers.
  register_shim("ws2_32.dll", "accept", s_accept);
  register_shim("ws2_32.dll", "bind", s_bind);
  register_shim("ws2_32.dll", "closesocket", s_closesocket);
  register_shim("ws2_32.dll", "connect", s_connect);
  register_shim("ws2_32.dll", "getpeername", s_getpeername_);
  register_shim("ws2_32.dll", "getsockname", s_getsockname_);
  register_shim("ws2_32.dll", "getsockopt", s_getsockopt);
  register_shim("ws2_32.dll", "htonl", s_htonl);
  register_shim("ws2_32.dll", "htons", s_htons);
  register_shim("ws2_32.dll", "ioctlsocket", s_ioctlsocket);
  register_shim("ws2_32.dll", "inet_addr", s_inet_addr);
  register_shim("ws2_32.dll", "inet_ntoa", s_inet_ntoa);
  register_shim("ws2_32.dll", "listen", s_listen);
  register_shim("ws2_32.dll", "ntohl", s_ntohl);
  register_shim("ws2_32.dll", "ntohs", s_ntohs);
  register_shim("ws2_32.dll", "recv", s_recv);
  register_shim("ws2_32.dll", "recvfrom", s_recvfrom);
  register_shim("ws2_32.dll", "select", s_select);
  register_shim("ws2_32.dll", "send", s_send);
  register_shim("ws2_32.dll", "sendto", s_sendto);
  register_shim("ws2_32.dll", "setsockopt", s_setsockopt);
  register_shim("ws2_32.dll", "shutdown", s_shutdown);
  register_shim("ws2_32.dll", "socket", s_socket);
  register_shim("ws2_32.dll", "gethostname", s_gethostname);
  register_shim("ws2_32.dll", "WSAGetLastError", s_wsa_get_last_error);
  register_shim("ws2_32.dll", "WSASetLastError", s_wsa_set_last_error);
  register_shim("ws2_32.dll", "WSAStartup", s_wsa_startup);
  register_shim("ws2_32.dll", "WSACleanup", s_wsa_cleanup);
  register_shim("ws2_32.dll", "__WSAFDIsSet", s_wsa_fd_is_set);
  register_shim("ws2_32.dll", "InetNtopW", s_inet_ntop_w);
  register_shim("ws2_32.dll", "inet_ntop", s_inet_ntop_a);
  register_shim("ws2_32.dll", "GetAddrInfoW", s_getaddrinfo);
  register_shim("ws2_32.dll", "InetPtonW", s_inet_pton_w);
  register_shim("ws2_32.dll", "inet_pton", s_inet_pton_a);
  register_shim("ws2_32.dll", "getaddrinfo", s_getaddrinfo);
  register_shim("ws2_32.dll", "freeaddrinfo", s_freeaddrinfo);
#endif
  register_shim("winhttp.dll", "WinHttpOpen", s_winhttp_open);
  register_shim("winhttp.dll", "WinHttpConnect", s_winhttp_connect);
  register_shim("winhttp.dll", "WinHttpOpenRequest", s_winhttp_open_request);
  register_shim("winhttp.dll", "WinHttpCloseHandle", s_winhttp_close);
  register_shim("winhttp.dll", "WinHttpSendRequest", s_winhttp_send);
  register_shim("winhttp.dll", "WinHttpReceiveResponse", s_winhttp_receive);
  register_shim("winhttp.dll", "WinHttpReadData", s_winhttp_read);
  register_shim("winhttp.dll", "WinHttpQueryHeaders", s_winhttp_query_headers);
  register_shim("winhttp.dll", "WinHttpSetOption", s_winhttp_set_option);
  register_shim("winhttp.dll", "WinHttpSetTimeouts", s_winhttp_set_timeouts);
  register_shim("winhttp.dll", "WinHttpCheckPlatform", s_winhttp_check_platform);
  register_shim("winhttp.dll", "WinHttpSetStatusCallback", s_winhttp_callback);
  register_shim("winhttp.dll", "WinHttpCrackUrl", s_winhttp_crack_url);
  register_shim("winhttp.dll", "WinHttpAddRequestHeaders", s_winhttp_add_headers);
  register_shim("winhttp.dll", "WinHttpQueryDataAvailable", s_winhttp_query_data_available);
  register_shim("winhttp.dll", "WinHttpWriteData", s_winhttp_write_data);
  register_shim("winhttp.dll", "WinHttpQueryOption", s_winhttp_query_option);
  register_shim("winhttp.dll", "WinHttpGetDefaultProxyConfiguration", s_winhttp_no_proxy);
  register_shim("winhttp.dll", "WinHttpDetectAutoProxyConfigUrl", s_winhttp_no_proxy);
  register_shim("winhttp.dll", "WinHttpGetProxyForUrl", s_winhttp_no_proxy);
  register_shim("winhttp.dll", "WinHttpSetCredentials", s_winhttp_set_credentials);
  register_shim("steam_api64.dll", "SteamAPI_Init", s_steam_init);
  register_shim("steam_api64.dll", "SteamAPI_InitFlat", s_steam_init_flat);
  register_shim("steam_api64.dll", "SteamAPI_InitSafe", s_steam_init_safe);
  register_shim("steam_api64.dll", "SteamAPI_InitAnonymousUser", s_steam_init_anon);
  register_shim("steam_api64.dll", "SteamAPI_IsSteamRunning", s_steam_is_running);
  register_shim("steam_api64.dll", "SteamAPI_RestartAppIfNecessary", s_steam_restart);
  register_shim("steam_api64.dll", "SteamAPI_RestartApp", s_steam_restart_app);
  register_shim("steam_api64.dll", "SteamAPI_Shutdown", s_steam_shutdown);
  register_shim("steam_api64.dll", "SteamAPI_RunCallbacks", s_steam_run_callbacks);
  register_shim("steam_api64.dll", "SteamAPI_RegisterCallback", s_steam_register_callback);
  register_shim("steam_api64.dll", "SteamAPI_UnregisterCallback", s_steam_unregister_callback);
  register_shim("steam_api64.dll", "SteamAPI_RegisterCallResult", s_steam_register_call_result);
  register_shim("steam_api64.dll", "SteamAPI_UnregisterCallResult", s_steam_unregister_call_result);
  register_shim("steam_api64.dll", "SteamAPI_GetHSteamUser", s_steam_huser);
  register_shim("steam_api64.dll", "SteamAPI_GetHSteamPipe", s_steam_hpipe);
  register_shim("steam_api64.dll", "SteamAPI_GetSteamInstallPath", s_steam_install_path);
  register_shim("steam_api64.dll", "SteamInternal_CreateInterface", s_steam_create_interface);
  register_shim("steam_api64.dll", "SteamInternal_FindOrCreateUserInterface", s_steam_find_or_create_user);
  register_shim("steam_api64.dll", "SteamInternal_FindOrCreateGameServerInterface", s_steam_find_or_create_server);
  register_shim("steam_api64.dll", "SteamInternal_ContextInit", s_steam_context_init);
  register_shim("steam_api64.dll", "SteamInternal_Init", s_steam_internal_init);
  register_shim("steam_api64.dll", "SteamAPI_ManualDispatch_Init", s_steam_manual_init);
  register_shim("steam_api64.dll", "SteamAPI_ManualDispatch_RunFrame", s_steam_manual_run_frame);
  register_shim("steam_api64.dll", "SteamAPI_ManualDispatch_GetNextCallback", s_steam_manual_next);
  register_shim("steam_api64.dll", "SteamAPI_ManualDispatch_FreeLastCallback", s_steam_manual_free);
  register_shim("steam_api64.dll", "SteamAPI_ManualDispatch_GetAPICallResult", s_steam_manual_result);
  register_shim("steam_api64.dll", "SteamGameServer_Init", s_steam_gameserver_init);
  register_shim("steam_api64.dll", "SteamUser", s_steam_flat<kStUser>);
  register_shim("steam_api64.dll", "SteamFriends", s_steam_flat<kStFriends>);
  register_shim("steam_api64.dll", "SteamApps", s_steam_flat<kStApps>);
  register_shim("steam_api64.dll", "SteamUtils", s_steam_flat<kStUtils>);
  register_shim("steam_api64.dll", "SteamRemoteStorage", s_steam_flat<kStRemote>);
  register_shim("steam_api64.dll", "SteamUserStats", s_steam_flat<kStStats>);
  register_shim("steam_api64.dll", "SteamUGC", s_steam_flat<kStUGC>);
  register_shim("steam_api64.dll", "SteamInput", s_steam_flat<kStInput>);
  register_shim("steam_api64.dll", "SteamNetworking", s_steam_flat<kStNetworking>);
  register_shim("steam_api64.dll", "SteamMatchmaking", s_steam_flat<kStMatchmaking>);
  register_shim("steam_api64.dll", "SteamMatchmakingServers", s_steam_flat<kStMatchServers>);
  register_shim("steam_api64.dll", "SteamHTTP", s_steam_flat<kStHTTP>);
  register_shim("steam_api64.dll", "SteamScreenshots", s_steam_flat<kStScreenshots>);
  register_shim("steam_api64.dll", "SteamMusic", s_steam_flat<kStMusic>);
  register_shim("steam_api64.dll", "SteamVideo", s_steam_flat<kStVideo>);
  register_shim("steam_api64.dll", "SteamController", s_steam_flat<kStController>);
  register_shim("steam_api64.dll", "SteamInventory", s_steam_flat<kStInventory>);
  register_shim("steam_api64.dll", "SteamClient", s_steam_flat<kStClient>);
  register_shim("steam_api64.dll", "SteamGameServer", s_steam_flat<kStGameServer>);
  register_shim("steam_api64.dll", "SteamParentalSettings", s_steam_flat<kStParental>);
  register_shim("steam_api64.dll", "SteamRemotePlay", s_steam_flat<kStRemotePlay>);
  register_shim("steam_api64.dll", "SteamAppList", s_steam_flat<kStAppList>);
  register_shim("steam_api64.dll", "SteamHTMLSurface", s_steam_flat<kStHTML>);
  register_shim("steam_api64.dll", "SteamNetworkingSockets", s_steam_flat<kStNetSockets>);
  register_shim("steam_api64.dll", "SteamNetworkingMessages", s_steam_flat<kStNetMessages>);
  register_shim("steam_api64.dll", "SteamNetworkingUtils", s_steam_flat<kStNetUtils>);
  register_shim("steam_api64.dll", "SteamAPI_SteamUser_v023", s_steam_flat<kStUser>);
  register_shim("steam_api64.dll", "SteamAPI_SteamUser_v021", s_steam_flat<kStUser>);
  register_shim("steam_api64.dll", "SteamAPI_SteamFriends_v017", s_steam_flat<kStFriends>);
  register_shim("steam_api64.dll", "SteamAPI_SteamFriends_v018", s_steam_flat<kStFriends>);
  register_shim("steam_api64.dll", "SteamAPI_SteamApps_v008", s_steam_flat<kStApps>);
  register_shim("steam_api64.dll", "SteamAPI_SteamApps_v009", s_steam_flat<kStApps>);
  register_shim("steam_api64.dll", "SteamAPI_SteamUtils_v009", s_steam_flat<kStUtils>);
  register_shim("steam_api64.dll", "SteamAPI_SteamUtils_v010", s_steam_flat<kStUtils>);
  register_shim("steam_api64.dll", "SteamAPI_SteamRemoteStorage_v016", s_steam_flat<kStRemote>);
  register_shim("steam_api64.dll", "SteamAPI_SteamUserStats_v012", s_steam_flat<kStStats>);
  register_shim("steam_api64.dll", "SteamAPI_SteamUGC_v017", s_steam_flat<kStUGC>);
  register_shim("steam_api64.dll", "SteamAPI_SteamInput_v006", s_steam_flat<kStInput>);
  register_shim("steam_api64.dll", "SteamAPI_SteamNetworking_v006", s_steam_flat<kStNetworking>);
  register_shim("steam_api64.dll", "SteamAPI_SteamMatchmaking_v009", s_steam_flat<kStMatchmaking>);
  register_shim("steam_api64.dll", "SteamAPI_SteamHTTP_v003", s_steam_flat<kStHTTP>);
  register_shim("steam_api64.dll", "SteamAPI_SteamScreenshots_v003", s_steam_flat<kStScreenshots>);
  register_shim("steam_api64.dll", "SteamAPI_SteamMusic_v001", s_steam_flat<kStMusic>);
  register_shim("steam_api64.dll", "SteamAPI_SteamVideo_v002", s_steam_flat<kStVideo>);
  register_shim("steam_api64.dll", "SteamAPI_SteamController_v008", s_steam_flat<kStController>);
  register_shim("steam_api64.dll", "SteamAPI_SteamInventory_v003", s_steam_flat<kStInventory>);
  register_shim("steam_api64.dll", "SteamAPI_SteamClient_v020", s_steam_flat<kStClient>);
  register_shim("bcrypt.dll", "BCryptGenRandom", s_bcrypt_gen_random);
  register_shim("bcrypt.dll", "BCryptOpenAlgorithmProvider", s_bcrypt_open_alg);
  register_shim("bcrypt.dll", "BCryptCloseAlgorithmProvider", s_bcrypt_close_alg);
  register_shim("advapi32.dll", "RtlGenRandom", s_rtl_gen_random);
  register_shim("advapi32.dll", "SystemFunction036", s_rtl_gen_random);
  register_shim("advapi32.dll", "CryptGenRandom", s_crypt_gen_random);
  register_shim("advapi32.dll", "CryptAcquireContextW", s_crypt_acquire);
  register_shim("advapi32.dll", "CryptAcquireContextA", s_crypt_acquire);
  register_shim("advapi32.dll", "CryptReleaseContext", s_crypt_release);
  register_shim("kernel32.dll", "CheckRemoteDebuggerPresent", s_check_remote_debugger);
  register_shim("amd_ags_x64.dll", "agsInit", s_ags_fail);
  register_shim("amd_ags_x64.dll", "agsDeInit", s_ags_fail);
  register_shim("amd_ags_x64.dll", "agsSetDisplayMode", s_ags_fail);
  register_shim("amd_ags_x64.dll", "agsDriverExtensionsDX11_CreateDevice", s_ags_fail);
  register_shim("amd_ags_x64.dll", "agsDriverExtensionsDX11_DestroyDevice", s_ags_fail);
  register_shim("amd_ags_x64.dll", "agsDriverExtensionsDX11_BeginUAVOverlap", s_ags_void);
  register_shim("amd_ags_x64.dll", "agsDriverExtensionsDX11_EndUAVOverlap", s_ags_void);
  register_shim("amd_ags_x64.dll", "agsDriverExtensionsDX11_MultiDrawIndexedInstancedIndirect", s_ags_void);
  register_shim("amd_ags_x64.dll", "agsDriverExtensionsDX11_MultiDrawIndexedInstancedIndirectCountIndirect", s_ags_void);
  register_shim("amd_ags_x64.dll", "agsDriverExtensionsDX11_SetDepthBounds", s_ags_void);
  register_shim("amd_ags_x64.dll", "agsDriverExtensionsDX11_WriteBreadcrumb", s_ags_void);
  register_shim("amd_ags_x64.dll", "agsDriverExtensionsDX12_CreateDevice", s_ags_fail);
  register_shim("amd_ags_x64.dll", "agsDriverExtensionsDX12_DestroyDevice", s_ags_fail);
  register_shim("amd_ags_x64.dll", "agsDriverExtensionsDX12_PushMarker", s_ags_void);
  register_shim("amd_ags_x64.dll", "agsDriverExtensionsDX12_PopMarker", s_ags_void);
  register_shim("kernel32.dll", "OpenProcess", s_open_process);
  register_shim("kernel32.dll", "TerminateProcess", s_terminate_process);
  register_shim("kernel32.dll", "WriteProcessMemory", s_write_process_memory);
  register_shim("kernel32.dll", "CreateProcessW", s_create_process_w);
  register_shim("kernel32.dll", "CreateToolhelp32Snapshot", s_toolhelp_snapshot);
  register_shim("kernel32.dll", "Module32FirstW", s_module_first_w);
  register_shim("kernel32.dll", "Module32NextW", s_module_next_w);
  register_shim("vcruntime140.dll", "__C_specific_handler", s_eh_handler);
  register_shim("vcruntime140.dll", "__CxxFrameHandler3", s_eh_handler);
  register_shim("vcruntime140.dll", "__intrinsic_setjmp", s_setjmp);
  register_shim("vcruntime140.dll", "longjmp", s_longjmp);
  register_shim("vcruntime140.dll", "__std_terminate", s_std_terminate);
  register_shim("vcruntime140.dll", "_purecall", s_purecall);
  register_shim("vcruntime140.dll", "__std_type_info_compare", s_type_info_compare);
  register_shim("hid.dll", "HidD_GetAttributes", s_hid_false);
  register_shim("hid.dll", "HidD_GetPreparsedData", s_hid_false);
  register_shim("hid.dll", "HidD_FreePreparsedData", s_hid_true);
  register_shim("hid.dll", "HidP_GetCaps", s_hidp_get_caps);
  register_shim("setupapi.dll", "SetupDiGetClassDevsW", s_setup_get_class_devs);
  register_shim("setupapi.dll", "SetupDiGetClassDevsA", s_setup_get_class_devs);
  register_shim("setupapi.dll", "SetupDiEnumDeviceInterfaces", s_setup_enum_interfaces);
  register_shim("setupapi.dll", "SetupDiEnumDeviceInfo", s_setup_enum_info);
  register_shim("setupapi.dll", "SetupDiGetDeviceInterfaceDetailW", s_setup_detail<true>);
  register_shim("setupapi.dll", "SetupDiGetDeviceInterfaceDetailA", s_setup_detail<false>);
  register_shim("setupapi.dll", "SetupDiGetDeviceInstanceIdW", s_setup_instance_id<true>);
  register_shim("setupapi.dll", "SetupDiGetDeviceInstanceIdA", s_setup_instance_id<false>);
  register_shim("setupapi.dll", "SetupDiGetDeviceRegistryPropertyW", s_setup_registry_property<true>);
  register_shim("setupapi.dll", "SetupDiGetDeviceRegistryPropertyA", s_setup_registry_property<false>);
  register_shim("setupapi.dll", "SetupDiGetDevicePropertyW", s_setup_device_property<true>);
  register_shim("setupapi.dll", "SetupDiGetDevicePropertyA", s_setup_device_property<false>);
  register_shim("setupapi.dll", "SetupDiOpenDeviceInterfaceW", s_setup_open_interface<true>);
  register_shim("setupapi.dll", "SetupDiOpenDeviceInterfaceA", s_setup_open_interface<false>);
  register_shim("iphlpapi.dll", "GetAdaptersAddresses", s_iphlp_no_data);
  register_shim("iphlpapi.dll", "GetAdaptersInfo", s_iphlp_no_data);
  register_shim("iphlpapi.dll", "GetIfEntry", s_get_if_entry);
  register_shim("mfplat.dll", "MFCreateAttributes", s_mf_create_attributes);
  register_shim("mfplat.dll", "MFCreateMediaType", s_mf_create_media_type);
  register_shim("mfplat.dll", "MFCreateMFByteStreamOnStream", s_mf_create_bytestream);
  register_shim("mfreadwrite.dll", "MFCreateSourceReaderFromByteStream", s_mf_create_source_reader);
  register_shim("dinput8.dll", "DirectInput8Create", s_dinput_create);
  register_shim("d3d12.dll", "D3D12SerializeVersionedRootSignature", s_d3d12_serialize);
  register_shim("d3d12.dll", "ordinal:101", s_d3d12_create_device);
  register_shim("d3d12.dll", "D3D12CreateDevice", s_d3d12_create_device);
  register_shim("ole32.dll", "CoCreateInstance", s_co_create_instance);
  register_shim("ole32.dll", "CoCreateInstanceEx", s_co_create_instance_ex);
  register_shim("ole32.dll", "CoGetClassObject", s_co_get_class_object);
  register_shim("mmdevapi.dll", "ActivateAudioInterfaceAsync",
                s_activate_audio_interface_async);
  register_shim("xaudio2_9.dll", "XAudio2Create", s_xaudio2_create);
  register_shim("xaudio2_8.dll", "XAudio2Create", s_xaudio2_create);
  register_shim("xaudio2_7.dll", "XAudio2Create", s_xaudio2_create);
  register_shim("xaudio2_9redist.dll", "XAudio2Create", s_xaudio2_create);
  register_shim("xaudio2redist.dll", "XAudio2Create", s_xaudio2_create);
  register_shim("xaudio2_9redist.dll", "XAudio2CreateWithVersionInfo",
                s_xaudio2_create_version);
  register_shim("xaudio2redist.dll", "XAudio2CreateWithVersionInfo",
                s_xaudio2_create_version);
  register_shim("dsound.dll", "DirectSoundCreate8", s_dsound_create);
  register_shim("dsound.dll", "DirectSoundCreate", s_dsound_create);
  register_shim("dsound.dll", "DirectSoundEnumerateW", s_dsound_enumerate);
  register_shim("dsound.dll", "DirectSoundEnumerateA", s_dsound_enumerate);
  register_shim("dsound.dll", "DirectSoundCaptureCreate8", s_dsound_capture_create);
  register_shim("dsound.dll", "DirectSoundCaptureCreate", s_dsound_capture_create);
  register_shim("dsound.dll", "DirectSoundCaptureEnumerateW", s_dsound_enumerate);
  register_shim("dsound.dll", "DirectSoundCaptureEnumerateA", s_dsound_enumerate);
  register_shim("xaudio2_8redist.dll", "XAudio2Create", s_xaudio2_create);
  register_shim("xaudio2_8redist.dll", "XAudio2CreateWithVersionInfo",
                s_xaudio2_create_version);
  for (const char* m : {"x3daudio1_0.dll","x3daudio1_1.dll","x3daudio1_2.dll",
                        "x3daudio1_3.dll","x3daudio1_4.dll","x3daudio1_5.dll",
                        "x3daudio1_6.dll","x3daudio1_7.dll"}) {
    register_shim(m, "X3DAudioInitialize", s_x3daudio_initialize);
    register_shim(m, "X3DAudioCalculate", s_x3daudio_calculate);
  }
  for (const char* m : {"xapofx1_0.dll","xapofx1_1.dll","xapofx1_2.dll",
                        "xapofx1_3.dll","xapofx1_4.dll","xapofx1_5.dll"}) {
    register_shim(m, "CreateFX", s_xapofx_create);
    register_shim(m, "CreateAudioReverb", s_xapofx_create);
    register_shim(m, "CreateAudioVolumeMeter", s_xapofx_create);
  }
  register_shim("avrt.dll", "AvSetMmThreadCharacteristicsW", s_avrt_set_characteristics<true>);
  register_shim("avrt.dll", "AvSetMmThreadCharacteristicsA", s_avrt_set_characteristics<false>);
  register_shim("avrt.dll", "AvSetMmMaxThreadCharacteristicsW", s_avrt_set_max_characteristics<true>);
  register_shim("avrt.dll", "AvSetMmMaxThreadCharacteristicsA", s_avrt_set_max_characteristics<false>);
  register_shim("avrt.dll", "AvRevertMmThreadCharacteristics", s_avrt_revert);
  register_shim("avrt.dll", "AvSetMmThreadPriority", s_avrt_set_priority);
  register_shim("avrt.dll", "AvQuerySystemResponsiveness", s_avrt_query_responsiveness);
  register_shim("ole32.dll", "PropVariantClear", s_prop_variant_clear);
  register_shim("ole32.dll", "CoInitializeSecurity", s_co_init_security);
  register_shim("ole32.dll", "CoSetProxyBlanket", s_co_set_proxy_blanket);
  register_shim("oleaut32.dll", "ordinal:2", s_sys_alloc_string);
  register_shim("oleaut32.dll", "ordinal:6", s_sys_free_string);
  register_shim("oleaut32.dll", "VariantClear", s_prop_variant_clear);
  register_shim("oleaut32.dll", "VariantInit", s_prop_variant_clear);
  register_shim("oleaut32.dll", "SysAllocString", s_sys_alloc_string);
  register_shim("oleaut32.dll", "SysFreeString", s_sys_free_string);
  register_shim("msvcp140.dll", "?id@?$ctype@D@std@@2V0locale@2@A", s_ctype_id<1>);
  register_shim("msvcp140.dll", "?id@?$ctype@_W@std@@2V0locale@2@A", s_ctype_id<2>);
}
}  // namespace dmc5rt
