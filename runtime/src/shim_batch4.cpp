#include "dmc5rt/win32_shim.h"
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <mutex>
#include <set>
#include <string>
#include <vector>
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
// services with no backend (WinHTTP/Steam) fail honestly offline;
// AMD AGS / MF / DInput / D3D12 return documented failure codes.
namespace dmc5rt {
namespace {
uint64_t sarg(GuestCtx& c, int i) {
  uint64_t v = 0; guest_read(c, c.gpr[RSP] + 0x28 + (uint64_t)i * 8, v);
  return v;
}
uint64_t alloc_g(GuestCtx& c, uint64_t n) {
  if (!n) return 0;
  if (c.identity_mem) {  // guest VA == host VA (device)
    void* p = std::calloc(1, (size_t)n + 256);  // zero slack
    return guest_untag((uint64_t)(uintptr_t)p);
  }
  if (!c.mem) return 0;
  if (!c.bump) c.bump = 0x100000;
  uint64_t at = (c.bump + 15) & ~15ull;
  if (n > c.mem_size || at > c.mem_size - n) return 0;
  std::memset(guest_ptr(c, at), 0, (size_t)n); c.bump = at + n; return at;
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
  winhttp_fail(c, "SendRequest", c.gpr[RCX], 12029);  // CANNOT_CONNECT
}
void s_winhttp_receive(GuestCtx& c) {
  WinHttpObj* o = winhttp_get(c.gpr[RCX], 3);
  if (!o) { winhttp_fail(c, "ReceiveResponse", c.gpr[RCX], 12018); return; }
  // No response can exist: send never connected.
  winhttp_fail(c, "ReceiveResponse", c.gpr[RCX], 12019);
}
void s_winhttp_read(GuestCtx& c) {
  // (request, buffer, bytesToRead, bytesRead*)
  if (sarg(c, 0)) guest_write(c, sarg(c, 0), (uint32_t)0);
  if (!winhttp_get(c.gpr[RCX], 3)) { winhttp_fail(c, "ReadData", c.gpr[RCX], 12018); return; }
  winhttp_fail(c, "ReadData", c.gpr[RCX], 12019);
}
void s_winhttp_query_data_available(GuestCtx& c) {
  if (c.gpr[RDX]) guest_write(c, c.gpr[RDX], (uint32_t)0);
  if (!winhttp_get(c.gpr[RCX], 3))
    { winhttp_fail(c, "QueryDataAvailable", c.gpr[RCX], 12018); return; }
  winhttp_fail(c, "QueryDataAvailable", c.gpr[RCX], 12019);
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
// ---- Steam: offline ----
void s_steam_init(GuestCtx& c) { ret(c, 0); }
void s_steam_false(GuestCtx& c) { ret(c, 0); }
void s_steam_void(GuestCtx& c) { (void)c; }
void s_steam_zero(GuestCtx& c) { ret(c, 0); }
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
  setup_log("GetClassDevs", c.gpr[RCX], c.gpr[9], 1);
  ret(c, kDevList);
}
void s_setup_enum_interfaces(GuestCtx& c) {  // (list, devinfo, guid, index, iface*)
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
  const uint8_t guid[16] = {0x78,0x8e,0x36,0x4d,0x25,0xe3,0xce,0x11,0xbf,0xc1,0x08,0x00,0x2b,0xe1,0x03,0x18};  // display class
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
    case 15: case 16: case 20: case 21: case 25: case 26:
    case 27: case 28: case 31: case 32: case 33: case 34:
      type = 4; dw = (prop == 34) ? 0 : 1; break;         // DWORD fields
    default: break;
  }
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
  uint32_t need = 4 + (uint32_t)(std::strlen(kDevPath) + 1) * (W ? 2 : 1);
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
        kDevPath);
  g_setup_logs++;
  if (sarg(c, 0)) guest_write(c, sarg(c, 0), need);
  if (!c.gpr[8] || c.gpr[9] < need) { set_last_error(122); ret(c, 0); return; }
  if (sarg(c, 1)) {  // devinfo out: caller may read GUID/DevInst after
    guest_write(c, sarg(c, 1), (uint32_t)32);
    guest_write(c, sarg(c, 1) + 20, (uint32_t)1);
    guest_write(c, sarg(c, 1) + 24, (uint64_t)0);
  }
  guest_write(c, c.gpr[8], (uint32_t)8);  // cbSize (x64 detail struct)
  if (W) write_wide(c, c.gpr[8] + 4, kDevPath);
  else for (size_t i = 0;; i++) { guest_write(c, c.gpr[8] + 4 + i, (uint8_t)kDevPath[i]); if (!kDevPath[i]) break; }
  ret(c, 1);
}
template <bool W> void s_setup_instance_id(GuestCtx& c) {
  // (list, devinfo, buffer, bufSize, required*) bufSize/required are in
  // characters for both variants; A writes ANSI, W writes UTF-16.
  const char* val = "PCI\\VEN_5143&DEV_8250\\5&1";
  uint32_t need = (uint32_t)std::strlen(val) + 1;
  if (sarg(c, 0)) guest_write(c, sarg(c, 0), need);
  if (!c.gpr[8] || c.gpr[9] < need) { set_last_error(122); ret(c, 0); return; }
  if (W) write_wide(c, c.gpr[8], val);
  else for (size_t i = 0;; i++) { guest_write(c, c.gpr[8] + i, (uint8_t)val[i]); if (!val[i]) break; }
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
void s_mf_create_attributes(GuestCtx& c) { s_e_notimpl_out(c, c.gpr[RDX]); }
void s_mf_create_media_type(GuestCtx& c) { s_e_notimpl_out(c, c.gpr[RCX]); }
void s_mf_create_bytestream(GuestCtx& c) { s_e_notimpl_out(c, c.gpr[8]); }
void s_mf_create_source_reader(GuestCtx& c) { s_e_notimpl_out(c, c.gpr[8]); }
void s_dinput_create(GuestCtx& c) { s_e_notimpl_out(c, c.gpr[8]); }
void s_d3d12_serialize(GuestCtx& c) { s_e_notimpl_out(c, c.gpr[8]); }
void s_d3d12_create_device(GuestCtx& c) { s_e_notimpl_out(c, sarg(c, 0)); }
void s_co_create_instance(GuestCtx& c) {
  if (sarg(c, 1)) guest_write(c, sarg(c, 1), (uint64_t)0);
  ret(c, 0x80040154ull);  // REGDB_E_CLASSNOTREG
}
void s_prop_variant_clear(GuestCtx& c) {
  if (guest_range(c, c.gpr[RCX], 24)) std::memset(guest_ptr(c, c.gpr[RCX]), 0, 24);
  ret(c, 0);
}
void s_s_ok(GuestCtx& c) { ret(c, 0); }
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
  register_shim("steam_api64.dll", "SteamAPI_IsSteamRunning", s_steam_false);
  register_shim("steam_api64.dll", "SteamAPI_RestartAppIfNecessary", s_steam_false);
  register_shim("steam_api64.dll", "SteamAPI_Shutdown", s_steam_void);
  register_shim("steam_api64.dll", "SteamAPI_RunCallbacks", s_steam_void);
  register_shim("steam_api64.dll", "SteamAPI_RegisterCallback", s_steam_void);
  register_shim("steam_api64.dll", "SteamAPI_UnregisterCallback", s_steam_void);
  register_shim("steam_api64.dll", "SteamAPI_RegisterCallResult", s_steam_void);
  register_shim("steam_api64.dll", "SteamAPI_UnregisterCallResult", s_steam_void);
  register_shim("steam_api64.dll", "SteamAPI_GetHSteamUser", s_steam_zero);
  register_shim("steam_api64.dll", "SteamAPI_GetHSteamPipe", s_steam_zero);
  register_shim("steam_api64.dll", "SteamInternal_CreateInterface", s_steam_zero);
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
  register_shim("ole32.dll", "CoCreateInstance", s_co_create_instance);
  register_shim("ole32.dll", "PropVariantClear", s_prop_variant_clear);
  register_shim("ole32.dll", "CoInitializeSecurity", s_s_ok);
  register_shim("ole32.dll", "CoSetProxyBlanket", s_s_ok);
  register_shim("oleaut32.dll", "ordinal:2", s_sys_alloc_string);
  register_shim("oleaut32.dll", "ordinal:6", s_sys_free_string);
  register_shim("msvcp140.dll", "?id@?$ctype@D@std@@2V0locale@2@A", s_ctype_id<1>);
  register_shim("msvcp140.dll", "?id@?$ctype@_W@std@@2V0locale@2@A", s_ctype_id<2>);
}
}  // namespace dmc5rt
