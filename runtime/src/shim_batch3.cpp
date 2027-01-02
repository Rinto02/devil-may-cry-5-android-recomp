#include "dmc5rt/win32_shim.h"
#include "dmc5rt/dx11_vulkan.h"
#include "dmc5rt/input.h"
#include "dmc5rt/log.h"
#include <algorithm>
#include <atomic>
#include <chrono>
#include <thread>
#include <unordered_set>
#include <cctype>
#include <cerrno>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <deque>
#include <filesystem>
#include <fstream>
#include <map>
#include <memory>
#include <mutex>
#include <condition_variable>
#include <set>
#include <functional>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>
#if defined(__unix__) || defined(__ANDROID__)
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <sys/sysinfo.h>
#include <unistd.h>
#include <dlfcn.h>
#endif
// Phase F batch 3: KERNEL32 file/module/misc + CRT math/heap/stdio/
// runtime + VCRUNTIME strings + CONCRT queue + DXGI/D3D11 COM prep.
// Real semantics where the platform allows; honest Win32/HRESULT/errno
// failures where it does not (no registry, no other processes, no AMD
// AGS, no network stack yet -- those imports stay unbound, not faked).
// Guest paths map under $DMC5RT_GUEST_ROOT (default ./guest_fs); drive
// letters and .. cannot escape the root.
namespace dmc5rt {
namespace {
constexpr uint32_t kErrFileNotFound = 2, kErrPathNotFound = 3,
                   kErrInvalidHandle = 6, kErrInvalidParameter = 87,
                   kErrInsufficientBuffer = 122, kErrAlreadyExists = 183,
                   kErrModNotFound = 126, kErrProcNotFound = 127;
uint64_t guest_ret(GuestCtx& c) { uint64_t v=0; guest_read(c,c.gpr[RSP],v); return v; }
uint64_t stack_arg(GuestCtx& c, int idx) {
  uint64_t v = 0;
  guest_read(c, c.gpr[RSP] + 0x28 + (uint64_t)idx * 8, v);
  return v;
}
uint64_t alloc_guest(GuestCtx& c, uint64_t size) {
  if (!size) return 0;
  if (c.identity_mem) {  // guest VA == host VA: host heap is guest heap
    void* p = std::calloc(1, (size_t)size + 256);  // zero slack: field/slot over-read stays in-object
    return guest_untag((uint64_t)(uintptr_t)p);
  }
  if (!c.mem) return 0;
  if (!c.bump) c.bump = 0x100000;
  uint64_t at = (c.bump + 15) & ~15ull;
  if (size > c.mem_size || at > c.mem_size - size) return 0;
  std::memset(c.mem + at, 0, (size_t)size);
  c.bump = at + size;
  return at;
}
// Buffer for bulk IO: range + first/last page actually mapped in
// identity mode, so fread/ReadFile into a bad guest buffer fails
// honestly instead of host-faulting mid-pak-load.
bool guest_buf_ok(GuestCtx& c, uint64_t at, uint64_t n) {
  if (!n) return true;
  if (!guest_range(c, at, (size_t)n)) return false;
  if (!guest_span_ok(c, at, n, true)) return false;
  return true;
}
std::string read_narrow(GuestCtx& c, uint64_t at, size_t max = 4096) {
  std::string s;
  if (!guest_range(c, at, 1)) return s;
  // Chunked page-probed scan (was per-byte guest_read: vsprintf hot
  // loop paid a probe + memcpy per char, device 2026-12-27).
  while (s.size() < max) {
    uint64_t cur = at + s.size();
    if (c.identity_mem && !guest_page_mapped(cur)) break;
    size_t chunk = max - s.size();
    if (c.identity_mem) {
      size_t to_page = 0x1000 - (size_t)(cur & 0xFFF);
      if (chunk > to_page) chunk = to_page;
    }
    const char* p = (const char*)guest_ptr(c, cur);
    size_t n = 0;
    while (n < chunk && p[n]) n++;
    s.append(p, n);
    if (n < chunk) break;  // NUL
  }
  return s;
}
std::u16string read_wide(GuestCtx& c, uint64_t at, size_t max = 4096) {
  std::u16string s;
  if (!guest_range(c, at, 2)) return s;
  while (s.size() < max) {
    uint64_t cur = at + s.size() * 2;
    if (c.identity_mem && !guest_page_mapped(cur)) break;
    size_t chunk = max - s.size();
    if (c.identity_mem) {
      size_t to_page = (0x1000 - (size_t)(cur & 0xFFF)) / 2;
      if (!to_page) {  // unit straddles page: single checked read
        uint16_t v = 0;
        if (!guest_read(c, cur, v) || !v) break;
        s.push_back((char16_t)v); continue;
      }
      if (chunk > to_page) chunk = to_page;
    }
    const uint16_t* p = (const uint16_t*)guest_ptr(c, cur);
    size_t n = 0;
    while (n < chunk && p[n]) n++;
    s.append((const char16_t*)p, n);
    if (n < chunk) break;
  }
  return s;
}
std::string wide_to_utf8(const std::u16string& w) {
  std::string out;
  for (size_t i = 0; i < w.size(); i++) {
    uint32_t cp = w[i];
    if (cp >= 0xD800 && cp <= 0xDBFF && i + 1 < w.size() &&
        w[i + 1] >= 0xDC00 && w[i + 1] <= 0xDFFF) {
      cp = 0x10000 + ((cp - 0xD800) << 10) + (w[i + 1] - 0xDC00);
      i++;
    }
    if (cp < 0x80) out.push_back((char)cp);
    else if (cp < 0x800) {
      out.push_back((char)(0xC0 | (cp >> 6)));
      out.push_back((char)(0x80 | (cp & 0x3F)));
    } else if (cp < 0x10000) {
      out.push_back((char)(0xE0 | (cp >> 12)));
      out.push_back((char)(0x80 | ((cp >> 6) & 0x3F)));
      out.push_back((char)(0x80 | (cp & 0x3F)));
    } else {
      out.push_back((char)(0xF0 | (cp >> 18)));
      out.push_back((char)(0x80 | ((cp >> 12) & 0x3F)));
      out.push_back((char)(0x80 | ((cp >> 6) & 0x3F)));
      out.push_back((char)(0x80 | (cp & 0x3F)));
    }
  }
  return out;
}
std::u16string utf8_to_wide(const std::string& s) {
  std::u16string out;
  for (size_t i = 0; i < s.size();) {
    uint8_t b = (uint8_t)s[i];
    uint32_t cp; int len;
    if (b < 0x80) { cp = b; len = 1; }
    else if ((b & 0xE0) == 0xC0) { cp = b & 0x1F; len = 2; }
    else if ((b & 0xF0) == 0xE0) { cp = b & 0x0F; len = 3; }
    else if ((b & 0xF8) == 0xF0) { cp = b & 0x07; len = 4; }
    else { cp = 0xFFFD; len = 1; }
    if (len > 1) {
      if (i + len > s.size()) { cp = 0xFFFD; len = 1; }
      else {
        for (int k = 1; k < len; k++) {
          uint8_t cb = (uint8_t)s[i + k];
          if ((cb & 0xC0) != 0x80) { cp = 0xFFFD; len = k; break; }
          cp = (cp << 6) | (cb & 0x3F);
        }
      }
    }
    i += len;
    if (cp >= 0x10000) {
      cp -= 0x10000;
      out.push_back((char16_t)(0xD800 + (cp >> 10)));
      out.push_back((char16_t)(0xDC00 + (cp & 0x3FF)));
    } else out.push_back((char16_t)cp);
  }
  return out;
}
bool write_wide(GuestCtx& c, uint64_t at, const std::u16string& w, bool nul = true) {
  size_t bytes = (w.size() + (nul ? 1 : 0)) * 2;
  if (!guest_range(c, at, bytes)) return false;
  // One span probe + memcpy (was per-unit guest_write).
  if (!guest_span_ok(c, at, bytes, true)) {
    for (size_t i = 0; i < w.size(); i++)
      if (!guest_write(c, at + i * 2, (uint16_t)w[i])) return false;
    if (nul) guest_write(c, at + w.size() * 2, (uint16_t)0);
    return true;
  }
  std::memcpy(guest_ptr(c, at), w.data(), w.size() * 2);
  if (nul) { uint16_t z = 0; std::memcpy(guest_ptr(c, at + w.size() * 2), &z, 2); }
  return true;
}
bool write_narrow(GuestCtx& c, uint64_t at, const std::string& s, bool nul = true) {
  size_t bytes = s.size() + (nul ? 1 : 0);
  if (!guest_range(c, at, bytes)) return false;
  if (!guest_span_ok(c, at, bytes, true)) {
    for (size_t i = 0; i < s.size(); i++)
      if (!guest_write(c, at + i, (uint8_t)s[i])) return false;
    if (nul) guest_write(c, at + s.size(), (uint8_t)0);
    return true;
  }
  std::memcpy(guest_ptr(c, at), s.data(), s.size());
  if (nul) guest_ptr(c, at)[s.size()] = 0;
  return true;
}
// String-returning Win32 API helper: (buffer, sizeChars) in rcx/rdx style
// is handled by callers; here: returns length written excl. NUL, or
// required size incl. NUL when buffer too small (Get*DirectoryW style).
uint64_t return_wide_string(GuestCtx& c, uint64_t buf, uint64_t size,
                            const std::u16string& w) {
  if (!buf || size <= w.size()) {
    set_last_error(kErrInsufficientBuffer);
    return w.size() + 1;
  }
  write_wide(c, buf, w);
  return w.size();
}
double xmm0_double(GuestCtx& c) {
  double v; std::memcpy(&v, c.ymm[0], 8); return v;
}
float xmm0_float(GuestCtx& c) {
  float v; std::memcpy(&v, c.ymm[0], 4); return v;
}
double xmm1_double(GuestCtx& c) {
  double v; std::memcpy(&v, c.ymm[1], 8); return v;
}
float xmm1_float(GuestCtx& c) {
  float v; std::memcpy(&v, c.ymm[1], 4); return v;
}
void set_xmm0_double(GuestCtx& c, double v) { std::memcpy(c.ymm[0], &v, 8); }
void set_xmm0_float(GuestCtx& c, float v) { std::memcpy(c.ymm[0], &v, 4); }

// ---- CRT heap (malloc family + LocalAlloc share the guest bump heap) ----
// 16-byte header before the returned pointer: [size][magic]. free() is a
// no-op on the bump heap (memory is reclaimed with the guest image), but
// realloc copies the recorded size, and bad pointers are rejected.
constexpr uint64_t kHeapMagic = 0xD3C5BEEFCAFEull;
uint64_t heap_alloc(GuestCtx& c, uint64_t size, bool zero) {
  if (size > (1ull << 31)) return 0;
  uint64_t at = alloc_guest(c, size + 16);
  if (!at) return 0;
  guest_write(c, at, size);
  guest_write(c, at + 8, kHeapMagic);
  // Zero-fill even for malloc: the old 0xCD debug fill turned every
  // uninitialized guest field into a pattern pointer (0xcdcd...),
  // and the menu/gameplay sig11s dereference exactly such pattern
  // fields (0x8080..., 0xc8c8...). alloc_guest already callocs;
  // overwriting with a pattern only manufactured crashes. Null
  // fields are what guest null-checks expect. (2026-12-30)
  (void)zero;
  if (size) std::memset(c.mem + at + 16, 0, (size_t)size);
  return at + 16;
}
bool heap_size(GuestCtx& c, uint64_t ptr, uint64_t& size) {
  uint64_t magic = 0;
  return ptr >= 16 && guest_read(c, ptr - 16, size) &&
         guest_read(c, ptr - 8, magic) && magic == kHeapMagic;
}
void s_malloc(GuestCtx& c) { c.gpr[RAX] = heap_alloc(c, c.gpr[RCX], false); }
void s_calloc(GuestCtx& c) {
  uint64_t n = c.gpr[RCX], sz = c.gpr[RDX];
  if (sz && n > ~0ull / sz) { c.gpr[RAX] = 0; return; }
  c.gpr[RAX] = heap_alloc(c, n * sz, true);
}
void s_realloc(GuestCtx& c) {
  if (!c.gpr[RCX]) { c.gpr[RAX] = heap_alloc(c, c.gpr[RDX], false); return; }
  if (!c.gpr[RDX]) { c.gpr[RAX] = 0; return; }  // realloc(p,0) frees
  uint64_t old = 0;
  if (!heap_size(c, c.gpr[RCX], old)) { c.gpr[RAX] = 0; return; }
  uint64_t np = heap_alloc(c, c.gpr[RDX], false);
  if (np) std::memcpy(c.mem + np, c.mem + c.gpr[RCX],
                      (size_t)std::min(old, c.gpr[RDX]));
  c.gpr[RAX] = np;
}
void s_free(GuestCtx& c) { c.gpr[RAX] = 0; }
static int g_new_mode = 0;
void s_set_new_mode(GuestCtx& c) {
  int prev = g_new_mode;
  g_new_mode = (int)c.gpr[RCX];
  c.gpr[RAX] = (uint64_t)(int64_t)prev;
}
void s_local_alloc(GuestCtx& c) {  // (flags, bytes); LMEM_ZEROINIT=0x40
  c.gpr[RAX] = heap_alloc(c, c.gpr[RDX], (c.gpr[RCX] & 0x40) != 0);
}
void s_local_free(GuestCtx& c) {  // returns NULL on success
  uint64_t sz = 0;
  c.gpr[RAX] = (!c.gpr[RCX] || heap_size(c, c.gpr[RCX], sz)) ? 0 : c.gpr[RCX];
}
void s_co_task_mem_alloc(GuestCtx& c) { c.gpr[RAX] = heap_alloc(c, c.gpr[RCX], false); }
void s_co_task_mem_free(GuestCtx& c) { c.gpr[RAX] = 0; }

// ---- CRT math (xmm0/xmm1 in, xmm0 out; host libm semantics) ----
template <double (*F)(double)> void math1(GuestCtx& c) { set_xmm0_double(c, F(xmm0_double(c))); }
template <float (*F)(float)> void math1f(GuestCtx& c) { set_xmm0_float(c, F(xmm0_float(c))); }
template <double (*F)(double, double)> void math2(GuestCtx& c) {
  set_xmm0_double(c, F(xmm0_double(c), xmm1_double(c)));
}
template <float (*F)(float, float)> void math2f(GuestCtx& c) {
  set_xmm0_float(c, F(xmm0_float(c), xmm1_float(c)));
}
// sinf/cosf pair cache (audit 2027-01-02: millions/30s, guest
// pays two full libm calls for sin+cos of same angle). TLS
// 1-entry: sinf computes sincosf and caches cos by float bits;
// paired cosf hits. sincosf may differ <=1ulp from separate
// calls -- game math, labeled. -fno-math-errno (build flags)
// inlines sqrtf to fsqrt; errno domain semantics already dead
// (_setusermatherr handler never invoked).
extern "C" void sincosf(float, float*, float*);  // bionic/glibc libm; clang has no __builtin_sincosf (CI 53236339341)
static thread_local uint32_t g_sincos_bits = 0xffffffffu;
static thread_local float g_sincos_cos = 0;
void s_sinf(GuestCtx& c) {
  float x = xmm0_float(c), s, co;
  sincosf(x, &s, &co);
  uint32_t bits; std::memcpy(&bits, &x, 4);
  g_sincos_bits = bits; g_sincos_cos = co;
  set_xmm0_float(c, s);
}
void s_cosf(GuestCtx& c) {
  float x = xmm0_float(c);
  uint32_t bits; std::memcpy(&bits, &x, 4);
  if (bits == g_sincos_bits) { set_xmm0_float(c, g_sincos_cos); return; }
  float s, co; sincosf(x, &s, &co);
  g_sincos_bits = bits; g_sincos_cos = co;
  set_xmm0_float(c, co);
}
void s_frexp(GuestCtx& c) {  // (x, int* exp)
  int e = 0;
  double r = std::frexp(xmm0_double(c), &e);
  if (c.gpr[RDX]) guest_write(c, c.gpr[RDX], (int32_t)e);
  set_xmm0_double(c, r);
}
void s_modf(GuestCtx& c) {  // (x, double* intpart)
  double ip = 0;
  double r = std::modf(xmm0_double(c), &ip);
  if (c.gpr[RDX]) guest_write(c, c.gpr[RDX], ip);
  set_xmm0_double(c, r);
}
static uint64_t g_matherr_handler = 0;
void s_setusermatherr(GuestCtx& c) {
  uint64_t prev = g_matherr_handler;
  g_matherr_handler = c.gpr[RCX];
  c.gpr[RAX] = prev;
}

// ---- VCRUNTIME string search ----
// Bounded scans: an unterminated guest buffer must stop at the cap /
// first unmapped page and log, never walk the host into a fault
// (dispatch 11954180 after pak patch_008). Not-found is honest.
constexpr uint64_t kStrScanCap = 1ull << 20;  // units
void str_scan_stop(const char* fn, uint64_t at, uint64_t scanned) {
  static unsigned long logs = 0;
  if (logs++ < 64)
    std::fprintf(stderr,
        "checkpoint string_scan_stop fn=%s at=0x%llx scanned=%llu "
        "(unterminated/unmapped guest buffer, returning not-found)\n",
        fn, (unsigned long long)at, (unsigned long long)scanned);
}
void s_strchr(GuestCtx& c) {
  uint8_t want = (uint8_t)c.gpr[RDX];
  for (uint64_t i = 0; i < kStrScanCap; i++) {
    uint8_t b = 0;
    if (!guest_read(c, c.gpr[RCX] + i, b)) { str_scan_stop("strchr", c.gpr[RCX], i); c.gpr[RAX] = 0; return; }
    if (b == want) { c.gpr[RAX] = c.gpr[RCX] + i; return; }
    if (!b) { c.gpr[RAX] = 0; return; }
  }
  str_scan_stop("strchr", c.gpr[RCX], kStrScanCap); c.gpr[RAX] = 0;
}
void s_strrchr(GuestCtx& c) {
  uint8_t want = (uint8_t)c.gpr[RDX];
  uint64_t found = 0;
  for (uint64_t i = 0; i < kStrScanCap; i++) {
    uint8_t b = 0;
    if (!guest_read(c, c.gpr[RCX] + i, b)) { str_scan_stop("strrchr", c.gpr[RCX], i); break; }
    if (b == want) found = c.gpr[RCX] + i;
    if (!b) { c.gpr[RAX] = found; return; }
  }
  if (!found) str_scan_stop("strrchr", c.gpr[RCX], kStrScanCap);
  c.gpr[RAX] = found;
}
void s_memchr(GuestCtx& c) {
  uint8_t want = (uint8_t)c.gpr[RDX];
  uint64_t n = c.gpr[8];
  if (n > (64ull << 20) || !guest_range(c, c.gpr[RCX], (size_t)n) ||
      (c.identity_mem && n && !guest_span_ok(c, c.gpr[RCX], n, false))) {
    str_scan_stop("memchr", c.gpr[RCX], n); c.gpr[RAX] = 0; return;
  }
  const void* p = std::memchr(guest_ptr(c, c.gpr[RCX]), want, (size_t)n);
  c.gpr[RAX] = p ? c.gpr[RCX] + (uint64_t)((const uint8_t*)p - guest_ptr(c, c.gpr[RCX])) : 0;
}
void s_memcmp(GuestCtx& c) {
  uint64_t n = c.gpr[8];
  if (n > (64ull << 20) || !guest_range(c, c.gpr[RCX], (size_t)n) ||
      !guest_range(c, c.gpr[RDX], (size_t)n) ||
      (c.identity_mem && n && (!guest_span_ok(c, c.gpr[RCX], n, false) ||
          !guest_span_ok(c, c.gpr[RDX], n, false)))) {
    str_scan_stop("memcmp", c.gpr[RCX], n); c.gpr[RAX] = 0; return;
  }
  int r = std::memcmp(guest_ptr(c, c.gpr[RCX]), guest_ptr(c, c.gpr[RDX]), (size_t)n);
  c.gpr[RAX] = (uint64_t)(int64_t)r;
}
// Vergil freeze 2027-01-02 (lib 9d8248f presents=12886): guest
// string-search spin, wcsstr 1.77M/30s + memmove 1.51M/30s, reads
// frozen, no sig11 recovery in run. Old s_wcsstr/s_strstr copied
// haystack+needle into heap strings on EVERY call -- allocation +
// full copy per search made the loading lookup crawl. Search in
// place now: needle into a stack buffer, haystack scanned raw in
// mapped page chunks, no allocation. Distinct needles logged
// (capped) so a future stall names what the guest is searching for.
void log_search_needle(const char* fn, const std::string& needle) {
  static std::mutex mu; static std::unordered_set<std::string> seen;
  std::lock_guard<std::mutex> lk(mu);
  if (seen.size() >= 64 || !seen.insert(needle).second) return;
  std::fprintf(stderr, "checkpoint str_search fn=%s needle=%s\n", fn,
               needle.c_str());
  std::fflush(stderr);
}
void s_strstr(GuestCtx& c) {
  uint8_t probe = 0;
  if (!guest_read(c, c.gpr[RCX], probe) || !guest_read(c, c.gpr[RDX], probe)) {
    str_scan_stop("strstr", c.gpr[RCX], 0); c.gpr[RAX] = 0; return;
  }
  char needle[512]; size_t nlen = 0;
  while (nlen < sizeof(needle) - 1) {
    uint8_t v = 0;
    if (!guest_read(c, c.gpr[RDX] + nlen, v) || !v) break;
    needle[nlen++] = (char)v;
  }
  needle[nlen] = 0;
  if (!nlen) { c.gpr[RAX] = c.gpr[RCX]; return; }
  log_search_needle("strstr", std::string(needle, nlen));
  uint64_t scanned = 0;
  while (scanned < kStrScanCap) {
    uint64_t cur = c.gpr[RCX] + scanned;
    if (c.identity_mem && !guest_page_mapped(cur)) break;
    size_t chunk = (size_t)std::min<uint64_t>(kStrScanCap - scanned, 0x1000);
    if (c.identity_mem) chunk = std::min(chunk, (size_t)(0x1000 - (cur & 0xFFF)));
    const char* p = (const char*)guest_ptr(c, cur);
    for (size_t i = 0; i < chunk; i++) {
      if (!p[i]) { c.gpr[RAX] = 0; return; }
      if (p[i] != needle[0]) continue;
      size_t j = 1;
      while (j < nlen) {
        uint8_t v = 0;
        if (!guest_read(c, cur + i + j, v) || v != (uint8_t)needle[j]) break;
        j++;
      }
      if (j == nlen) { c.gpr[RAX] = cur + i; return; }
    }
    scanned += chunk;
  }
  str_scan_stop("strstr", c.gpr[RCX], scanned);
  c.gpr[RAX] = 0;
}
void s_wcschr(GuestCtx& c) {
  uint16_t want = (uint16_t)c.gpr[RDX];
  for (uint64_t i = 0; i < kStrScanCap; i++) {
    uint16_t v = 0;
    if (!guest_read(c, c.gpr[RCX] + i * 2, v)) { str_scan_stop("wcschr", c.gpr[RCX], i); c.gpr[RAX] = 0; return; }
    if (v == want) { c.gpr[RAX] = c.gpr[RCX] + i * 2; return; }
    if (!v) { c.gpr[RAX] = 0; return; }
  }
  str_scan_stop("wcschr", c.gpr[RCX], kStrScanCap); c.gpr[RAX] = 0;
}
void s_wcsrchr(GuestCtx& c) {
  uint16_t want = (uint16_t)c.gpr[RDX];
  uint64_t found = 0;
  for (uint64_t i = 0; i < kStrScanCap; i++) {
    uint16_t v = 0;
    if (!guest_read(c, c.gpr[RCX] + i * 2, v)) { str_scan_stop("wcsrchr", c.gpr[RCX], i); break; }
    if (v == want) found = c.gpr[RCX] + i * 2;
    if (!v) { c.gpr[RAX] = found; return; }
  }
  if (!found) str_scan_stop("wcsrchr", c.gpr[RCX], kStrScanCap);
  c.gpr[RAX] = found;
}
void s_wcsstr(GuestCtx& c) {
  uint16_t probe = 0;
  if (!guest_read(c, c.gpr[RCX], probe) || !guest_read(c, c.gpr[RDX], probe)) {
    str_scan_stop("wcsstr", c.gpr[RCX], 0); c.gpr[RAX] = 0; return;
  }
  uint16_t needle[512]; size_t nlen = 0;
  while (nlen < 511) {
    uint16_t v = 0;
    if (!guest_read(c, c.gpr[RDX] + nlen * 2, v) || !v) break;
    needle[nlen++] = v;
  }
  if (!nlen) { c.gpr[RAX] = c.gpr[RCX]; return; }
  {
    std::string narrow;
    for (size_t i = 0; i < nlen && i < 128; i++)
      narrow.push_back(needle[i] < 0x80 ? (char)needle[i] : '?');
    log_search_needle("wcsstr", narrow);
  }
  uint64_t scanned = 0;  // units
  while (scanned < kStrScanCap) {
    uint64_t cur = c.gpr[RCX] + scanned * 2;
    if (c.identity_mem && !guest_page_mapped(cur)) break;
    size_t chunk = (size_t)std::min<uint64_t>(kStrScanCap - scanned, 0x800);
    if (c.identity_mem) {
      size_t to_page = (0x1000 - (size_t)(cur & 0xFFF)) / 2;
      if (!to_page) {  // unit straddles page: checked single step
        uint16_t v = 0;
        if (!guest_read(c, cur, v) || !v) { c.gpr[RAX] = 0; return; }
        scanned++; continue;
      }
      chunk = std::min(chunk, to_page);
    }
    const uint16_t* p = (const uint16_t*)guest_ptr(c, cur);
    for (size_t i = 0; i < chunk; i++) {
      if (!p[i]) { c.gpr[RAX] = 0; return; }
      if (p[i] != needle[0]) continue;
      size_t j = 1;
      while (j < nlen) {
        uint16_t v = 0;
        if (!guest_read(c, cur + (i + j) * 2, v) || v != needle[j]) break;
        j++;
      }
      if (j == nlen) { c.gpr[RAX] = cur + i * 2; return; }
    }
    scanned += chunk;
  }
  str_scan_stop("wcsstr", c.gpr[RCX], scanned);
  c.gpr[RAX] = 0;
}

// ---- KERNEL32 module / process misc ----
const char* const kKnownModules[] = {
      "kernel32.dll", "user32.dll", "gdi32.dll", "advapi32.dll", "ole32.dll",
      "oleaut32.dll", "shell32.dll", "winmm.dll", "ws2_32.dll", "winhttp.dll",
      "d3d11.dll", "d3d12.dll", "dxgi.dll", "vcruntime140.dll",
      "msvcp140.dll", "concrt140.dll", "ucrtbase.dll", "steam_api64.dll",
      "dbghelp.dll", "setupapi.dll", "hid.dll", "mfplat.dll",
      "mfreadwrite.dll", "xinput1_3.dll", "dinput8.dll", "imm32.dll",
      "iphlpapi.dll", "amd_ags_x64.dll", "ntdll.dll", "xaudio2_9.dll",
      "xaudio2_8.dll", "xaudio2_7.dll", "xaudio2_9redist.dll",
      "xaudio2redist.dll", "x3daudio1_7.dll", "xapofx1_5.dll",
      "mmdevapi.dll", "dsound.dll", "avrt.dll", "bcrypt.dll",
      "kernelbase.dll", "combase.dll", "rpcrt4.dll", "shcore.dll",
      "propsys.dll", "audioses.dll", "ksuser.dll", "mf.dll",
      "powrprof.dll", "cfgmgr32.dll", "sechost.dll",
      "x3daudio1_0.dll", "x3daudio1_1.dll", "x3daudio1_2.dll",
      "x3daudio1_3.dll", "x3daudio1_4.dll", "x3daudio1_5.dll",
      "x3daudio1_6.dll", "xapofx1_0.dll", "xapofx1_1.dll",
      "xapofx1_2.dll", "xapofx1_3.dll", "xapofx1_4.dll",
      // Dynamic-load category a RE Engine title probes at init:
      // shader compiler, NVAPI, newer XInput/GameInput, text/imaging,
      // crypto/session, sockets helpers, GL/Vulkan loaders, MF core.
      // LoadLibrary must succeed (they exist on Win10) and exports
      // fail honestly, instead of ERROR_MOD_NOT_FOUND aborting the
      // probing subsystem (audio included) before it starts.
      "d3dcompiler_47.dll", "d3dcompiler_43.dll", "nvapi64.dll",
      "xinput1_4.dll", "xinput9_1_0.dll", "gameinput.dll",
      "dwrite.dll", "d2d1.dll", "windowscodecs.dll", "crypt32.dll",
      "secur32.dll", "userenv.dll", "profapi.dll", "dnsapi.dll",
      "mswsock.dll", "rasapi32.dll", "winspool.drv", "opengl32.dll",
      "vulkan-1.dll", "d3d9.dll", "d3d10.dll", "dxcore.dll",
      "mfcore.dll", "evr.dll", "vcomp140.dll", "xaudio2_8redist.dll",
      "directml.dll", "d3d12core.dll", "dxcompiler.dll", "dwmapi.dll",
      "shlwapi.dll", "winmmbase.dll", "rtworkq.dll", "quartz.dll"};
bool known_module(const std::string& lower_name) {
  if (lower_name.rfind("api-ms-win-", 0) == 0 ||
      lower_name.rfind("ext-ms-win-", 0) == 0) return true;
  for (const char* k : kKnownModules) if (lower_name == k) return true;
  return false;
}
uint64_t module_base(const std::string& lower_name) {
  uint64_t hash = 1469598103934665603ull;
  for (char ch : lower_name) { hash ^= (uint8_t)ch; hash *= 1099511628211ull; }
  return 0x7FF000000000ull | (hash & 0xFFFFF000ull);
}
/* Module base -> leaf registry: LoadLibrary/GetModuleHandleEx record
 * it, and every known module's hashed base is pre-seeded so a base
 * minted by win32_shim's GetModuleHandle (same hash, no registry)
 * still resolves. GetProcAddress names the module from this instead
 * of guessing, and rejects bases nobody minted. */
std::unordered_map<uint64_t, std::string>& module_registry() {
  static std::unordered_map<uint64_t, std::string> m;
  if (m.empty())
    for (const char* k : kKnownModules) m[module_base(k)] = k;
  return m;
}
std::string module_leaf(std::string name) {
  for (char& ch : name) {
    if (ch == '/') ch = '\\';
    ch = (char)std::tolower((uint8_t)ch);
  }
  size_t slash = name.find_last_of('\\');
  if (slash != std::string::npos) name = name.substr(slash + 1);
  if (name.find('.') == std::string::npos) name += ".dll";
  return name;
}
void load_library_impl(GuestCtx& c, const std::string& raw) {
  std::string leaf = module_leaf(raw);
  if (!known_module(leaf)) {
    std::fprintf(stderr, "checkpoint module LoadLibrary %s NOT_FOUND\n",
                 leaf.c_str());
    // Gate line on FAILURE too: the old log only fired on xaudio2*
    // success, so a failed/never-attempted load was invisible.
    wwise_gate("load_library", (leaf + " ok=0").c_str(), 0);
    audio_attempt("LoadLibrary", leaf.c_str(), 0);
    diag_fail("loadlibrary", leaf.c_str());
    set_last_error(kErrModNotFound); c.gpr[RAX] = 0; return;
  }
  c.gpr[RAX] = module_base(leaf);
  module_registry()[c.gpr[RAX]] = leaf;
  gate_module_mark_loaded(leaf.c_str());
  // Every load, not just xaudio2*: the ordered gate sequence
  // (verify_version -> load_library -> get_proc_address ->
  // co_create/xaudio2_create) is what settles where sink init
  // stopped. Win10 reported (10.0.19045) so XAudio2_9 is the
  // expected pick; absence of any load_library xaudio2 line after
  // verify_version means the branch never reached the sink.
  wwise_gate("load_library", (leaf + " ok=1 win=10.0.19045").c_str(),
             c.gpr[RAX]);
  audio_attempt("LoadLibrary", leaf.c_str(), c.gpr[RAX]);
  static unsigned long logs = 0;
  bool audio_mod = leaf.find("xaudio") != std::string::npos ||
                   leaf == "dsound.dll" || leaf == "avrt.dll" ||
                   leaf == "mmdevapi.dll";
  if (audio_mod || logs++ < 64)
    if (leaf == "steam_api64.dll") {
      // Presence only: the real DLL entry is never executed (it
      // crashed the lazy-JIT route); SteamAPI_* stay offline shims.
      bool present = false;
      for (const char* var : {"GAME_DIR", "DMC5RT_GAME_DIR",
                              "DMC5RT_EXE_DIR"}) {
        const char* d = std::getenv(var);
        if (!d || !*d) continue;
        std::string cand = std::string(d) + "/steam_api64.dll";
        FILE* f = std::fopen(cand.c_str(), "rb");
        if (f) { present = true; std::fclose(f); break; }
      }
      if (!present)
        for (const char* d : {"guest_fs/steam_api64.dll",
                              "/sdcard/Download/steam_api64.dll"}) {
          FILE* f = std::fopen(d, "rb");
          if (f) { present = true; std::fclose(f); break; }
        }
      std::fprintf(stderr,
                   "checkpoint steam dll_present=%d entry_executed=0\n",
                   present ? 1 : 0);
    }
    std::fprintf(stderr, "checkpoint module LoadLibrary %s base=0x%llx\n",
                 leaf.c_str(), (unsigned long long)c.gpr[RAX]);
}
void s_load_library_a(GuestCtx& c) { load_library_impl(c, read_narrow(c, c.gpr[RCX])); }
void s_load_library_w(GuestCtx& c) {
  load_library_impl(c, wide_to_utf8(read_wide(c, c.gpr[RCX])));
}
void s_free_library(GuestCtx& c) {
  bool ok = (c.gpr[RCX] & ~0xFFFFF000ull) == 0x7FF000000000ull;
  if (!ok) set_last_error(kErrModNotFound);
  c.gpr[RAX] = ok ? 1 : 0;
}
void get_module_handle_ex_impl(GuestCtx& c, const std::string& raw,
                               bool has_name) {
  // (flags, nameOrAddress, outModule). Real semantics: a known but
  // never-loaded dynamic module (xaudio2_9 before LoadLibrary) is
  // ERROR_MOD_NOT_FOUND -- handing back a base made probe-then-load
  // callers skip LoadLibrary entirely (absent wwise_gate load line
  // on device, xaudio2=0). FROM_ADDRESS resolves a code address.
  uint32_t flags = (uint32_t)c.gpr[RCX];
  if (!c.gpr[8]) { set_last_error(kErrInvalidParameter); c.gpr[RAX] = 0; return; }
  guest_write(c, c.gpr[8], (uint64_t)0);
  uint64_t base = 0;
  std::string detail;
  if (flags & 4) {  // GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS
    uint64_t at = c.gpr[RDX];
    auto mit = module_registry().find(at & ~0xFFFFFull);
    if (c.image_base && at >= c.image_base && at < c.image_base + 0x10000000ull)
      base = c.image_base;
    else if (mit != module_registry().end() &&
             gate_module_loaded(mit->second.c_str()))
      base = mit->first;
    detail = "from_address";
  } else if (!has_name) {
    base = c.image_base ? c.image_base : 0x140000000ull;
    detail = "(main)";
  } else {
    std::string leaf = module_leaf(raw);
    detail = leaf;
    if (known_module(leaf) && gate_module_loaded(leaf.c_str())) {
      base = module_base(leaf);
      module_registry()[base] = leaf;
    }
  }
  wwise_gate("get_module_handle", ("ex " + detail).c_str(), base);
  audio_attempt("GetModuleHandleEx", detail.c_str(), base);
  if (!base) { set_last_error(kErrModNotFound); c.gpr[RAX] = 0; return; }
  guest_write(c, c.gpr[8], base);
  c.gpr[RAX] = 1;
}
void s_get_module_handle_ex_a(GuestCtx& c) {
  get_module_handle_ex_impl(
      c, c.gpr[RDX] && !(c.gpr[RCX] & 4) ? read_narrow(c, c.gpr[RDX]) : "",
      c.gpr[RDX] != 0);
}
void s_get_module_handle_ex_w(GuestCtx& c) {
  get_module_handle_ex_impl(
      c, c.gpr[RDX] && !(c.gpr[RCX] & 4)
             ? wide_to_utf8(read_wide(c, c.gpr[RDX])) : "",
      c.gpr[RDX] != 0);
}
void s_get_proc_address(GuestCtx& c) {  // (module, nameOrOrdinal)
  uint8_t first = 0;
  std::string name;
  if (c.gpr[RDX] < 0x10000 &&
      !(guest_read(c, c.gpr[RDX], first) &&
        (std::isalpha(first) || first == '_'))) {
    // Ordinal export: resolve via the ordinal:N registration
    // (WS2_32 whole surface is ordinal-imported; dispatch 5481).
    name = "ordinal:" + std::to_string(c.gpr[RDX] & 0xffff);
  } else {
    name = read_narrow(c, c.gpr[RDX]);
  }
  auto mit = module_registry().find(c.gpr[RCX]);
  bool main_module = c.gpr[RCX] == (c.image_base ? c.image_base
                                                  : 0x140000000ull);
  std::string module = mit != module_registry().end() ? mit->second
                       : main_module ? "devilmaycry5.exe" : "?";
  ShimFn fn = mit != module_registry().end()
                  ? find_shim(module.c_str(), name.c_str())
                  : nullptr;
  if (!fn) fn = find_shim_by_name(name.c_str());
  static unsigned long logs = 0;
  bool audio_mod = module.find("xaudio") != std::string::npos ||
                   module == "dsound.dll" || module == "avrt.dll" ||
                   module == "mmdevapi.dll" ||
                   name.find("Audio") != std::string::npos ||
                   name.find("AvSet") != std::string::npos;
  if (audio_mod || !fn || logs++ < 64)
    std::fprintf(stderr,
                 "checkpoint module GetProcAddress %s!%s module=0x%llx %s\n",
                 module.c_str(), name.c_str(),
                 (unsigned long long)c.gpr[RCX],
                 fn ? "found" : "NOT_FOUND");
  audio_attempt("GetProcAddress", (module + "!" + name).c_str(),
                fn ? 1 : 0);
  if (audio_mod || !fn)
    wwise_gate("get_proc_address",
               (module + "!" + name + (fn ? " ok=1" : " ok=0")).c_str(),
               fn ? 1 : 0);
  if (!fn) { diag_fail("getproc", (module + "!" + name).c_str());
             set_last_error(kErrProcNotFound); c.gpr[RAX] = 0; return; }
  static std::mutex m;
  static std::unordered_map<ShimFn, uint64_t> addrs;
  std::lock_guard<std::mutex> g(m);
  auto it = addrs.find(fn);
  if (it == addrs.end()) {
    uint64_t at = 0x7FF200000000ull + (uint64_t)addrs.size() * 16;
    register_guest_fn(at, fn);
    it = addrs.emplace(fn, at).first;
  }
  c.gpr[RAX] = it->second;
}
std::string module_file_path(GuestCtx& c, uint64_t mod) {
  // Per-module path: always answering the exe path fails a caller
  // checking its xaudio2_9 handle really lives in System32.
  if (!mod || mod == (c.image_base ? c.image_base : 0x140000000ull))
    return "C:\\Games\\DevilMayCry5\\DevilMayCry5.exe";
  auto it = module_registry().find(mod);
  if (it == module_registry().end()) return "";
  return "C:\\Windows\\System32\\" + it->second;
}
void s_get_module_file_name_w(GuestCtx& c) {  // (module, buffer, size)
  std::string path = module_file_path(c, c.gpr[RCX]);
  if (path.empty()) { set_last_error(kErrModNotFound); c.gpr[RAX] = 0; return; }
  c.gpr[RAX] = return_wide_string(c, c.gpr[RDX], c.gpr[8],
                                  utf8_to_wide(path));
}
uint64_t return_narrow_string(GuestCtx& c, uint64_t buf, uint64_t size,
                              const char* text) {
  size_t n = std::strlen(text);
  if (!buf || !size) return n + 1;
  size_t w = std::min<size_t>(n, (size_t)size - 1);
  for (size_t i = 0; i < w; i++) guest_write(c, buf + i, (uint8_t)text[i]);
  guest_write(c, buf + w, (uint8_t)0);
  return w;
}
void s_get_module_file_name_a(GuestCtx& c) {
  std::string path = module_file_path(c, c.gpr[RCX]);
  if (path.empty()) { set_last_error(kErrModNotFound); c.gpr[RAX] = 0; return; }
  c.gpr[RAX] = return_narrow_string(c, c.gpr[RDX], c.gpr[8], path.c_str());
}
void s_get_current_directory_a(GuestCtx& c) {
  c.gpr[RAX] = return_narrow_string(c, c.gpr[RDX], c.gpr[RCX],
                                    "C:\\Games\\DevilMayCry5");
}
void s_get_system_directory_a(GuestCtx& c) {
  c.gpr[RAX] = return_narrow_string(c, c.gpr[RCX], c.gpr[RDX],
                                    "C:\\Windows\\System32");
}
void s_get_windows_directory_w(GuestCtx& c) {
  c.gpr[RAX] = return_wide_string(c, c.gpr[RCX], c.gpr[RDX],
                                  utf8_to_wide("C:\\Windows"));
}
void s_get_windows_directory_a(GuestCtx& c) {
  c.gpr[RAX] = return_narrow_string(c, c.gpr[RCX], c.gpr[RDX], "C:\\Windows");
}
void s_get_temp_path_w(GuestCtx& c) {  // (size, buffer)
  c.gpr[RAX] = return_wide_string(
      c, c.gpr[RDX], c.gpr[RCX],
      utf8_to_wide("C:\\Users\\Player\\AppData\\Local\\Temp\\"));
}
void s_get_temp_path_a(GuestCtx& c) {
  c.gpr[RAX] = return_narrow_string(
      c, c.gpr[RDX], c.gpr[RCX],
      "C:\\Users\\Player\\AppData\\Local\\Temp\\");
}
void s_get_system_directory_w(GuestCtx& c) {
  c.gpr[RAX] = return_wide_string(c, c.gpr[RCX], c.gpr[RDX],
                                  utf8_to_wide("C:\\Windows\\System32"));
}
void s_get_current_directory_w(GuestCtx& c) {
  c.gpr[RAX] = return_wide_string(
      c, c.gpr[RDX], c.gpr[RCX],
      utf8_to_wide("C:\\Games\\DevilMayCry5"));
}
void s_get_computer_name_w(GuestCtx& c) {  // (buffer, sizeInOut)
  uint32_t size = 0;
  if (c.gpr[RDX]) guest_read(c, c.gpr[RDX], size);
  std::u16string name = utf8_to_wide("DMC5RT");
  if (!c.gpr[RCX] || size <= name.size()) {
    if (c.gpr[RDX]) guest_write(c, c.gpr[RDX], (uint32_t)name.size() + 1);
    set_last_error(kErrInsufficientBuffer); c.gpr[RAX] = 0; return;
  }
  write_wide(c, c.gpr[RCX], name);
  if (c.gpr[RDX]) guest_write(c, c.gpr[RDX], (uint32_t)name.size());
  c.gpr[RAX] = 1;
}
// A/Ex variants: W forms were correct (GetUserName size includes
// NUL, GetComputerName size excludes it -- both per MSDN), but a
// GetProcAddress probe for the A form found nothing.
void s_get_computer_name_a(GuestCtx& c) {  // (buffer, sizeInOut)
  uint32_t size = 0;
  if (c.gpr[RDX]) guest_read(c, c.gpr[RDX], size);
  const char* name = "DMC5RT";
  size_t n = std::strlen(name);
  if (!c.gpr[RCX] || size <= n) {
    if (c.gpr[RDX]) guest_write(c, c.gpr[RDX], (uint32_t)n + 1);
    set_last_error(kErrInsufficientBuffer); c.gpr[RAX] = 0; return;
  }
  for (size_t i = 0; i <= n; i++) guest_write(c, c.gpr[RCX] + i, (uint8_t)name[i]);
  if (c.gpr[RDX]) guest_write(c, c.gpr[RDX], (uint32_t)n);
  c.gpr[RAX] = 1;
}
template <bool W> void s_get_computer_name_ex(GuestCtx& c) {
  // (format, buffer, sizeInOut): every format is the local name.
  uint32_t size = 0;
  if (c.gpr[8]) guest_read(c, c.gpr[8], size);
  const char* name = "DMC5RT";
  size_t n = std::strlen(name);
  if (!c.gpr[RDX] || size <= n) {
    if (c.gpr[8]) guest_write(c, c.gpr[8], (uint32_t)n + 1);
    set_last_error(kErrInsufficientBuffer); c.gpr[RAX] = 0; return;
  }
  for (size_t i = 0; i <= n; i++) {
    if (W) guest_write(c, c.gpr[RDX] + i * 2, (uint16_t)(uint8_t)name[i]);
    else guest_write(c, c.gpr[RDX] + i, (uint8_t)name[i]);
  }
  if (c.gpr[8]) guest_write(c, c.gpr[8], (uint32_t)n);
  c.gpr[RAX] = 1;
}
void s_get_command_line_w(GuestCtx& c) {
  static std::mutex m;
  static std::unordered_map<const uint8_t*, uint64_t> slots;
  std::lock_guard<std::mutex> g(m);
  auto it = slots.find(c.mem);
  if (it == slots.end()) {
    uint64_t at = alloc_guest(c, 512);
    if (at) write_wide(c, at, utf8_to_wide(
        "\"C:\\Games\\DevilMayCry5\\DevilMayCry5.exe\""));
    it = slots.emplace(c.mem, at).first;
  }
  c.gpr[RAX] = it->second;
}
void s_get_startup_info_w(GuestCtx& c) {  // STARTUPINFOW, cb at +0
  if (!guest_range(c, c.gpr[RCX], 104)) { c.gpr[RAX] = 0; return; }
  std::memset(c.mem + c.gpr[RCX], 0, 104);
  guest_write(c, c.gpr[RCX], (uint32_t)104);
  c.gpr[RAX] = 0;
}
void s_get_system_info(GuestCtx& c) {
  if (!guest_range(c, c.gpr[RCX], 48)) { c.gpr[RAX] = 0; return; }
  std::memset(c.mem + c.gpr[RCX], 0, 48);
  unsigned n = std::thread::hardware_concurrency();
  if (!n) n = 8;
  guest_write(c, c.gpr[RCX] + 0, (uint16_t)9);       // AMD64
  guest_write(c, c.gpr[RCX] + 4, (uint32_t)4096);    // page size
  guest_write(c, c.gpr[RCX] + 8, (uint64_t)0x10000);
  guest_write(c, c.gpr[RCX] + 16, (uint64_t)0x7FFFFFFFFFFFull);
  guest_write(c, c.gpr[RCX] + 24, n >= 64 ? ~0ull : ((1ull << n) - 1));
  guest_write(c, c.gpr[RCX] + 32, (uint32_t)n);
  guest_write(c, c.gpr[RCX] + 36, (uint32_t)8664);   // PROCESSOR_AMD_X8664
  guest_write(c, c.gpr[RCX] + 40, (uint32_t)65536);
  guest_write(c, c.gpr[RCX] + 44, (uint16_t)6);
  std::fprintf(stderr,"checkpoint sched GetSystemInfo processors=%u mask=0x%llx\n",
      n, (unsigned long long)(n >= 64 ? ~0ull : ((1ull << n) - 1)));
  { char d[80]; std::snprintf(d, sizeof d, "GetSystemInfo processors=%u", n);
    wwise_gate("scheduler", d, n); }
  c.gpr[RAX] = 0;
}
void s_global_memory_status_ex(GuestCtx& c) {
  uint32_t len = 0;
  if (!c.gpr[RCX] || !guest_read(c, c.gpr[RCX], len) || len < 64) {
    set_last_error(kErrInvalidParameter); c.gpr[RAX] = 0; return;
  }
  uint64_t total = 8ull << 30, avail = 4ull << 30;
#if defined(__unix__) || defined(__ANDROID__)
  struct sysinfo si {};
  if (sysinfo(&si) == 0 && si.totalram) {
    total = (uint64_t)si.totalram * si.mem_unit;
    avail = (uint64_t)si.freeram * si.mem_unit;
  }
#endif
  uint32_t load = total ? (uint32_t)(100 - avail * 100 / total) : 0;
  guest_write(c, c.gpr[RCX] + 4, load);
  guest_write(c, c.gpr[RCX] + 8, total);
  guest_write(c, c.gpr[RCX] + 16, avail);
  guest_write(c, c.gpr[RCX] + 24, total);
  guest_write(c, c.gpr[RCX] + 32, avail);
  guest_write(c, c.gpr[RCX] + 40, (uint64_t)0x7FFFFFFFFFFFull);
  guest_write(c, c.gpr[RCX] + 48, (uint64_t)0x7FFFFFFFFFFFull);
  guest_write(c, c.gpr[RCX] + 56, (uint64_t)0);
  c.gpr[RAX] = 1;
}
std::filesystem::path guest_root();
void s_get_disk_free_space_ex_w(GuestCtx& c) {
  // (dir, freeAvail, total, totalFree)
  uint64_t total = 64ull << 30, freeb = 32ull << 30;
#if defined(__unix__) || defined(__ANDROID__)
  struct statvfs sv {};
  std::error_code ec;
  std::filesystem::create_directories(guest_root(), ec);
  if (statvfs(guest_root().c_str(), &sv) == 0) {
    total = (uint64_t)sv.f_blocks * sv.f_frsize;
    freeb = (uint64_t)sv.f_bavail * sv.f_frsize;
  }
#endif
  if (c.gpr[RDX]) guest_write(c, c.gpr[RDX], freeb);
  if (c.gpr[8]) guest_write(c, c.gpr[8], total);
  if (c.gpr[9]) guest_write(c, c.gpr[9], freeb);
  c.gpr[RAX] = 1;
}
void locale_string(GuestCtx& c, uint32_t type, uint64_t buf, uint64_t size) {
  // LOCALE_SNAME=0x5c, SLANGUAGE=0x2, SISO639LANGNAME=0x59, IDEFAULTLANGUAGE=0x9
  const char* s = "en-US";
  if (type == 0x2) s = "English (United States)";
  else if (type == 0x59) s = "en";
  else if (type == 0x5a) s = "US";
  else if (type == 0x9 || type == 0x19) s = "0409";
  std::u16string w = utf8_to_wide(s);
  if (!buf) { c.gpr[RAX] = w.size() + 1; return; }
  if (size <= w.size()) {
    set_last_error(kErrInsufficientBuffer);
    c.gpr[RAX] = 0; return;
  }
  write_wide(c, buf, w);
  c.gpr[RAX] = w.size() + 1;  // includes NUL per Win32
}
void s_get_locale_info_w(GuestCtx& c) {  // (locale, type, buf, size)
  locale_string(c, (uint32_t)c.gpr[RDX], c.gpr[8], c.gpr[9]);
}
void s_get_locale_info_ex(GuestCtx& c) {  // (name, type, buf, size)
  locale_string(c, (uint32_t)c.gpr[RDX], c.gpr[8], c.gpr[9]);
}
void s_get_user_default_lang_id(GuestCtx& c) { c.gpr[RAX] = 0x0409; }
void s_get_time_zone_information(GuestCtx& c) {
  if (!guest_range(c, c.gpr[RCX], 172)) { c.gpr[RAX] = 0xffffffffull; return; }
  std::memset(c.mem + c.gpr[RCX], 0, 172);
  int32_t bias = 0;
#if defined(__unix__) || defined(__ANDROID__)
  std::time_t t = std::time(nullptr);
  std::tm tm {};
  if (localtime_r(&t, &tm)) bias = -(int32_t)(tm.tm_gmtoff / 60);
#endif
  guest_write(c, c.gpr[RCX], bias);
  write_wide(c, c.gpr[RCX] + 4, utf8_to_wide("UTC"));
  write_wide(c, c.gpr[RCX] + 88, utf8_to_wide("UTC"));
  c.gpr[RAX] = 1;  // TIME_ZONE_ID_STANDARD
}
void s_is_processor_feature_present(GuestCtx& c) {
  // x64 baseline the lifter guarantees (SSE/SSE2/SSE3/SSSE3 via helpers);
  // AVX not claimed (VEX surface is 19 insns, handled separately).
  static const uint32_t yes[] = {0, 1, 2, 3, 5, 6, 7, 8, 9, 10, 11, 12, 13, 36};
  bool ok = false;
  for (uint32_t f : yes) ok = ok || (uint32_t)c.gpr[RCX] == f;
  c.gpr[RAX] = ok ? 1 : 0;
}
void s_initialize_slist_head(GuestCtx& c) {
  if (guest_range(c, c.gpr[RCX], 16))
    std::memset(c.mem + c.gpr[RCX], 0, 16);
  c.gpr[RAX] = 0;
}
void s_ver_set_condition_mask(GuestCtx& c) {  // (mask, type, condition)
  uint64_t mask = c.gpr[RCX];
  uint32_t type = (uint32_t)c.gpr[RDX], cond = (uint32_t)c.gpr[8];
  int shift = -1;
  for (int i = 0; i < 8; i++) if (type == (1u << i)) shift = i * 3;
  if (shift < 0 || cond > 7) { c.gpr[RAX] = mask; return; }
  mask &= ~(7ull << shift);
  mask |= (uint64_t)cond << shift;
  c.gpr[RAX] = mask;
}
bool ver_compare(uint32_t have, uint32_t want, uint32_t cond) {
  switch (cond) {  // VER_EQUAL..VER_AND
    case 1: return have == want;
    case 2: return have > want;
    case 3: return have >= want;
    case 4: return have < want;
    case 5: return have <= want;
    case 6: return (have & want) == want;
    case 7: return (have | want) != 0;
    default: return true;
  }
}
// Reported OS matches VerifyVersionInfoW: Windows 10.0 build 19045.
bool fill_os_version(GuestCtx& c, bool wide) {
  uint32_t size = 0;
  uint32_t full = wide ? 284 : 156;  // OSVERSIONINFOEX W/A sizes
  if (!guest_read(c, c.gpr[RCX], size) || size < 20 ||
      !guest_range(c, c.gpr[RCX], size < full ? size : full)) return false;
  uint64_t at = c.gpr[RCX];
  guest_write(c, at + 4, (uint32_t)10);     // major
  guest_write(c, at + 8, (uint32_t)0);      // minor
  guest_write(c, at + 12, (uint32_t)19045); // build
  guest_write(c, at + 16, (uint32_t)2);     // VER_PLATFORM_WIN32_NT
  uint64_t csd = at + 20, csd_bytes = wide ? 256 : 128;
  if (size >= 20 + csd_bytes)
    for (uint64_t i = 0; i < csd_bytes; i++) guest_write(c, csd + i, (uint8_t)0);
  if (size >= full) {  // OSVERSIONINFOEX tail (A tail is at 148, not
    // 276: the old wide-only offsets left the A struct's service-pack/
    // suite/product bytes as caller garbage)
    uint64_t tail = at + (wide ? 276 : 148);
    guest_write(c, tail, (uint16_t)0);      // service pack major
    guest_write(c, tail + 2, (uint16_t)0);  // service pack minor
    guest_write(c, tail + 4, (uint16_t)0);  // suite mask
    guest_write(c, tail + 6, (uint8_t)1);   // workstation
    guest_write(c, tail + 7, (uint8_t)0);
  }
  return true;
}
void s_rtl_get_version(GuestCtx& c) {  // NTSTATUS, wide struct
  c.gpr[RAX] = fill_os_version(c, true) ? 0 : 0xC000000Dull;  // STATUS_INVALID_PARAMETER
  wwise_gate("get_version", "RtlGetVersion win=10.0.19045", c.gpr[RAX]);
}
void s_get_version_ex_w(GuestCtx& c) {
  bool ok = fill_os_version(c, true);
  if (!ok) set_last_error(kErrInvalidParameter);
  c.gpr[RAX] = ok ? 1 : 0;
  wwise_gate("get_version", "GetVersionExW win=10.0.19045", c.gpr[RAX]);
}
void s_get_version_ex_a(GuestCtx& c) {
  bool ok = fill_os_version(c, false);
  if (!ok) set_last_error(kErrInvalidParameter);
  c.gpr[RAX] = ok ? 1 : 0;
  wwise_gate("get_version", "GetVersionExA win=10.0.19045", c.gpr[RAX]);
}
void s_get_version(GuestCtx& c) {
  c.gpr[RAX] = (19045ull << 16) | 10;  // major10 minor0 build19045
  wwise_gate("get_version", "GetVersion win=10.0.19045", c.gpr[RAX]);
}
void s_d3dkmt_not_supported(GuestCtx& c) {
  c.gpr[RAX] = 0xC00000BBull;  // STATUS_NOT_SUPPORTED
}
// Synthetic WDDM adapter (dispatch 5372): NOT_SUPPORTED from
// OpenAdapterFromDeviceName left the caller's driver-path string
// empty, and its path-normalize length math underflowed every run
// even after SetupDi/registry sources were fixed. Succeed with a
// fake adapter handle + LUID (matching the synthetic SetupDi
// adapter / DXGI LUID) so the caller builds a real path.
constexpr uint32_t kKmtAdapter = 0x4B4D5401;  // 'KMT\1'
unsigned long g_kmt_logs = 0;
void kmt_log(const char* what, uint64_t a) {
  if (g_kmt_logs++ < 32)
    std::fprintf(stderr, "checkpoint d3dkmt %s arg=0x%llx ret=0\n", what,
                 (unsigned long long)a);
}
void s_d3dkmt_open_adapter(GuestCtx& c) {
  // D3DKMT_OPENADAPTERFROMDEVICENAME/HDC: {ptr @0, hAdapter u32 @8,
  // AdapterLuid @16 (LowPart u32, HighPart i32), ...}
  uint64_t at = c.gpr[RCX];
  if (at) {
    guest_write(c, at + 8, kKmtAdapter);
    guest_write(c, at + 16, (uint32_t)0x8250);
    guest_write(c, at + 20, (uint32_t)0);
  }
  kmt_log("OpenAdapter", at);
  c.gpr[RAX] = 0;  // STATUS_SUCCESS
}
void s_d3dkmt_close_adapter(GuestCtx& c) {
  kmt_log("CloseAdapter", c.gpr[RCX]);
  c.gpr[RAX] = 0;
}
void s_d3dkmt_query_statistics(GuestCtx& c) {
  // D3DKMT_QUERYSTATISTICS: Type @0, AdapterLuid @8, union @16...
  // Zero the result area (counters read as 0, never garbage).
  uint64_t at = c.gpr[RCX];
  if (at && guest_range(c, at, 256))
    std::memset(c.mem + at + 16, 0, 240);
  kmt_log("QueryStatistics", at);
  c.gpr[RAX] = 0;
}
void s_d3dkmt_query_adapter_info(GuestCtx& c) {
  // D3DKMT_QUERYADAPTERINFO: {hAdapter u32 @0, Type u32 @4,
  // pPrivateDriverData ptr @8, PrivateDriverDataSize u32 @16}
  uint64_t at = c.gpr[RCX];
  uint32_t type = 0, size = 0;
  uint64_t data = 0;
  if (at) {
    guest_read(c, at + 4, type);
    guest_read(c, at + 8, data);
    guest_read(c, at + 16, size);
  }
  if (data && size && guest_range(c, data, size))
    std::memset(c.mem + data, 0, size);
  kmt_log("QueryAdapterInfo", type);
  c.gpr[RAX] = 0;
}
void s_d3dkmt_create_device(GuestCtx& c) {
  // D3DKMT_CREATEDEVICE: {hAdapter @0, Flags @4, hDevice @8, ...}
  if (c.gpr[RCX]) guest_write(c, c.gpr[RCX] + 8, (uint32_t)0x4B4D5402);
  kmt_log("CreateDevice", c.gpr[RCX]);
  c.gpr[RAX] = 0;
}
void verify_version_impl(GuestCtx& c, bool wide) {
  // (info, typeMask, condMask). This is the VersionHelpers gate
  // (IsWindows10OrGreater etc.) that decides XAudio2_9 vs 2_8 vs
  // CoCreate 2.7 -- it had NO log at all, so the device tail could
  // not tell whether the version branch even ran before Term.
  uint32_t type_mask = (uint32_t)c.gpr[RDX];
  uint64_t cond_mask = c.gpr[8];
  uint32_t full = wide ? 284 : 156;
  uint32_t want_major = 0, want_minor = 0, want_build = 0;
  if (guest_range(c, c.gpr[RCX], 20)) {
    guest_read(c, c.gpr[RCX] + 4, want_major);
    guest_read(c, c.gpr[RCX] + 8, want_minor);
    guest_read(c, c.gpr[RCX] + 12, want_build);
  }
  char detail[128];
  std::snprintf(detail, sizeof detail,
      "VerifyVersionInfo%s want=%u.%u.%u type_mask=0x%x cond=0x%llx "
      "have=10.0.19045", wide ? "W" : "A", want_major, want_minor,
      want_build, type_mask, (unsigned long long)cond_mask);
  if (!guest_range(c, c.gpr[RCX], full)) {
    wwise_gate("verify_version", detail, 0);
    set_last_error(kErrInvalidParameter); c.gpr[RAX] = 0; return;
  }
  // Reported OS: Windows 10.0 build 19045, platform NT, workstation.
  uint64_t tail = wide ? 276 : 148;
  struct { uint32_t type; uint32_t have; uint64_t off; bool word; } fields[] = {
      {0x01, 0, 8, false},       // minor
      {0x02, 10, 4, false},      // major
      {0x04, 19045, 12, false},  // build
      {0x08, 2, 16, false},      // platform
      {0x10, 0, tail + 2, true}, // sp minor
      {0x20, 0, tail, true},     // sp major
      {0x40, 0, tail + 4, true}, // suite mask
      {0x80, 1, tail + 6, false},// product type (BYTE, workstation)
  };
  for (auto& f : fields) {
    if (!(type_mask & f.type)) continue;
    uint32_t want = 0;
    if (f.word) { uint16_t v = 0; guest_read(c, c.gpr[RCX] + f.off, v); want = v; }
    else if (f.type == 0x80) { uint8_t v = 0; guest_read(c, c.gpr[RCX] + f.off, v); want = v; }
    else guest_read(c, c.gpr[RCX] + f.off, want);
    int shift = 0;
    for (int i = 0; i < 8; i++) if (f.type == (1u << i)) shift = i * 3;
    uint32_t cond = (uint32_t)((cond_mask >> shift) & 7);
    if (cond && !ver_compare(f.have, want, cond)) {
      wwise_gate("verify_version", detail, 0);
      set_last_error(1150);  // ERROR_OLD_WIN_VERSION
      c.gpr[RAX] = 0; return;
    }
  }
  wwise_gate("verify_version", detail, 1);
  c.gpr[RAX] = 1;
}
void s_verify_version_info_w(GuestCtx& c) { verify_version_impl(c, true); }
void s_verify_version_info_a(GuestCtx& c) { verify_version_impl(c, false); }
// VirtualQuery/VirtualProtect live in win32_shim.cpp with the
// VirtualAlloc region registry (identity mmap on device).
void s_multi_byte_to_wide_char(GuestCtx& c) {
  // (codePage, flags, src, srcLen, dst, dstLen)
  uint32_t cp = (uint32_t)c.gpr[RCX];
  int32_t src_len = (int32_t)c.gpr[9];
  uint64_t dst = stack_arg(c, 0);
  int32_t dst_len = (int32_t)stack_arg(c, 1);
  std::string src = src_len < 0 ? read_narrow(c, c.gpr[8])
                                : std::string();
  if (src_len >= 0) {
    if (!guest_range(c, c.gpr[8], (size_t)src_len)) {
      set_last_error(kErrInvalidParameter); c.gpr[RAX] = 0; return;
    }
    src.resize((size_t)src_len);
    for (int32_t i = 0; i < src_len; i++) {
      uint8_t b = 0; guest_read(c, c.gpr[8] + i, b); src[i] = (char)b;
    }
  }
  std::u16string w;
  if (cp == 65001) w = utf8_to_wide(src);
  else if (cp == 0 || cp == 1252 || cp == 1)  // ACP/OEMCP as Latin-1
    for (uint8_t b : src) w.push_back(b);
  else { set_last_error(kErrInvalidParameter); c.gpr[RAX] = 0; return; }
  if (src_len < 0) w.push_back(0);
  if (!dst || dst_len <= 0) { c.gpr[RAX] = w.size(); return; }
  if ((size_t)dst_len < w.size()) {
    set_last_error(kErrInsufficientBuffer); c.gpr[RAX] = 0; return;
  }
  for (size_t i = 0; i < w.size(); i++) guest_write(c, dst + i * 2, (uint16_t)w[i]);
  c.gpr[RAX] = w.size();
}
void s_wide_char_to_multi_byte(GuestCtx& c) {
  // (codePage, flags, src, srcLen, dst, dstLen, defaultChar, usedDefault)
  uint32_t cp = (uint32_t)c.gpr[RCX];
  int32_t src_len = (int32_t)c.gpr[9];
  uint64_t dst = stack_arg(c, 0);
  int32_t dst_len = (int32_t)stack_arg(c, 1);
  std::u16string w;
  if (src_len < 0) { w = read_wide(c, c.gpr[8]); w.push_back(0); }
  else {
    if (!guest_range(c, c.gpr[8], (size_t)src_len * 2)) {
      set_last_error(kErrInvalidParameter); c.gpr[RAX] = 0; return;
    }
    for (int32_t i = 0; i < src_len; i++) {
      uint16_t v = 0; guest_read(c, c.gpr[8] + i * 2, v);
      w.push_back((char16_t)v);
    }
  }
  std::string out;
  if (cp == 65001) {
    // Preserve embedded NUL from srcLen<0 through utf8 conversion.
    std::u16string body = w;
    bool nul = !body.empty() && body.back() == 0;
    if (nul) body.pop_back();
    out = wide_to_utf8(body);
    if (nul) out.push_back(0);
  } else if (cp == 0 || cp == 1252 || cp == 1) {
    for (char16_t ch : w) out.push_back(ch < 256 ? (char)ch : '?');
  } else { set_last_error(kErrInvalidParameter); c.gpr[RAX] = 0; return; }
  if (!dst || dst_len <= 0) { c.gpr[RAX] = out.size(); return; }
  if ((size_t)dst_len < out.size()) {
    set_last_error(kErrInsufficientBuffer); c.gpr[RAX] = 0; return;
  }
  write_narrow(c, dst, out, false);
  c.gpr[RAX] = out.size();
  // Path forensics (dispatch 5364 normalize underflow on empty/short
  // input): name every wide->narrow conversion result, bounded.
  static unsigned long wc_logs = 0;
  if (wc_logs++ < 48) {
    std::string prev = out.substr(0, 96);
    for (char& ch : prev) if (!ch) ch = '.';
    std::fprintf(stderr,
        "checkpoint path WideCharToMultiByte cp=%u src_len=%d dst_len=%d "
        "ret=%zu text=\"%s\"\n", cp, src_len, dst_len, out.size(),
        prev.c_str());
  }
}
void s_lstrcmpi_a(GuestCtx& c) {
  std::string a = read_narrow(c, c.gpr[RCX]), b = read_narrow(c, c.gpr[RDX]);
  for (char& ch : a) ch = (char)std::tolower((uint8_t)ch);
  for (char& ch : b) ch = (char)std::tolower((uint8_t)ch);
  int r = a.compare(b);
  c.gpr[RAX] = (uint64_t)(int64_t)(r < 0 ? -1 : r > 0 ? 1 : 0);
}
void guest_msg(const char* src, const std::string& text);
void s_output_debug_string_a(GuestCtx& c) {
  guest_msg("debug", read_narrow(c, c.gpr[RCX], 1024));
  c.gpr[RAX] = 0;
}
void s_output_debug_string_w(GuestCtx& c) {
  guest_msg("debug", wide_to_utf8(read_wide(c, c.gpr[RCX], 1024)));
  c.gpr[RAX] = 0;
}
void s_debug_break(GuestCtx& c) {
  DMC5RT_LOG("dmc5rt", "[batch3] DebugBreak (no debugger attached)");
  c.gpr[RAX] = 0;
}
void s_fatal_app_exit_w(GuestCtx& c) {
  // Checkpoint line (not DMC5RT_LOG): entry trace tail only keeps
  // checkpoint lines, so the guest message naming the failing check
  // was invisible after SetMaximumFrameLatency -> FatalAppExitW.
  std::fprintf(stderr, "checkpoint FatalAppExitW action=%u msg=\"%s\"\n",
               (uint32_t)c.gpr[RCX],
               wide_to_utf8(read_wide(c, c.gpr[RDX], 1024)).c_str());
  shutdown_trace("FatalAppExitW", wide_to_utf8(read_wide(c, c.gpr[RDX], 256)).c_str(), 1);
  milestone_note("fatal_app_exit"); throw GuestExit{1};
}
void s_fatal_app_exit_a(GuestCtx& c) {
  std::fprintf(stderr, "checkpoint FatalAppExitA action=%u msg=\"%s\"\n",
               (uint32_t)c.gpr[RCX], read_narrow(c, c.gpr[RDX], 1024).c_str());
  shutdown_trace("FatalAppExitA", read_narrow(c, c.gpr[RDX], 256).c_str(), 1);
  milestone_note("fatal_app_exit"); throw GuestExit{1};
}
static uint64_t g_unhandled_filter = 0;
void s_set_unhandled_exception_filter(GuestCtx& c) {
  uint64_t prev = g_unhandled_filter;
  g_unhandled_filter = c.gpr[RCX];
  c.gpr[RAX] = prev;
}
void s_unhandled_exception_filter(GuestCtx& c) {
  GuestFn fn = find_guest_fn(g_unhandled_filter);
  if (!fn && c.image_base && g_unhandled_filter >= c.image_base)
    fn = find_guest_fn(g_unhandled_filter - c.image_base);
  if (!fn) { c.gpr[RAX] = 0; return; }  // EXCEPTION_CONTINUE_SEARCH
  fn(c);  // rcx already points at EXCEPTION_POINTERS
}
void s_raise_exception(GuestCtx& c) {  // (code, flags, nargs, args)
  GuestException e{(uint32_t)c.gpr[RCX], (uint32_t)c.gpr[RDX], {0, 0, 0, 0}};
  uint32_t n = std::min<uint32_t>((uint32_t)c.gpr[8], 4);
  for (uint32_t i = 0; i < n; i++)
    if (c.gpr[9]) guest_read(c, c.gpr[9] + i * 8, e.info[i]);
  // MS_VC_EXCEPTION 0x406d1388 is the documented SetThreadName
  // handshake (info={0x1000, name, threadId, 0}), not an error:
  // a debugger consumes it and execution continues. Device
  // 2026-12-28 run_0_ul51: naming new thread 8304 threw through
  // the launcher and killed guest tid 8228 (the frame thread);
  // presents froze at 180, all waiters parked. Swallow + log.
  if (e.code == 0x406d1388u) {
    std::fprintf(stderr,
        "checkpoint thread_name tid=%llu name=\"%s\" swallowed=1\n",
        (unsigned long long)e.info[2],
        e.info[1] ? read_narrow(c, e.info[1], 128).c_str() : "");
    c.gpr[RAX] = 0;
    return;
  }
  throw e;
}
void s_rtl_capture_context(GuestCtx& c) {
  if (!guest_range(c, c.gpr[RCX], 0x4d0)) { c.gpr[RAX] = 0; return; }
  std::memset(c.mem + c.gpr[RCX], 0, 0x4d0);
  uint64_t b = c.gpr[RCX];
  guest_write(c, b + 0x30, (uint32_t)0x10000F);  // CONTEXT_ALL-ish flags
  guest_write(c, b + 0x38, (uint16_t)0x33);      // SegCs
  guest_write(c, b + 0x42, (uint16_t)0x2b);      // SegSs
  guest_write(c, b + 0x44, c.eflags);
  const int order[16] = {RAX, RCX, RDX, RBX, RSP, RBP, RSI, RDI,
                         8, 9, 10, 11, 12, 13, 14, 15};
  for (int i = 0; i < 16; i++)
    guest_write(c, b + 0x78 + i * 8, c.gpr[order[i]]);
  guest_write(c, b + 0xF8, c.rip);
  for (int i = 0; i < 16; i++)
    std::memcpy(c.mem + b + 0x1A0 + i * 16, c.ymm[i], 16);
  c.gpr[RAX] = 0;
}
// Real .pdata unwind (device 2026-12-28 APK presents=1 stall:
// dispatch climbing ~240k/s with last=import#89
// RtlLookupFunctionEntry, reads/presents frozen, IO/job waiters
// parked). The old honest-null made every guest stack walk treat
// each frame as a leaf; a walk that re-captures/retrying on a null
// entry spins forever and never submits the next frame's work.
// Parse the guest PE exception directory (entry 3) and binary
// search RUNTIME_FUNCTION entries like the real ntdll.
struct PdataDir { uint64_t base = 0, table = 0; uint32_t count = 0; };
PdataDir pdata_dir(GuestCtx& c) {
  static std::atomic<uint64_t> cached_base{0};
  static std::atomic<uint64_t> cached_table{0};
  static std::atomic<uint32_t> cached_count{0};
  uint64_t base = c.image_base ? c.image_base : 0x140000000ull;
  if (cached_base.load() == base && cached_table.load())
    return {base, cached_table.load(), cached_count.load()};
  uint32_t pe_off = 0, magic = 0, rva = 0, size = 0;
  if (!guest_read(c, base + 0x3C, pe_off) || pe_off > 0x1000 ||
      !guest_read(c, base + pe_off, magic) || magic != 0x4550)
    return {base, 0, 0};
  uint64_t dir = base + pe_off + 24 + 112 + 3 * 8;  // PE32+ dirs
  if (!guest_read(c, dir, rva) || !guest_read(c, dir + 4, size) ||
      !rva || size < 12)
    return {base, 0, 0};
  PdataDir d{base, base + rva, size / 12};
  cached_base.store(base); cached_table.store(d.table);
  cached_count.store(d.count);
  std::fprintf(stderr,
      "checkpoint rtl_pdata base=0x%llx table=0x%llx entries=%u\n",
      (unsigned long long)base, (unsigned long long)d.table, d.count);
  return d;
}
uint64_t pdata_lookup(GuestCtx& c, uint64_t pc, uint64_t* base_out) {
  PdataDir d = pdata_dir(c);
  if (base_out) *base_out = d.base;
  if (!d.table || pc < d.base) return 0;
  uint32_t rva = (uint32_t)(pc - d.base);
  uint32_t lo = 0, hi = d.count;
  while (lo < hi) {
    uint32_t mid = lo + (hi - lo) / 2;
    uint32_t begin = 0, end = 0;
    if (!guest_read(c, d.table + (uint64_t)mid * 12, begin) ||
        !guest_read(c, d.table + (uint64_t)mid * 12 + 4, end))
      return 0;
    if (rva < begin) hi = mid;
    else if (rva >= end) lo = mid + 1;
    else return d.table + (uint64_t)mid * 12;
  }
  return 0;
}
void s_rtl_lookup_function_entry(GuestCtx& c) {
  // (controlPc, imageBaseOut, historyTable)
  static std::atomic<uint64_t> calls{0}, hits{0};
  uint64_t base = 0;
  uint64_t entry = pdata_lookup(c, c.gpr[RCX], &base);
  if (c.gpr[RDX]) guest_write(c, c.gpr[RDX], base);
  uint64_t n = calls++;
  if (entry) hits++;
  if (n < 4 || (n + 1) % 100000 == 0)
    std::fprintf(stderr,
        "checkpoint rtl_lookup count=%llu hits=%llu pc=0x%llx entry=0x%llx\n",
        (unsigned long long)(n + 1), (unsigned long long)hits.load(),
        (unsigned long long)c.gpr[RCX], (unsigned long long)entry);
  c.gpr[RAX] = entry;
}
// CONTEXT x64 offsets (same layout s_rtl_capture_context writes).
uint64_t ctx_reg_off(int reg) {  // reg: 0=rax..15=r15 (unwind coding)
  static const uint64_t off[16] = {0x78,0x80,0x88,0x90,0x98,0xA0,0xA8,0xB0,
                                   0xB8,0xC0,0xC8,0xD0,0xD8,0xE0,0xE8,0xF0};
  return off[reg & 15];
}
bool ctx_read64(GuestCtx& c, uint64_t ctx, uint64_t off, uint64_t& v) {
  return guest_read(c, ctx + off, v);
}
void ctx_write64(GuestCtx& c, uint64_t ctx, uint64_t off, uint64_t v) {
  guest_write(c, ctx + off, v);
}
uint64_t rtl_unwind_entry(GuestCtx& c, uint32_t handler_type, uint64_t base,
                          uint64_t pc, uint64_t entry, uint64_t ctx,
                          uint64_t* handler_data, uint64_t* establisher,
                          int depth) {
  uint32_t begin = 0, end = 0, unwind_rva = 0;
  if (!entry || depth > 4 ||
      !guest_read(c, entry, begin) || !guest_read(c, entry + 4, end) ||
      !guest_read(c, entry + 8, unwind_rva) || !unwind_rva)
    return 0;
  uint64_t ui = base + unwind_rva;
  uint8_t ver_flags = 0, prolog = 0, ncode = 0, frame = 0;
  if (!guest_read(c, ui, ver_flags) || !guest_read(c, ui + 1, prolog) ||
      !guest_read(c, ui + 2, ncode) || !guest_read(c, ui + 3, frame))
    return 0;
  uint32_t flags = ver_flags >> 3;
  int frame_reg = frame & 15;
  uint64_t frame_off = (uint64_t)(frame >> 4) * 16;
  uint64_t rsp = 0;
  if (!ctx_read64(c, ctx, ctx_reg_off(4), rsp)) return 0;
  uint64_t frame_base = rsp;
  if (frame_reg) {
    uint64_t fv = 0;
    if (ctx_read64(c, ctx, ctx_reg_off(frame_reg), fv))
      frame_base = fv - frame_off;
  }
  uint32_t pc_off = pc >= base + begin ? (uint32_t)(pc - base - begin)
                                       : 0xffffffffu;
  bool in_prolog = pc_off < prolog;
  for (int i = 0; i < ncode;) {
    uint8_t code_off = 0, op_info = 0;
    if (!guest_read(c, ui + 4 + i * 2, code_off) ||
        !guest_read(c, ui + 4 + i * 2 + 1, op_info))
      break;
    int op = op_info & 15, info = op_info >> 4;
    int slots = 1;
    uint16_t next16 = 0; uint32_t next32 = 0;
    auto rd16 = [&](int at) {
      uint16_t v = 0; guest_read(c, ui + 4 + at * 2, v); return v; };
    auto rd32 = [&](int at) {
      uint32_t v = 0; guest_read(c, ui + 4 + at * 2, v); return v; };
    // Only unwind codes already executed at pc (prolog walk).
    bool apply = !in_prolog || code_off <= pc_off;
    uint64_t v = 0;
    switch (op) {
      case 0:  // PUSH_NONVOL
        if (apply && guest_read(c, rsp, v)) {
          ctx_write64(c, ctx, ctx_reg_off(info), v); rsp += 8; }
        break;
      case 1:  // ALLOC_LARGE
        if (info == 0) { next16 = rd16(i + 1); slots = 2;
          if (apply) rsp += (uint64_t)next16 * 8;
        } else { next32 = rd32(i + 1); slots = 3;
          if (apply) rsp += next32; }
        break;
      case 2:  // ALLOC_SMALL
        if (apply) rsp += (uint64_t)(info + 1) * 8;
        break;
      case 3:  // SET_FPREG
        if (apply) rsp = frame_base;
        break;
      case 4:  // SAVE_NONVOL
        next16 = rd16(i + 1); slots = 2;
        if (apply && guest_read(c, frame_base + (uint64_t)next16 * 8, v))
          ctx_write64(c, ctx, ctx_reg_off(info), v);
        break;
      case 5:  // SAVE_NONVOL_FAR
        next32 = rd32(i + 1); slots = 3;
        if (apply && guest_read(c, frame_base + next32, v))
          ctx_write64(c, ctx, ctx_reg_off(info), v);
        break;
      case 6:  // SAVE_XMM128 (v1) / EPILOG (v2): info=xmm reg
        next16 = rd16(i + 1); slots = 2;
        if (apply && (ver_flags & 7) < 2 &&
            guest_range(c, frame_base + (uint64_t)next16 * 8, 16) &&
            guest_range(c, ctx + 0x1A0 + (uint64_t)info * 16, 16))
          std::memcpy(guest_ptr(c, ctx + 0x1A0 + (uint64_t)info * 16),
                      guest_ptr(c, frame_base + (uint64_t)next16 * 8), 16);
        break;
      case 7:  // SAVE_XMM128_FAR (v1) / SPARE (v2)
        next32 = rd32(i + 1); slots = 3;
        if (apply && (ver_flags & 7) < 2 &&
            guest_range(c, frame_base + next32, 16) &&
            guest_range(c, ctx + 0x1A0 + (uint64_t)info * 16, 16))
          std::memcpy(guest_ptr(c, ctx + 0x1A0 + (uint64_t)info * 16),
                      guest_ptr(c, frame_base + next32), 16);
        break;
      case 8:  // SAVE_XMM128
        next16 = rd16(i + 1); slots = 2;
        if (apply && guest_range(c, frame_base + (uint64_t)next16 * 8, 16) &&
            guest_range(c, ctx + 0x1A0 + (uint64_t)info * 16, 16))
          std::memcpy(guest_ptr(c, ctx + 0x1A0 + (uint64_t)info * 16),
                      guest_ptr(c, frame_base + (uint64_t)next16 * 8), 16);
        break;
      case 9:  // SAVE_XMM128_FAR
        next32 = rd32(i + 1); slots = 3;
        if (apply && guest_range(c, frame_base + next32, 16) &&
            guest_range(c, ctx + 0x1A0 + (uint64_t)info * 16, 16))
          std::memcpy(guest_ptr(c, ctx + 0x1A0 + (uint64_t)info * 16),
                      guest_ptr(c, frame_base + next32), 16);
        break;
      case 10:  // PUSH_MACHFRAME: ret/cs/eflags/rsp/ss (+err code)
        if (apply) {
          uint64_t at = rsp + (info ? 8 : 0);
          if (guest_read(c, at, v)) ctx_write64(c, ctx, 0xF8, v);
          if (guest_read(c, at + 24, v)) rsp = v;
          ctx_write64(c, ctx, ctx_reg_off(4), rsp);
          if (establisher) *establisher = frame_base;
          return 0;
        }
        break;
      default: break;
    }
    i += slots;
  }
  uint64_t tail = ui + 4 + ((uint64_t)ncode + 1) / 2 * 4;
  if (flags & 4) {  // CHAININFO: chained RUNTIME_FUNCTION at tail
    return rtl_unwind_entry(c, handler_type, base, pc, tail, ctx,
                            handler_data, establisher, depth + 1);
  }
  uint64_t ret = 0;
  if (!in_prolog || true) {
    if (guest_read(c, rsp, ret)) rsp += 8;
  }
  ctx_write64(c, ctx, 0xF8, ret);            // Rip
  ctx_write64(c, ctx, ctx_reg_off(4), rsp);  // Rsp
  if (establisher) *establisher = frame_base;
  bool want = (handler_type & 1 && (flags & 1)) ||
              (handler_type & 2 && (flags & 2));
  if (want) {
    uint32_t handler_rva = 0;
    if (guest_read(c, tail, handler_rva) && handler_rva) {
      if (handler_data) *handler_data = tail + 4;
      return base + handler_rva;
    }
  }
  return 0;
}
void s_rtl_virtual_unwind(GuestCtx& c) {
  // (handlerType, imageBase, controlPc, functionEntry, contextRecord,
  //  handlerDataOut, establisherFrameOut, contextPointers)
  uint64_t ctx = stack_arg(c, 0);
  uint64_t hd_out = stack_arg(c, 1);
  uint64_t est_out = stack_arg(c, 2);
  uint64_t handler_data = 0, establisher = 0;
  uint64_t handler = 0;
  if (ctx && c.gpr[9])
    handler = rtl_unwind_entry(c, (uint32_t)c.gpr[RCX],
        c.gpr[RDX] ? c.gpr[RDX]
                   : (c.image_base ? c.image_base : 0x140000000ull),
        c.gpr[8], c.gpr[9], ctx, &handler_data, &establisher, 0);
  if (hd_out) guest_write(c, hd_out, handler_data);
  if (est_out) guest_write(c, est_out, establisher);
  static std::atomic<uint64_t> calls{0};
  uint64_t n = calls++;
  if (n < 4 || (n + 1) % 100000 == 0)
    std::fprintf(stderr,
        "checkpoint rtl_unwind count=%llu pc=0x%llx handler=0x%llx\n",
        (unsigned long long)(n + 1), (unsigned long long)c.gpr[8],
        (unsigned long long)handler);
  c.gpr[RAX] = handler;
}
void s_format_message_w(GuestCtx& c) {
  // (flags, source, messageId, languageId, buffer, size, args)
  uint32_t flags = (uint32_t)c.gpr[RCX];
  uint32_t msg = (uint32_t)c.gpr[8];
  uint64_t buffer = stack_arg(c, 0);
  uint32_t size = (uint32_t)stack_arg(c, 1);
  std::string text;
  if (flags & 0x400) {  // FROM_STRING
    text = wide_to_utf8(read_wide(c, c.gpr[RDX]));
  } else {
    static const std::map<uint32_t, const char*> msgs = {
        {0, "The operation completed successfully."},
        {2, "The system cannot find the file specified."},
        {3, "The system cannot find the path specified."},
        {5, "Access is denied."},
        {6, "The handle is invalid."},
        {87, "The parameter is incorrect."},
        {122, "The data area passed to a system call is too small."},
        {126, "The specified module could not be found."},
        {127, "The specified procedure could not be found."},
        {183, "Cannot create a file when that file already exists."},
        {1150, "The specified program requires a newer version of Windows."},
    };
    auto it = msgs.find(msg);
    text = it != msgs.end() ? it->second
                            : "Unknown error " + std::to_string(msg) + ".";
  }
  std::u16string w = utf8_to_wide(text);
  if (flags & 0x100) {  // ALLOCATE_BUFFER: buffer is wchar_t**
    uint64_t at = alloc_guest(c, (w.size() + 1) * 2);
    if (!at || !buffer) { c.gpr[RAX] = 0; return; }
    write_wide(c, at, w);
    guest_write(c, buffer, at);
    c.gpr[RAX] = w.size();
    return;
  }
  if (!buffer || size <= w.size()) {
    set_last_error(kErrInsufficientBuffer); c.gpr[RAX] = 0; return;
  }
  write_wide(c, buffer, w);
  c.gpr[RAX] = w.size();
}

// ---- Guest filesystem (KERNEL32 file APIs + CRT stdio) ----
std::filesystem::path guest_root() {
  const char* env = std::getenv("DMC5RT_GUEST_ROOT");
  return env && *env ? std::filesystem::path(env)
                     : std::filesystem::path("guest_fs");
}
// Read candidates in order: writable guest root (saves/config the
// guest wrote), then the player's own game folder (GAME_DIR /
// DMC5RT_GAME_DIR -- pak files live there, NOT beside the copied
// exe in Download; window-created run timed out on
// re_chunk_000.pak INVALID under guest_fs), then exe dir
// (DMC5RT_EXE_DIR / $EXE parent, dispatch #994 runtime.args).
std::vector<std::filesystem::path> read_candidates() {
  std::vector<std::filesystem::path> dirs{guest_root()};
  for (const char* var : {"GAME_DIR", "DMC5RT_GAME_DIR",
                          "DMC5RT_EXE_DIR"}) {
    const char* d = std::getenv(var);
    if (d && *d) dirs.emplace_back(d);
  }
  if (const char* exe = std::getenv("EXE"); exe && *exe) {
    auto parent = std::filesystem::path(exe).parent_path();
    if (!parent.empty()) dirs.push_back(parent);
  }
  return dirs;
}
bool iequals(const std::string& a, const std::string& b) {
  if (a.size() != b.size()) return false;
  for (size_t i = 0; i < a.size(); i++)
    if (std::tolower((uint8_t)a[i]) != std::tolower((uint8_t)b[i]))
      return false;
  return true;
}
// Windows paths are case-insensitive; the copied game folder may
// differ in case per component. Walk component-wise, exact first.
std::filesystem::path resolve_case_insensitive(
    const std::filesystem::path& base, const std::filesystem::path& rel) {
  std::filesystem::path cur = base;
  std::error_code ec;
  for (const auto& part : rel) {
    std::filesystem::path exact = cur / part;
    if (std::filesystem::exists(exact, ec)) { cur = exact; continue; }
    bool found = false;
    if (std::filesystem::is_directory(cur, ec)) {
      for (auto& e : std::filesystem::directory_iterator(cur, ec)) {
        if (iequals(e.path().filename().string(), part.string())) {
          cur = e.path(); found = true; break;
        }
      }
    }
    if (!found) return {};
  }
  return cur;
}
std::filesystem::path guest_rel_path(const std::string& raw) {
  std::string p = raw;
  for (char& ch : p) if (ch == '\\') ch = '/';
  if (p.rfind("//?/", 0) == 0) p = p.substr(4);
  if (p.size() >= 2 && p[1] == ':') p = p.substr(2);       // drive letter
  std::filesystem::path rel;
  for (const auto& part : std::filesystem::path(p)) {
    std::string s = part.string();
    if (s == "/" || s == "." || s.empty()) continue;
    if (s == "..") { rel = rel.parent_path(); continue; }  // clamp at root
    rel /= part;
  }
  // Guest-absolute install path C:\Games\DevilMayCry5\<file> maps to
  // <file> inside the game folder, not Games/DevilMayCry5/<file>.
  {
    std::vector<std::string> parts;
    for (const auto& part : rel) parts.push_back(part.string());
    if (parts.size() > 2 && iequals(parts[0], "Games") &&
        iequals(parts[1], "DevilMayCry5")) {
      std::filesystem::path stripped;
      for (size_t i = 2; i < parts.size(); i++) stripped /= parts[i];
      rel = stripped;
    }
  }
  return rel;
}
// Last DLC pak opened, for the fault handler: Vergil DLC open
// crash (2027-01-02) had no log naming which DLC app/content
// was being opened when it died. Updated on every DLC resolve.
static std::atomic<uint64_t> g_last_dlc_app{0};
static char g_last_dlc_rel[128] = {};
extern "C" uint64_t recomp_last_dlc_app() { return g_last_dlc_app.load(); }
extern "C" const char* recomp_last_dlc_rel() { return g_last_dlc_rel; }
static void note_dlc_open(const std::string& rel) {
  if (rel.empty() || rel[0] < '0' || rel[0] > '9') return;
  std::vector<std::string> parts;
  for (const auto& part : std::filesystem::path(rel))
    parts.push_back(part.string());
  if (parts.size() < 2 || parts[0].size() < 5 ||
      parts[0].find_first_not_of("0123456789") != std::string::npos)
    return;
  g_last_dlc_app.store(std::strtoull(parts[0].c_str(), nullptr, 10));
  std::snprintf(g_last_dlc_rel, sizeof g_last_dlc_rel, "%s", rel.c_str());
}
std::filesystem::path translate_path(const std::string& raw) {
  std::filesystem::path rel = guest_rel_path(raw);
  std::error_code ec;
  // DLC proof log once per <appid>/<file> rel, exact hits too
  // (device log must show each DLC pak resolving to its own
  // folder, not only the fallback paths below).
  note_dlc_open(rel.string());
  auto dlc_log_exact = [&](const std::filesystem::path& host) {
    std::vector<std::string> parts;
    for (const auto& part : rel) parts.push_back(part.string());
    if (parts.size() < 2 || parts[0].size() < 5 ||
        parts[0].find_first_not_of("0123456789") != std::string::npos)
      return;
    static std::mutex m;
    static std::set<std::string> logged;
    std::lock_guard<std::mutex> g(m);
    if (!logged.insert(rel.string()).second) return;
    std::fprintf(stderr,
        "checkpoint dlc_path_resolve rel=%s found=1 "
        "reason=exact_folder host=%s\n",
        rel.string().c_str(), host.string().c_str());
    std::fflush(stderr);
  };
  for (const auto& dir : read_candidates()) {
    std::filesystem::path cand = rel.empty() ? dir : dir / rel;
    if (std::filesystem::exists(cand, ec)) {
      dlc_log_exact(cand);
      return cand;
    }
    if (!rel.empty()) {
      auto ci = resolve_case_insensitive(dir, rel);
      if (!ci.empty() && std::filesystem::exists(ci, ec)) {
        dlc_log_exact(ci);
        return ci;
      }
    }
  }
  // DLC depot layout (device 2027-01-02 screenshot + log): the
  // game folder holds one numeric folder per DLC app id, each
  // with its own pak (same basename re_dlc_000.pak in many
  // folders). Guest opens <appid>\re_dlc_000.pak per DLC listed
  // by Steam. Resolve ONLY inside that exact app folder -- the
  // previous basename fallback scanned every subfolder and would
  // serve the first folder's pak for any app id (wrong DLC).
  // Inside the exact folder: exact/case-insensitive name first;
  // if the requested .pak name is absent but the folder holds a
  // single .pak, serve that one (inner name may differ). If the
  // app folder does not exist while numeric DLC folders do
  // (945600 Wallpaper: listed before, no folder, 471 INVALID
  // opens), found=0 with reason -- never another DLC's pak.
  // Legacy loose layout (no numeric folders, pak at game-folder
  // root / sibling depot dir / beside the game folder) keeps the
  // basename fallback. Cached per rel path; log once per rel.
  {
    std::vector<std::string> parts;
    for (const auto& part : rel) parts.push_back(part.string());
    bool depot = parts.size() >= 2 && parts[0].size() >= 5 &&
        parts[0].find_first_not_of("0123456789") == std::string::npos;
    if (depot) {
      static std::mutex cache_m;
      static std::unordered_map<std::string, std::filesystem::path> cache;
      std::lock_guard<std::mutex> g(cache_m);
      auto it = cache.find(rel.string());
      if (it != cache.end()) return it->second;
      std::filesystem::path base = rel.filename();
      std::filesystem::path rest;
      for (size_t i = 1; i < parts.size(); i++) rest /= parts[i];
      std::filesystem::path found;
      const char* reason = "no_such_dlc_folder";
      bool any_numeric_folder = false;
      for (const auto& dir : read_candidates()) {
        if (dir == guest_root()) continue;
        std::error_code e2;
        // Exact app folder in this candidate?
        std::filesystem::path folder = dir / parts[0];
        if (!std::filesystem::is_directory(folder, e2)) {
          auto ci = resolve_case_insensitive(dir, parts[0]);
          if (!ci.empty() && std::filesystem::is_directory(ci, e2))
            folder = ci;
          else
            folder.clear();
        }
        if (!folder.empty()) {
          any_numeric_folder = true;
          auto cand = folder / rest;
          if (std::filesystem::is_regular_file(cand, e2)) {
            found = cand; reason = "exact_folder";
          } else {
            auto ci = resolve_case_insensitive(folder, rest);
            if (!ci.empty() && std::filesystem::is_regular_file(ci, e2)) {
              found = ci; reason = "exact_folder_case";
            } else if (parts.size() == 2) {
              // Single .pak inside the exact folder, other name.
              std::string low = base.string();
              for (char& ch : low)
                ch = (char)std::tolower((unsigned char)ch);
              if (low.size() > 4 &&
                  low.substr(low.size() - 4) == ".pak") {
                std::filesystem::path only_pak;
                int paks = 0;
                for (const auto& e :
                     std::filesystem::directory_iterator(folder, e2)) {
                  if (!e.is_regular_file(e2)) continue;
                  std::string fn = e.path().filename().string();
                  std::string fl = fn;
                  for (char& ch : fl)
                    ch = (char)std::tolower((unsigned char)ch);
                  if (fl.size() > 4 &&
                      fl.substr(fl.size() - 4) == ".pak") {
                    paks++; only_pak = e.path();
                  }
                }
                if (paks == 1) {
                  found = only_pak; reason = "exact_folder_single_pak";
                } else {
                  reason = "file_not_in_dlc_folder";
                }
              } else {
                reason = "file_not_in_dlc_folder";
              }
            } else {
              reason = "file_not_in_dlc_folder";
            }
          }
          break;  // exact folder decides; never look elsewhere
        }
        // No exact folder here: note whether numeric DLC folders
        // exist at all (then a missing app folder is final).
        if (std::filesystem::is_directory(dir, e2))
          for (const auto& e : std::filesystem::directory_iterator(dir, e2)) {
            if (!e.is_directory(e2)) continue;
            std::string n = e.path().filename().string();
            if (n.size() >= 5 &&
                n.find_first_not_of("0123456789") == std::string::npos)
              any_numeric_folder = true;
          }
      }
      if (found.empty() && !any_numeric_folder) {
        // Legacy loose-pak layout: root / sibling depot / parent.
        for (const auto& dir : read_candidates()) {
          if (dir == guest_root()) continue;
          auto try_dir = [&](const std::filesystem::path& d) {
            if (!found.empty() || d.empty()) return;
            std::error_code e2;
            auto cand = d / base;
            if (std::filesystem::is_regular_file(cand, e2)) {
              found = cand; return;
            }
            auto ci = resolve_case_insensitive(d, base);
            if (!ci.empty() && std::filesystem::is_regular_file(ci, e2))
              found = ci;
          };
          try_dir(dir);
          try_dir(dir.parent_path() / parts[0]);
          try_dir(dir.parent_path());
          if (!found.empty()) { reason = "legacy_loose_pak"; break; }
        }
      }
      std::fprintf(stderr,
          "checkpoint dlc_path_resolve rel=%s found=%d reason=%s "
          "host=%s\n",
          rel.string().c_str(), found.empty() ? 0 : 1, reason,
          found.empty() ? "-" : found.string().c_str());
      std::fflush(stderr);
      std::filesystem::path result =
          found.empty() ? guest_root() / rel : found;
      cache[rel.string()] = result;
      return result;
    }
  }
  return guest_root() / rel;
}
// Writes NEVER go into the player's game folder (device 2027-01-01:
// dmc5config.ini exists there, translate_path returned it for
// WritePrivateProfileStringW, write failed/read-only there, setup
// repeated every launch and no guest-root copy was ever created).
// Copy-on-write: seed guest root from the existing read candidate
// (game-folder config/save) once, then all writes land in guest root
// and reads prefer it (read_candidates order).
std::filesystem::path translate_write_path(const std::string& raw,
                                           bool seed = true) {
  std::filesystem::path rel = guest_rel_path(raw);
  std::filesystem::path dst = rel.empty() ? guest_root() : guest_root() / rel;
  std::error_code ec;
  if (seed && !rel.empty() && !std::filesystem::exists(dst, ec)) {
    std::filesystem::path src = translate_path(raw);
    if (src != dst && std::filesystem::is_regular_file(src, ec)) {
      std::filesystem::create_directories(dst.parent_path(), ec);
      ec.clear();
      if (std::filesystem::copy_file(src, dst, ec))
        std::fprintf(stderr,
            "checkpoint save_persist copy_on_write guest=%s seed=%s\n",
            dst.string().c_str(), src.string().c_str());
    }
  }
  return dst;
}
// Bounded file forensics: device #994 scan ran over 103 wide-string
// entries (first null) split from a buffer whose source was unknown.
// Log the first file ops with path/bytes/head so one run names the
// file, its size and whether a BOM led the buffer.
std::atomic<int> g_file_log{0};
bool file_log_on() { return g_file_log.fetch_add(1) < 96; }
// Save/config opens always log (device 2027-01-02: the 96-line
// budget was spent on pak opens, so whether the guest opened the
// local save file at all was unprovable from the log).
bool file_log_for(const std::string& name) {
  std::string low = name;
  for (char& ch : low) ch = (char)std::tolower((unsigned char)ch);
  if (low.find("win64_save") != std::string::npos ||
      low.find("slot.bin") != std::string::npos ||
      low.find(".ini") != std::string::npos ||
      low.find("re_dlc") != std::string::npos)
    return true;
  return file_log_on();
}
std::string head_hex(GuestCtx& c, uint64_t at, size_t n) {
  std::string out;
  char tmp[4];
  for (size_t i = 0; i < std::min<size_t>(n, 16); i++) {
    uint8_t b = 0;
    if (!guest_read(c, at + i, b)) break;
    std::snprintf(tmp, sizeof tmp, "%02x", b);
    out += tmp;
  }
  return out;
}
struct PendingIo {
  std::mutex m; std::condition_variable cv;
  bool done = false; uint32_t bytes = 0; uint32_t err = 0;
};
struct FileObj {
  std::FILE* f = nullptr;
  std::string path;
  bool closable = true;
  bool error = false;
  bool overlapped = false;  // FILE_FLAG_OVERLAPPED at CreateFile
  std::mutex io_m;          // serializes FILE* seek+read/write
  std::mutex pend_m;
  std::unordered_map<uint64_t, std::shared_ptr<PendingIo>> pending;
  // FindFirstFile state
  std::vector<std::filesystem::path> entries;
  size_t entry_idx = 0;
  bool is_find = false;
};
std::mutex g_files_m;
std::unordered_map<uint64_t, std::shared_ptr<FileObj>> g_files;
uint64_t next_file_handle(std::shared_ptr<FileObj> o) {
  static uint64_t h = 0x30000;
  std::lock_guard<std::mutex> g(g_files_m);
  uint64_t v = h += 0x10;
  g_files[v] = o;
  return v;
}
std::shared_ptr<FileObj> file_at(uint64_t h) {
  std::lock_guard<std::mutex> g(g_files_m);
  auto it = g_files.find(h);
  return it == g_files.end() ? nullptr : it->second;
}
uint64_t file_size_of(std::FILE* f) {
#if defined(__unix__) || defined(__ANDROID__)
  off_t cur = fseeko(f, 0, SEEK_CUR) == 0 ? ftello(f) : 0;
  if (fseeko(f, 0, SEEK_END) != 0) return 0;
  off_t end = ftello(f);
  fseeko(f, cur, SEEK_SET);
  return end < 0 ? 0 : (uint64_t)end;
#else
  long cur = std::ftell(f);
  std::fseek(f, 0, SEEK_END);
  long end = std::ftell(f);
  std::fseek(f, cur, SEEK_SET);
  return end < 0 ? 0 : (uint64_t)end;
#endif
}
bool file_seek64(std::FILE* f, int64_t off, int whence) {
#if defined(__unix__) || defined(__ANDROID__)
  return fseeko(f, (off_t)off, whence) == 0;
#else
  return std::fseek(f, (long)off, whence) == 0;
#endif
}
int64_t file_tell64(std::FILE* f) {
#if defined(__unix__) || defined(__ANDROID__)
  return (int64_t)ftello(f);
#else
  return std::ftell(f);
#endif
}
void s_create_file_w(GuestCtx& c) {
  // (name, access, share, security, disposition, flags, template)
  std::string name = wide_to_utf8(read_wide(c, c.gpr[RCX]));
  uint32_t access = (uint32_t)c.gpr[RDX];
  uint32_t disposition = (uint32_t)stack_arg(c, 0);
  uint32_t flags = (uint32_t)stack_arg(c, 1);  // dwFlagsAndAttributes
  bool write_intent = (access & 0x40000000u) || disposition == 1 ||
                      disposition == 2 || disposition == 4 ||
                      disposition == 5;
  auto path = write_intent ? translate_write_path(name, disposition != 2)
                           : translate_path(name);
  std::error_code ec;
  bool exists = std::filesystem::exists(path, ec);
  bool is_dir = exists && std::filesystem::is_directory(path, ec);
  auto fail = [&](uint32_t err) {
    set_last_error(err); c.gpr[RAX] = ~0ull;  // INVALID_HANDLE_VALUE
    diag_fail("open", name.c_str());
    open_trace("CreateFileW", name.c_str(), ~0ull, 0);
    if (file_log_for(name))
      std::fprintf(stderr,
                   "checkpoint file op=CreateFileW path=%s access=0x%x "
                   "disp=%u result=INVALID err=%u exists=%d host=%s\n",
                   name.c_str(), access, disposition, err, (int)exists,
                   path.string().c_str());
  };
  if (name.empty()) { fail(kErrInvalidParameter); return; }
  if (is_dir) { fail(5); return; }  // ERROR_ACCESS_DENIED
  if (disposition == 1 && exists) { fail(kErrAlreadyExists); return; }
  if ((disposition == 3 || disposition == 5) && !exists) {
    fail(kErrFileNotFound); return;
  }
  if (disposition == 2 || disposition == 1 || disposition == 4)
    std::filesystem::create_directories(path.parent_path(), ec);
  bool want_write = (access & 0x40000000u) != 0;
  bool want_read = (access & 0x80000000u) != 0;
  const char* mode = "rb";
  if (disposition == 2 || disposition == 5) mode = want_read ? "w+b" : "wb";
  else if (want_write && want_read) mode = exists ? "r+b" : "w+b";
  else if (want_write) mode = exists ? "r+b" : "wb";
  std::FILE* f = std::fopen(path.string().c_str(), mode);
  if (!f) { fail(errno == ENOENT ? kErrFileNotFound : 5); return; }
  auto o = std::make_shared<FileObj>();
  o->f = f;
  o->path = name;
  o->overlapped = (flags & 0x40000000u) != 0;  // FILE_FLAG_OVERLAPPED
  if ((access & 0x0004u) && !(access & 0x40000000u))
    std::fseek(f, 0, SEEK_END);  // FILE_APPEND_DATA
  if (exists && (disposition == 4)) set_last_error(kErrAlreadyExists);
  c.gpr[RAX] = next_file_handle(o);
  // File handle itself is waitable: overlapped completion signals
  // it when OVERLAPPED.hEvent is null (manual-reset, starts clear).
  register_waitable_handle(c.gpr[RAX], true, false);
  open_trace("CreateFileW", name.c_str(), c.gpr[RAX],
             file_size_of(f));
  if (file_log_for(name))
    std::fprintf(stderr,
                 "checkpoint file op=CreateFileW path=%s access=0x%x "
                 "disp=%u flags=0x%x overlapped=%d result=0x%llx size=%llu\n",
                 name.c_str(), access, disposition, flags,
                 (int)o->overlapped,
                 (unsigned long long)c.gpr[RAX],
                 (unsigned long long)file_size_of(f));
}
// Throttled read/write logging: first ops, big ops, periodic totals.
// The old shared 96-line budget was spent before the pak even opened,
// so a pak stall showed zero ReadFile lines either way.
std::atomic<uint64_t> g_rw_log_seq{0};
bool rw_log_on(uint32_t want) {
  uint64_t n = g_rw_log_seq.fetch_add(1);
  return n < 48 || want >= (1u << 20) || (n % 1024) == 0;
}
void complete_overlapped(GuestCtx& c, uint64_t overlapped, uint32_t bytes,
                         uint32_t err, uint64_t file_handle = 0) {
  // OVERLAPPED: Internal(+0)=NTSTATUS, InternalHigh(+8)=bytes,
  // hEvent(+24) signaled on completion (real Win32 contract; the
  // pak loader waits on it -- never signaling = permanent stall).
  guest_write(c, overlapped, (uint64_t)(err ? 0xC0000001ull : 0));
  guest_write(c, overlapped + 8, (uint64_t)bytes);
  uint64_t ev = 0;
  guest_read(c, overlapped + 24, ev);
  ev &= ~1ull;  // hEvent low bit = no-completion-port flag, not handle
  if (ev) signal_event_handle(ev);
  else if (file_handle) signal_event_handle(file_handle);
}
bool start_async_io(GuestCtx& c, std::shared_ptr<FileObj> o, bool is_write,
                    uint64_t buf, uint32_t want, uint64_t bytes_out,
                    uint64_t overlapped, uint64_t file_handle = 0) {
  if (file_handle) reset_event_handle(file_handle);
  uint32_t lo = 0, hi = 0;
  guest_read(c, overlapped + 16, lo);
  guest_read(c, overlapped + 20, hi);
  int64_t off = (int64_t)(((uint64_t)hi << 32) | lo);
  guest_write(c, overlapped, (uint64_t)0x103);  // STATUS_PENDING
  guest_write(c, overlapped + 8, (uint64_t)0);
  auto pend = std::make_shared<PendingIo>();
  { std::lock_guard<std::mutex> g(o->pend_m); o->pending[overlapped] = pend; }
  GuestCtx tc = c;
  std::thread([tc, o, pend, is_write, buf, want, bytes_out, overlapped,
               off, file_handle]() mutable {
    size_t got = 0;
    {
      std::lock_guard<std::mutex> g(o->io_m);
      file_seek64(o->f, off, SEEK_SET);
      got = want ? (is_write ? std::fwrite(tc.mem + buf, 1, want, o->f)
                             : std::fread(tc.mem + buf, 1, want, o->f))
                 : 0;
      if (is_write) std::fflush(o->f);
    }
    if (is_write) diag_file_write(got); else diag_file_read(got);
    uint32_t err = (!is_write && got < want) ? 38 : 0;  // HANDLE_EOF
    if (bytes_out) guest_write(tc, bytes_out, (uint32_t)got);
    // done BEFORE signaling: an event-woken waiter calling
    // GetOverlappedResult(wait=FALSE) got spurious IO_INCOMPLETE.
    { std::lock_guard<std::mutex> g(pend->m);
      pend->done = true; pend->bytes = (uint32_t)got; pend->err = err; }
    complete_overlapped(tc, overlapped, (uint32_t)got, err, file_handle);
    pend->cv.notify_all();
    if (rw_log_on(want))
      std::fprintf(stderr,
                   "checkpoint file op=%sAsync path=%s off=%lld want=%u "
                   "got=%zu overlapped=0x%llx done=1\n",
                   is_write ? "WriteFile" : "ReadFile", o->path.c_str(),
                   (long long)off, want, got,
                   (unsigned long long)overlapped);
  }).detach();
  set_last_error(997);  // ERROR_IO_PENDING
  c.gpr[RAX] = 0;
  return true;
}
void s_read_file(GuestCtx& c) {  // (handle, buffer, bytes, readOut, overlapped)
  auto o = file_at(c.gpr[RCX]);
  if (!o || !o->f) { set_last_error(kErrInvalidHandle); c.gpr[RAX] = 0; return; }
  uint32_t want = (uint32_t)c.gpr[8];
  if (want && !guest_buf_ok(c, c.gpr[RDX], want)) {
    set_last_error(kErrInvalidParameter); c.gpr[RAX] = 0; return;
  }
  uint64_t overlapped = stack_arg(c, 0);
  if (o->overlapped && overlapped) {
    start_async_io(c, o, false, c.gpr[RDX], want, c.gpr[9], overlapped, c.gpr[RCX]);
    return;
  }
  size_t got;
  {
    std::lock_guard<std::mutex> g(o->io_m);
    if (overlapped) {  // OVERLAPPED.Offset/OffsetHigh at +16/+20
      uint32_t lo = 0, hi = 0;
      guest_read(c, overlapped + 16, lo);
      guest_read(c, overlapped + 20, hi);
      file_seek64(o->f, (int64_t)(((uint64_t)hi << 32) | lo), SEEK_SET);
    }
    got = want ? std::fread(c.mem + c.gpr[RDX], 1, want, o->f) : 0;
    if (overlapped) {
      int64_t pos = file_tell64(o->f);
      guest_write(c, overlapped + 16, (uint32_t)pos);
      guest_write(c, overlapped + 20, (uint32_t)((uint64_t)pos >> 32));
    }
  }
  diag_file_read(got);
  if (c.gpr[9]) guest_write(c, c.gpr[9], (uint32_t)got);
  if (overlapped) complete_overlapped(c, overlapped, (uint32_t)got, 0, c.gpr[RCX]);
  if (rw_log_on(want))
    std::fprintf(stderr,
                 "checkpoint file op=ReadFile path=%s want=%u got=%zu "
                 "buf=0x%llx head=%s\n",
                 o->path.c_str(), want, got,
                 (unsigned long long)c.gpr[RDX],
                 head_hex(c, c.gpr[RDX], got).c_str());
  c.gpr[RAX] = 1;  // EOF is success with 0 bytes, per Win32
}
void s_write_file(GuestCtx& c) {
  auto o = file_at(c.gpr[RCX]);
  if (!o || !o->f) { set_last_error(kErrInvalidHandle); c.gpr[RAX] = 0; return; }
  uint32_t want = (uint32_t)c.gpr[8];
  if (want && !guest_buf_ok(c, c.gpr[RDX], want)) {
    set_last_error(kErrInvalidParameter); c.gpr[RAX] = 0; return;
  }
  uint64_t overlapped = stack_arg(c, 0);
  if (o->overlapped && overlapped) {
    start_async_io(c, o, true, c.gpr[RDX], want, c.gpr[9], overlapped, c.gpr[RCX]);
    return;
  }
  size_t put;
  {
    std::lock_guard<std::mutex> g(o->io_m);
    if (overlapped) {
      uint32_t lo = 0, hi = 0;
      guest_read(c, overlapped + 16, lo);
      guest_read(c, overlapped + 20, hi);
      file_seek64(o->f, (int64_t)(((uint64_t)hi << 32) | lo), SEEK_SET);
    }
    put = want ? std::fwrite(c.mem + c.gpr[RDX], 1, want, o->f) : 0;
    std::fflush(o->f);
  }
  diag_file_write(put);
  if (c.gpr[9]) guest_write(c, c.gpr[9], (uint32_t)put);
  if (overlapped) complete_overlapped(c, overlapped, (uint32_t)put, 0, c.gpr[RCX]);
  if (rw_log_on(want))
    std::fprintf(stderr,
                 "checkpoint file op=WriteFile path=%s want=%u put=%zu\n",
                 o->path.c_str(), want, put);
  c.gpr[RAX] = put == want ? 1 : 0;
}
void s_get_overlapped_result(GuestCtx& c) {
  // (handle, overlapped, bytesOut, wait)
  auto o = file_at(c.gpr[RCX]);
  if (!o || !c.gpr[RDX] || !c.gpr[8]) {
    set_last_error(kErrInvalidParameter); c.gpr[RAX] = 0; return;
  }
  std::shared_ptr<PendingIo> pend;
  { std::lock_guard<std::mutex> g(o->pend_m);
    auto it = o->pending.find(c.gpr[RDX]);
    if (it != o->pending.end()) pend = it->second; }
  if (!pend) {  // already complete (or synchronous): InternalHigh is truth
    uint64_t bytes = 0;
    guest_read(c, c.gpr[RDX] + 8, bytes);
    guest_write(c, c.gpr[8], (uint32_t)bytes);
    c.gpr[RAX] = 1;
    return;
  }
  uint64_t tok = diag_wait_begin("GetOverlappedResult", c.gpr[RCX],
                                 c.gpr[9] ? 0xffffffffu : 0, guest_ret(c));
  bool done; uint32_t perr = 0;
  {
    std::unique_lock<std::mutex> lk(pend->m);
    if (c.gpr[9]) pend->cv.wait(lk, [&] { return pend->done; });
    done = pend->done; perr = pend->err;
    if (done) guest_write(c, c.gpr[8], pend->bytes);
  }
  diag_wait_end(tok, done ? "complete" : "incomplete");
  if (!done) { set_last_error(996); c.gpr[RAX] = 0; return; }  // IO_INCOMPLETE
  if (perr) { set_last_error(perr); c.gpr[RAX] = 0;
    std::lock_guard<std::mutex> g(o->pend_m); o->pending.erase(c.gpr[RDX]);
    return; }
  { std::lock_guard<std::mutex> g(o->pend_m); o->pending.erase(c.gpr[RDX]); }
  c.gpr[RAX] = 1;
}
void s_cancel_io(GuestCtx& c) {  // (handle) / CancelIoEx(handle, overlapped)
  auto o = file_at(c.gpr[RCX]);
  if (!o) { set_last_error(kErrInvalidHandle); c.gpr[RAX] = 0; return; }
  // Regular-file IO here completes on its worker; nothing to abort
  // mid-flight honestly -- report whether anything was pending.
  std::lock_guard<std::mutex> g(o->pend_m);
  bool any = c.gpr[RDX] ? o->pending.count(c.gpr[RDX]) != 0
                         : !o->pending.empty();
  if (!any) set_last_error(1168);  // ERROR_NOT_FOUND
  c.gpr[RAX] = any ? 1 : 0;
}
void s_set_file_pointer(GuestCtx& c) {  // (handle, distLow, distHigh*, method)
  auto o = file_at(c.gpr[RCX]);
  if (!o || !o->f) { set_last_error(kErrInvalidHandle); c.gpr[RAX] = 0xffffffffull; return; }
  int64_t dist = (int32_t)c.gpr[RDX];
  if (c.gpr[8]) {
    int32_t hi = 0; guest_read(c, c.gpr[8], hi);
    dist = (int64_t)(((uint64_t)(uint32_t)hi << 32) | (uint32_t)dist);
  }
  int whence = c.gpr[9] == 1 ? SEEK_CUR : c.gpr[9] == 2 ? SEEK_END : SEEK_SET;
  if (!file_seek64(o->f, dist, whence)) {
    set_last_error(kErrInvalidParameter); c.gpr[RAX] = 0xffffffffull; return;
  }
  int64_t pos = file_tell64(o->f);
  if (c.gpr[8]) guest_write(c, c.gpr[8], (int32_t)(pos >> 32));
  c.gpr[RAX] = (uint32_t)pos;
}
void s_get_file_size(GuestCtx& c) {  // (handle, highOut)
  auto o = file_at(c.gpr[RCX]);
  if (!o || !o->f) { set_last_error(kErrInvalidHandle); c.gpr[RAX] = 0xffffffffull; return; }
  uint64_t sz = file_size_of(o->f);
  if (c.gpr[RDX]) guest_write(c, c.gpr[RDX], (uint32_t)(sz >> 32));
  c.gpr[RAX] = (uint32_t)sz;
}
void s_get_file_size_ex(GuestCtx& c) {  // (handle, outI64)
  auto o = file_at(c.gpr[RCX]);
  if (!o || !o->f || !c.gpr[RDX]) {
    set_last_error(kErrInvalidHandle); c.gpr[RAX] = 0; return;
  }
  guest_write(c, c.gpr[RDX], (int64_t)file_size_of(o->f));
  c.gpr[RAX] = 1;
}
bool delete_path(const std::string& name, bool dir_only) {
  auto path = translate_write_path(name, false);
  std::error_code ec;
  if (!std::filesystem::exists(path, ec)) {
    set_last_error(kErrFileNotFound); return false;
  }
  if (dir_only && !std::filesystem::is_directory(path, ec)) {
    set_last_error(kErrPathNotFound); return false;
  }
  bool ok = std::filesystem::remove(path, ec);
  if (!ok) set_last_error(5);
  return ok;
}
void s_delete_file_w(GuestCtx& c) {
  c.gpr[RAX] = delete_path(wide_to_utf8(read_wide(c, c.gpr[RCX])), false) ? 1 : 0;
}
void s_remove_directory_w(GuestCtx& c) {
  c.gpr[RAX] = delete_path(wide_to_utf8(read_wide(c, c.gpr[RCX])), true) ? 1 : 0;
}
void s_create_directory_w(GuestCtx& c) {
  auto path = translate_write_path(wide_to_utf8(read_wide(c, c.gpr[RCX])));
  std::error_code ec;
  if (std::filesystem::exists(path, ec)) {
    set_last_error(kErrAlreadyExists); c.gpr[RAX] = 0; return;
  }
  bool ok = std::filesystem::create_directories(path, ec);
  if (!ok) set_last_error(kErrPathNotFound);
  c.gpr[RAX] = ok ? 1 : 0;
}
void s_copy_file_w(GuestCtx& c) {  // (src, dst, failIfExists)
  auto src = translate_path(wide_to_utf8(read_wide(c, c.gpr[RCX])));
  auto dst = translate_write_path(wide_to_utf8(read_wide(c, c.gpr[RDX])), false);
  std::error_code ec;
  if (!std::filesystem::exists(src, ec)) {
    set_last_error(kErrFileNotFound); c.gpr[RAX] = 0; return;
  }
  if (c.gpr[8] && std::filesystem::exists(dst, ec)) {
    set_last_error(kErrAlreadyExists); c.gpr[RAX] = 0; return;
  }
  std::filesystem::create_directories(dst.parent_path(), ec);
  bool ok = std::filesystem::copy_file(
      src, dst, std::filesystem::copy_options::overwrite_existing, ec);
  if (!ok) set_last_error(5);
  c.gpr[RAX] = ok ? 1 : 0;
}
void s_move_file_w(GuestCtx& c) {
  auto src = translate_path(wide_to_utf8(read_wide(c, c.gpr[RCX])));
  auto dst = translate_write_path(wide_to_utf8(read_wide(c, c.gpr[RDX])), false);
  std::error_code ec;
  if (!std::filesystem::exists(src, ec)) {
    set_last_error(kErrFileNotFound); c.gpr[RAX] = 0; return;
  }
  std::filesystem::create_directories(dst.parent_path(), ec);
  std::filesystem::rename(src, dst, ec);
  if (ec) {  // cross-device fallback: copy + remove
    ec.clear();
    if (std::filesystem::copy_file(
            src, dst, std::filesystem::copy_options::overwrite_existing, ec))
      std::filesystem::remove(src, ec);
  }
  c.gpr[RAX] = std::filesystem::exists(dst, ec) ? 1 : 0;
}
void s_replace_file_w(GuestCtx& c) {  // (replaced, replacement, backup, ...)
  auto replaced = translate_write_path(wide_to_utf8(read_wide(c, c.gpr[RCX])));
  auto replacement = translate_path(wide_to_utf8(read_wide(c, c.gpr[RDX])));
  std::error_code ec;
  if (!std::filesystem::exists(replaced, ec) ||
      !std::filesystem::exists(replacement, ec)) {
    set_last_error(kErrFileNotFound); c.gpr[RAX] = 0; return;
  }
  if (c.gpr[8]) {
    auto backup = translate_write_path(wide_to_utf8(read_wide(c, c.gpr[8])), false);
    std::filesystem::copy_file(
        replaced, backup,
        std::filesystem::copy_options::overwrite_existing, ec);
  }
  bool ok = std::filesystem::copy_file(
      replacement, replaced,
      std::filesystem::copy_options::overwrite_existing, ec);
  if (ok) std::filesystem::remove(replacement, ec);
  c.gpr[RAX] = ok ? 1 : 0;
}
void s_get_file_attributes_w(GuestCtx& c) {
  auto path = translate_path(wide_to_utf8(read_wide(c, c.gpr[RCX])));
  std::error_code ec;
  if (!std::filesystem::exists(path, ec)) {
    set_last_error(kErrFileNotFound); c.gpr[RAX] = 0xffffffffull; return;
  }
  c.gpr[RAX] = std::filesystem::is_directory(path, ec) ? 0x10 : 0x80;
}
bool wildcard_match(const std::string& pat, const std::string& name) {
  size_t p = 0, n = 0, star = std::string::npos, mark = 0;
  auto lower = [](char ch) { return (char)std::tolower((uint8_t)ch); };
  while (n < name.size()) {
    if (p < pat.size() && (pat[p] == '?' || lower(pat[p]) == lower(name[n]))) {
      p++; n++;
    } else if (p < pat.size() && pat[p] == '*') {
      star = p++; mark = n;
    } else if (star != std::string::npos) {
      p = star + 1; n = ++mark;
    } else return false;
  }
  while (p < pat.size() && pat[p] == '*') p++;
  return p == pat.size();
}
void fill_find_data(GuestCtx& c, uint64_t at, const std::filesystem::path& p) {
  if (!guest_range(c, at, 592)) return;
  std::memset(c.mem + at, 0, 592);
  std::error_code ec;
  bool dir = std::filesystem::is_directory(p, ec);
  guest_write(c, at, (uint32_t)(dir ? 0x10 : 0x80));
  uint64_t sz = dir ? 0 : std::filesystem::file_size(p, ec);
  guest_write(c, at + 28, (uint32_t)(sz >> 32));
  guest_write(c, at + 32, (uint32_t)sz);
#if defined(__unix__) || defined(__ANDROID__)
  struct stat st {};
  if (stat(p.c_str(), &st) == 0) {
    uint64_t ft = ((uint64_t)st.st_mtime + 11644473600ull) * 10000000ull;
    guest_write(c, at + 4, ft);
    guest_write(c, at + 12, ft);
    guest_write(c, at + 20, ft);
  }
#endif
  write_wide(c, at + 44, utf8_to_wide(p.filename().string()));
}
void s_find_first_file_w(GuestCtx& c) {  // (pattern, findData)
  std::string pattern = wide_to_utf8(read_wide(c, c.gpr[RCX]));
  for (char& ch : pattern) if (ch == '\\') ch = '/';
  size_t slash = pattern.find_last_of('/');
  std::string dir = slash == std::string::npos ? "." : pattern.substr(0, slash);
  std::string leaf = slash == std::string::npos ? pattern
                                                : pattern.substr(slash + 1);
  auto host_dir = translate_path(dir);
  std::error_code ec;
  auto o = std::make_shared<FileObj>();
  o->is_find = true;
  if (std::filesystem::is_directory(host_dir, ec)) {
    for (auto& e : std::filesystem::directory_iterator(host_dir, ec)) {
      if (wildcard_match(leaf, e.path().filename().string()))
        o->entries.push_back(e.path());
    }
  }
  std::sort(o->entries.begin(), o->entries.end());
  if (o->entries.empty()) {
    set_last_error(kErrFileNotFound); c.gpr[RAX] = ~0ull; return;
  }
  fill_find_data(c, c.gpr[RDX], o->entries[0]);
  o->entry_idx = 1;
  c.gpr[RAX] = next_file_handle(o);
  // File handle itself is waitable: overlapped completion signals
  // it when OVERLAPPED.hEvent is null (manual-reset, starts clear).
  register_waitable_handle(c.gpr[RAX], true, false);
}
void s_find_next_file_w(GuestCtx& c) {
  auto o = file_at(c.gpr[RCX]);
  if (!o || !o->is_find) {
    set_last_error(kErrInvalidHandle); c.gpr[RAX] = 0; return;
  }
  if (o->entry_idx >= o->entries.size()) {
    set_last_error(18);  // ERROR_NO_MORE_FILES
    c.gpr[RAX] = 0; return;
  }
  fill_find_data(c, c.gpr[RDX], o->entries[o->entry_idx++]);
  c.gpr[RAX] = 1;
}
void s_find_close(GuestCtx& c) {
  c.gpr[RAX] = batch3_close_handle(c.gpr[RCX]) ? 1 : 0;
  if (!c.gpr[RAX]) set_last_error(kErrInvalidHandle);
}
void s_get_full_path_name_w(GuestCtx& c) {  // (name, size, buffer, filePart)
  std::string name = wide_to_utf8(read_wide(c, c.gpr[RCX]));
  for (char& ch : name) if (ch == '/') ch = '\\';
  std::string full = (name.size() >= 2 && name[1] == ':')
                         ? name
                         : "C:\\Games\\DevilMayCry5\\" + name;
  std::u16string w = utf8_to_wide(full);
  if (!c.gpr[8] || c.gpr[RDX] <= w.size()) {
    c.gpr[RAX] = w.size() + 1; return;
  }
  write_wide(c, c.gpr[8], w);
  if (c.gpr[9]) {
    size_t slash = full.find_last_of('\\');
    guest_write(c, c.gpr[9],
                c.gpr[8] + (uint64_t)(slash == std::string::npos ? 0 : slash + 1) * 2);
  }
  c.gpr[RAX] = w.size();
}
void s_get_full_path_name_a(GuestCtx& c) {  // (name, size, buffer, filePart)
  std::string name = read_narrow(c, c.gpr[RCX]);
  for (char& ch : name) if (ch == '/') ch = '\\';
  std::string full = (name.size() >= 2 && name[1] == ':')
                         ? name
                         : "C:\\Games\\DevilMayCry5\\" + name;
  if (!c.gpr[8] || c.gpr[RDX] <= full.size()) {
    c.gpr[RAX] = full.size() + 1; return;
  }
  for (size_t i = 0; i <= full.size(); i++)
    guest_write(c, c.gpr[8] + i, (uint8_t)full[i]);
  if (c.gpr[9]) {
    size_t slash = full.find_last_of('\\');
    guest_write(c, c.gpr[9],
                c.gpr[8] + (slash == std::string::npos ? 0 : slash + 1));
  }
  c.gpr[RAX] = full.size();
}
// INI profile strings. Windows profile files are commonly UTF-16LE
// with BOM (WritePrivateProfileStringW output) or ANSI/UTF-8; decode
// all, trim space, skip ;/# comments, match section/key ASCII
// case-insensitively, preserve order/case for enumeration. Null
// section lists section names, null key lists key names, both as
// double-NUL-terminated wide lists (guest line-split source).
struct IniFile {
  bool found = false;
  std::vector<std::pair<std::string,
                        std::vector<std::pair<std::string, std::string>>>>
      sections;
};
std::string ini_trim(const std::string& v) {
  size_t a = v.find_first_not_of(" \t\r\n");
  if (a == std::string::npos) return "";
  size_t b = v.find_last_not_of(" \t\r\n");
  return v.substr(a, b - a + 1);
}
std::string ini_lower(std::string v) {
  for (char& ch : v) ch = (char)std::tolower((uint8_t)ch);
  return v;
}
const std::vector<std::pair<std::string, std::string>>* ini_section(
    const IniFile& ini, const std::string& section);
IniFile read_ini(const std::filesystem::path& path) {
  IniFile ini;
  std::ifstream in(path, std::ios::binary);
  if (!in) return ini;
  ini.found = true;
  std::string raw((std::istreambuf_iterator<char>(in)),
                  std::istreambuf_iterator<char>());
  std::string text;
  auto decode16 = [&](bool big_endian, size_t skip) {
    std::u16string w;
    for (size_t i = skip; i + 1 < raw.size(); i += 2) {
      uint16_t v = big_endian
          ? (uint16_t)(((uint8_t)raw[i] << 8) | (uint8_t)raw[i + 1])
          : (uint16_t)((uint8_t)raw[i] | ((uint8_t)raw[i + 1] << 8));
      if (v != 0xFEFF) w.push_back((char16_t)v);
    }
    return wide_to_utf8(w);
  };
  if (raw.size() >= 2 && (uint8_t)raw[0] == 0xFF && (uint8_t)raw[1] == 0xFE)
    text = decode16(false, 2);                     // UTF-16LE BOM
  else if (raw.size() >= 2 && (uint8_t)raw[0] == 0xFE &&
           (uint8_t)raw[1] == 0xFF)
    text = decode16(true, 2);                      // UTF-16BE BOM
  else if (raw.size() >= 3 && (uint8_t)raw[0] == 0xEF &&
           (uint8_t)raw[1] == 0xBB && (uint8_t)raw[2] == 0xBF)
    text = raw.substr(3);                          // UTF-8 BOM
  else if (raw.size() >= 4 && raw[1] == 0 && raw[3] == 0 && raw[0] != 0)
    text = decode16(false, 0);                     // UTF-16LE, no BOM
  else
    text = raw;
  std::string section;
  size_t pos = 0;
  while (pos <= text.size()) {
    size_t nl = text.find('\n', pos);
    std::string line = ini_trim(text.substr(
        pos, nl == std::string::npos ? std::string::npos : nl - pos));
    pos = nl == std::string::npos ? text.size() + 1 : nl + 1;
    if (line.empty() || line[0] == ';' || line[0] == '#') continue;
    if (line.size() >= 2 && line.front() == '[' && line.back() == ']') {
      section = ini_trim(line.substr(1, line.size() - 2));
      bool exists = false;
      for (auto& sec : ini.sections)
        if (ini_lower(sec.first) == ini_lower(section)) exists = true;
      if (!exists) ini.sections.push_back({section, {}});
      continue;
    }
    size_t eq = line.find('=');
    if (eq == std::string::npos) continue;
    std::string key = ini_trim(line.substr(0, eq));
    std::string value = ini_trim(line.substr(eq + 1));
    if (value.size() >= 2 && value.front() == '"' && value.back() == '"')
      value = value.substr(1, value.size() - 2);
    if (!ini_section(ini, section)) ini.sections.push_back({section, {}});
    for (auto& sec : ini.sections) {
      if (ini_lower(sec.first) != ini_lower(section)) continue;
      bool replaced = false;
      for (auto& kv : sec.second)
        if (ini_lower(kv.first) == ini_lower(key)) {
          kv.second = value; replaced = true;
        }
      if (!replaced) sec.second.push_back({key, value});
    }
  }
  return ini;
}
const std::vector<std::pair<std::string, std::string>>* ini_section(
    const IniFile& ini, const std::string& section) {
  for (auto& sec : ini.sections)
    if (ini_lower(sec.first) == ini_lower(section)) return &sec.second;
  return nullptr;
}
void s_get_private_profile_string_w(GuestCtx& c) {
  // (section, key, default, buffer, size, file); null section/key
  // enumerates names as a double-NUL wide list.
  bool has_section = c.gpr[RCX] != 0, has_key = c.gpr[RDX] != 0;
  std::string section = has_section ? wide_to_utf8(read_wide(c, c.gpr[RCX])) : "";
  std::string key = has_key ? wide_to_utf8(read_wide(c, c.gpr[RDX])) : "";
  std::string def = c.gpr[8] ? wide_to_utf8(read_wide(c, c.gpr[8])) : "";
  uint64_t buf = c.gpr[9];
  uint32_t size = (uint32_t)stack_arg(c, 0);
  std::string file = wide_to_utf8(read_wide(c, stack_arg(c, 1)));
  auto ini = read_ini(translate_path(file));
  if (!ini.found) set_last_error(kErrFileNotFound);
  if (!buf || !size) { c.gpr[RAX] = 0; return; }
  if (!has_section || !has_key) {
    std::vector<std::string> names;
    if (!has_section) {
      for (auto& sec : ini.sections)
        if (!sec.first.empty()) names.push_back(sec.first);
    } else if (auto* keys = ini_section(ini, section)) {
      for (auto& kv : *keys) names.push_back(kv.first);
    }
    // Write names each NUL-terminated plus a final extra NUL; on
    // truncation return size-2 with the double NUL intact.
    size_t written = 0;
    bool truncated = false;
    for (auto& name : names) {
      std::u16string w = utf8_to_wide(name);
      if (written + w.size() + 2 > size) { truncated = true; break; }
      write_wide(c, buf + written * 2, w);
      written += w.size() + 1;
    }
    if (size >= 2) {
      guest_write(c, buf + (size - 2) * 2, (uint16_t)0);
      guest_write(c, buf + (size - 1) * 2, (uint16_t)0);
    }
    if (!truncated && written + 1 <= size)
      guest_write(c, buf + written * 2, (uint16_t)0);
    c.gpr[RAX] = truncated ? (size >= 2 ? size - 2 : 0) : written;
    wwise_gate("config",
        (file + " [" + (has_section ? section : std::string("(null)")) +
         "] " + (has_key ? key : std::string("(null)")) + " list=" +
         std::to_string(names.size()) + " found=" +
         std::to_string((int)ini.found)).c_str(), c.gpr[RAX]);
    if (file_log_on())
      std::fprintf(stderr,
                   "checkpoint file op=GetPrivateProfileStringW file=%s "
                   "section=%s key=%s list=%zu found=%d ret=%llu\n",
                   file.c_str(), has_section ? section.c_str() : "(null)",
                   has_key ? key.c_str() : "(null)", names.size(),
                   (int)ini.found, (unsigned long long)c.gpr[RAX]);
    return;
  }
  std::string value = def;
  if (auto* keys = ini_section(ini, section))
    for (auto& kv : *keys)
      if (ini_lower(kv.first) == ini_lower(key)) value = kv.second;
  std::u16string w = utf8_to_wide(value);
  size_t n = std::min<size_t>(w.size(), size - 1);
  write_wide(c, buf, w.substr(0, n));
  c.gpr[RAX] = n;  // == size-1 exactly when truncated
  {
    static std::mutex cm; static std::unordered_set<std::string> seen;
    std::string id = file + "|" + section + "|" + key + "|" + value;
    std::lock_guard<std::mutex> g(cm);
    if (seen.insert(id).second) {
      std::fprintf(stderr,
                   "checkpoint config file=%s section=%s key=%s value=%s "
                   "default=%s found=%d\n",
                   file.c_str(), section.c_str(), key.c_str(),
                   value.c_str(), def.c_str(), (int)ini.found);
      // Config in gate order: an audio-off / wrong-device config
      // value read before Term is a sink-never-attempted cause.
      wwise_gate("config",
          (file + " [" + section + "] " + key + "=" + value +
           " default=" + def + " found=" + std::to_string((int)ini.found))
              .c_str(), n);
    }
  }
}
void s_write_private_profile_string_w(GuestCtx& c) {
  // (section, key, string, file); null key deletes the section,
  // null string deletes the key. Written UTF-16LE with BOM.
  if (!c.gpr[RCX]) { set_last_error(kErrInvalidParameter); c.gpr[RAX] = 0; return; }
  std::string section = wide_to_utf8(read_wide(c, c.gpr[RCX]));
  std::string file = wide_to_utf8(read_wide(c, c.gpr[9]));
  auto path = translate_write_path(file);
  auto ini = read_ini(path);
  auto find_sec = [&]() -> size_t {
    for (size_t i = 0; i < ini.sections.size(); i++)
      if (ini_lower(ini.sections[i].first) == ini_lower(section)) return i;
    ini.sections.push_back({section, {}});
    return ini.sections.size() - 1;
  };
  if (!c.gpr[RDX]) {  // delete whole section
    size_t i = find_sec();
    ini.sections.erase(ini.sections.begin() + (long)i);
  } else {
    std::string key = wide_to_utf8(read_wide(c, c.gpr[RDX]));
    auto& keys = ini.sections[find_sec()].second;
    keys.erase(std::remove_if(keys.begin(), keys.end(),
                              [&](const std::pair<std::string, std::string>& kv) {
                                return ini_lower(kv.first) == ini_lower(key);
                              }),
               keys.end());
    if (c.gpr[8])
      keys.push_back({key, wide_to_utf8(read_wide(c, c.gpr[8]))});
  }
  std::error_code ec;
  std::filesystem::create_directories(path.parent_path(), ec);
  // Atomic: truncating in place left a corrupt config on crash/kill,
  // guest then repeated setup. tmp+fsync+rename like save.cpp.
  std::filesystem::path tmp = path; tmp += ".tmp";
  std::ofstream out(tmp, std::ios::binary | std::ios::trunc);
  if (!out) { set_last_error(5); c.gpr[RAX] = 0; return; }
  std::string text;
  for (auto& sec : ini.sections) {
    if (!sec.first.empty()) text += "[" + sec.first + "]\r\n";
    for (auto& kv : sec.second) text += kv.first + "=" + kv.second + "\r\n";
  }
  std::u16string w = utf8_to_wide(text);
  const uint8_t bom[2] = {0xFF, 0xFE};
  out.write((const char*)bom, 2);
  for (char16_t ch : w) {
    uint8_t b[2] = {(uint8_t)(ch & 0xFF), (uint8_t)(ch >> 8)};
    out.write((const char*)b, 2);
  }
  out.flush();
#if defined(__unix__) || defined(__ANDROID__)
  // ofstream has no portable fd; reopen tmp for fsync before rename.
  if (out) { out.close();
    if (FILE* tf = std::fopen(tmp.string().c_str(), "rb+")) {
      ::fsync(::fileno(tf)); std::fclose(tf); }
  } else out.close();
#else
  out.close();
#endif
  ec.clear();
  std::filesystem::rename(tmp, path, ec);
  bool ok = !ec;
  if (!ok) std::filesystem::remove(tmp, ec);
  std::fprintf(stderr,
      "checkpoint save_persist config_write file=%s guest=%s ok=%d\n",
      file.c_str(), path.string().c_str(), ok ? 1 : 0);
  if (!ok) set_last_error(5);
  c.gpr[RAX] = ok ? 1 : 0;
}

// ---- CRT stdio ----
std::shared_ptr<FileObj> std_stream(int idx) {
  static std::shared_ptr<FileObj> streams[3];
  static std::mutex m;
  std::lock_guard<std::mutex> g(m);
  if (!streams[idx]) {
    auto o = std::make_shared<FileObj>();
    o->f = idx == 0 ? stdin : idx == 1 ? stdout : stderr;
    o->closable = false;
    streams[idx] = o;
  }
  return streams[idx];
}
void s_acrt_iob_func(GuestCtx& c) {  // 0 stdin 1 stdout 2 stderr
  int idx = (int)c.gpr[RCX];
  if (idx < 0 || idx > 2) { c.gpr[RAX] = 0; return; }
  static uint64_t handles[3] = {0, 0, 0};
  if (!handles[idx]) handles[idx] = next_file_handle(std_stream(idx));
  c.gpr[RAX] = handles[idx];
}
void s_fopen(GuestCtx& c) {  // (path, mode) narrow, guest-root relative
  std::string path = read_narrow(c, c.gpr[RCX]);
  std::string mode = read_narrow(c, c.gpr[RDX]);
  if (path.empty() || mode.empty()) { c.gpr[RAX] = 0; return; }
  bool write_mode = mode[0] == 'w' || mode[0] == 'a' ||
                    mode.find('+') != std::string::npos;
  auto host = write_mode ? translate_write_path(path, mode[0] != 'w')
                         : translate_path(path);
  std::error_code ec;
  if (mode[0] == 'w' || mode[0] == 'a')
    std::filesystem::create_directories(host.parent_path(), ec);
  std::string m = mode;
  if (m.find('b') == std::string::npos) m += 'b';
  std::FILE* f = std::fopen(host.string().c_str(), m.c_str());
  if (!f) {
    open_trace("fopen", path.c_str(), 0, 0);
    if (file_log_on())
      std::fprintf(stderr,
                   "checkpoint file op=fopen path=%s mode=%s result=NULL "
                   "errno=%d\n", path.c_str(), mode.c_str(), errno);
    c.gpr[RAX] = 0; return;
  }
  auto o = std::make_shared<FileObj>();
  o->f = f;
  o->path = path;
  c.gpr[RAX] = next_file_handle(o);
  // File handle itself is waitable: overlapped completion signals
  // it when OVERLAPPED.hEvent is null (manual-reset, starts clear).
  register_waitable_handle(c.gpr[RAX], true, false);
  open_trace("fopen", path.c_str(), c.gpr[RAX], file_size_of(f));
  if (file_log_on())
    std::fprintf(stderr,
                 "checkpoint file op=fopen path=%s mode=%s result=0x%llx "
                 "size=%llu\n", path.c_str(), mode.c_str(),
                 (unsigned long long)c.gpr[RAX],
                 (unsigned long long)file_size_of(f));
}
void s_fclose(GuestCtx& c) {
  auto o = file_at(c.gpr[RCX]);
  if (!o || !o->f || !o->closable) { c.gpr[RAX] = (uint64_t)-1; return; }
  batch3_close_handle(c.gpr[RCX]);
  c.gpr[RAX] = 0;
}
void s_fflush(GuestCtx& c) {
  if (!c.gpr[RCX]) { std::fflush(nullptr); c.gpr[RAX] = 0; return; }
  auto o = file_at(c.gpr[RCX]);
  c.gpr[RAX] = o && o->f && std::fflush(o->f) == 0 ? 0 : (uint64_t)-1;
}
void s_ferror(GuestCtx& c) {
  auto o = file_at(c.gpr[RCX]);
  c.gpr[RAX] = o && o->f && std::ferror(o->f) ? 1 : 0;
}
void s_fread(GuestCtx& c) {  // (ptr, size, count, stream)
  auto o = file_at(c.gpr[9]);
  if (!o || !o->f || !c.gpr[RDX]) { c.gpr[RAX] = 0; return; }
  if (c.gpr[8] && c.gpr[RDX] > ~0ull / c.gpr[8]) { c.gpr[RAX] = 0; return; }
  uint64_t bytes = c.gpr[RDX] * c.gpr[8];
  if (bytes && !guest_buf_ok(c, c.gpr[RCX], bytes)) { c.gpr[RAX] = 0; return; }
  c.gpr[RAX] = std::fread(c.mem + c.gpr[RCX], (size_t)c.gpr[RDX],
                          (size_t)c.gpr[8], o->f);
  diag_file_read(c.gpr[RAX] * c.gpr[RDX]);  // heartbeat reads= honesty:
  // CRT fread bypassed the counter (pak reads showed 0)
  if (file_log_on())
    std::fprintf(stderr,
                 "checkpoint file op=fread path=%s size=%llu count=%llu "
                 "got=%llu buf=0x%llx head=%s\n",
                 o->path.c_str(), (unsigned long long)c.gpr[RDX],
                 (unsigned long long)c.gpr[8],
                 (unsigned long long)c.gpr[RAX],
                 (unsigned long long)c.gpr[RCX],
                 head_hex(c, c.gpr[RCX],
                          (size_t)(c.gpr[RAX] * c.gpr[RDX])).c_str());
}
void s_fwrite(GuestCtx& c) {
  auto o = file_at(c.gpr[9]);
  if (!o || !o->f || !c.gpr[RDX]) { c.gpr[RAX] = 0; return; }
  if (c.gpr[8] && c.gpr[RDX] > ~0ull / c.gpr[8]) { c.gpr[RAX] = 0; return; }
  uint64_t bytes = c.gpr[RDX] * c.gpr[8];
  if (bytes && !guest_buf_ok(c, c.gpr[RCX], bytes)) { c.gpr[RAX] = 0; return; }
  c.gpr[RAX] = std::fwrite(c.mem + c.gpr[RCX], (size_t)c.gpr[RDX],
                           (size_t)c.gpr[8], o->f);
  diag_file_write(c.gpr[RAX] * c.gpr[RDX]);
}
void s_p_commode(GuestCtx& c) {
  static std::mutex m;
  static std::unordered_map<const uint8_t*, uint64_t> slots;
  std::lock_guard<std::mutex> g(m);
  auto it = slots.find(c.mem);
  if (it == slots.end()) it = slots.emplace(c.mem, alloc_guest(c, 8)).first;
  c.gpr[RAX] = it->second;
}
static int g_fmode = 0;
void s_set_fmode(GuestCtx& c) {
  int prev = g_fmode;
  g_fmode = (int)c.gpr[RCX];
  c.gpr[RAX] = (uint64_t)(int64_t)prev;
}
void s_remove(GuestCtx& c) {
  c.gpr[RAX] = delete_path(read_narrow(c, c.gpr[RCX]), false) ? 0 : (uint64_t)-1;
}
static int g_thread_locale = 0;
void s_configthreadlocale(GuestCtx& c) {
  int prev = g_thread_locale;
  if ((int)c.gpr[RCX] >= 0) g_thread_locale = (int)c.gpr[RCX];
  c.gpr[RAX] = (uint64_t)(int64_t)prev;
}
// printf core over a guest va_list (array of 8-byte slots; doubles in
// slots, as Win64 variadic). Supports flags/width/precision/length and
// d i u x X o c s p f F e E g G %. Wide variant: format/output UTF-16,
// %s reads wide, %hs narrow (and vice versa for narrow).
struct VaArgs {
  GuestCtx& c; uint64_t at; size_t idx = 0;
  uint64_t next() {
    uint64_t v = 0;
    if (at) guest_read(c, at + idx * 8, v);
    idx++;
    return v;
  }
};
std::string format_core(GuestCtx& c, const std::string& fmt, uint64_t va,
                        bool wide) {
  VaArgs args{c, va};
  std::string out;
  out.reserve(256);
  for (size_t i = 0; i < fmt.size(); i++) {
    if (out.size() >= (1u << 20)) break;  // printf output cap
    if (fmt[i] != '%') { out.push_back(fmt[i]); continue; }
    size_t start = i;
    i++;
    if (i >= fmt.size()) { out.push_back('%'); break; }
    if (fmt[i] == '%') { out.push_back('%'); continue; }
    std::string spec = "%";
    while (i < fmt.size() && std::strchr("-+ #0'", fmt[i])) spec.push_back(fmt[i++]);
    if (i < fmt.size() && fmt[i] == '*') {
      int32_t w = (int32_t)args.next();
      spec += std::to_string(std::max(-4096, std::min(4096, w)));
      i++;
    } else {
      long w = 0;
      while (i < fmt.size() && std::isdigit((uint8_t)fmt[i]))
        w = std::min(4096L, w * 10 + (fmt[i++] - '0'));
      if (w) spec += std::to_string(w);
    }
    if (i < fmt.size() && fmt[i] == '.') {
      spec.push_back(fmt[i++]);
      if (i < fmt.size() && fmt[i] == '*') {
        int32_t pr = (int32_t)args.next();
        spec += std::to_string(std::max(0, std::min(4096, pr)));
        i++;
      } else {
        long pr = 0; bool any = false;
        while (i < fmt.size() && std::isdigit((uint8_t)fmt[i])) {
          pr = std::min(4096L, pr * 10 + (fmt[i++] - '0')); any = true;
        }
        if (any) spec += std::to_string(pr);
      }
    }
    std::string length;
    while (i < fmt.size() && std::strchr("hlztjw", fmt[i])) length.push_back(fmt[i++]);
    if (fmt.compare(i, 3, "I64") == 0) { length = "ll"; i += 3; }
    else if (fmt.compare(i, 3, "I32") == 0) { length = ""; i += 3; }
    if (i >= fmt.size()) { out += fmt.substr(start); break; }
    char conv = fmt[i];
    char buf[512];
    auto emit = [&](const char* host_spec, auto value) {
      std::snprintf(buf, sizeof(buf), host_spec, value);
      out += buf;
    };
    switch (conv) {
      case 'd': case 'i': {
        uint64_t v = args.next();
        if (length == "ll" || length == "l" || length == "z")
          emit((spec + "lld").c_str(), (long long)(int64_t)v);
        else emit((spec + "d").c_str(), (int)(int32_t)v);
        break;
      }
      case 'u': case 'x': case 'X': case 'o': {
        uint64_t v = args.next();
        std::string hs = spec + (length == "ll" || length == "l" || length == "z"
                                     ? "ll" : "") + conv;
        if (length == "ll" || length == "l" || length == "z")
          emit(hs.c_str(), (unsigned long long)v);
        else emit(hs.c_str(), (unsigned)(uint32_t)v);
        break;
      }
      case 'c': {
        uint64_t v = args.next();
        emit((spec + "c").c_str(), (int)v);
        break;
      }
      case 'p': {
        uint64_t v = args.next();
        std::snprintf(buf, sizeof(buf), "%016llX", (unsigned long long)v);
        out += buf;
        break;
      }
      case 's': case 'S': {
        uint64_t v = args.next();
        // MSVC: %hs is always narrow and %ls/%ws always wide; bare %s
        // follows the function and %S is the opposite. "%hs" used to
        // read wide in narrow sprintf, so every type name the engine
        // built that way was garbled (device 2026-12-29).
        const bool arg_wide = length == "h" ? false
            : (length == "l" || length == "w") ? true
            : (conv == 'S') != wide;
        std::string s = !v ? "(null)"
                        : arg_wide ? wide_to_utf8(read_wide(c, v, 8192))
                                   : read_narrow(c, v, 8192);
        // Precision truncates; width pads (host snprintf on the string).
        emit((spec + "s").c_str(), s.c_str());
        break;
      }
      case 'f': case 'F': case 'e': case 'E': case 'g': case 'G': {
        uint64_t v = args.next();
        double d; std::memcpy(&d, &v, 8);
        emit((spec + conv).c_str(), d);
        break;
      }
      case 'n': {
        uint64_t v = args.next();
        if (v) guest_write(c, v, (int32_t)out.size());
        break;
      }
      default:
        out += fmt.substr(start, i - start + 1);
        break;
    }
  }
  return out;
}
// Throttled printf logging: the game formats path/log strings in a hot
// loop, so one checkpoint line per call floods the terminal and slows
// the run it is meant to diagnose (device screenshot 2026-12-26).
// Log the first calls, then one line per 4096 with the running total;
// formatting itself is never throttled, only the diagnostic line.
bool printf_log_on(std::atomic<uint64_t>& seq, uint64_t& n) {
  n = seq.fetch_add(1) + 1;
  return n <= 8 || (n % 65536) == 0;
}
// The engine's own messages. DMC5RT_LOG goes to logcat on Android, which
// the exported log does not contain, so these were never seen. Each new
// text is printed once; capped, so a hot format loop cannot flood.
void guest_msg(const char* src, const std::string& text) {
  static std::mutex m;
  static std::set<size_t> seen;
  static int plain = 0, alarming = 0;
  if (text.size() < 4) return;
  std::string low = text.substr(0, 600);
  for (auto& ch : low) ch = (char)std::tolower((uint8_t)ch);
  const bool bad = low.find("error") != std::string::npos ||
                   low.find("fail") != std::string::npos ||
                   low.find("warn") != std::string::npos ||
                   low.find("assert") != std::string::npos;
  std::lock_guard<std::mutex> l(m);
  if (!seen.insert(std::hash<std::string>{}(low)).second) return;
  if (bad ? alarming >= 200 : (plain >= 300 || text.size() < 24)) {
    seen.erase(std::hash<std::string>{}(low));
    return;
  }
  (bad ? alarming : plain)++;
  std::string line = text.substr(0, 600);
  for (auto& ch : line) if (ch == '\n' || ch == '\r') ch = ' ';
  std::fprintf(stderr, "checkpoint guest_msg src=%s %s\n", src, line.c_str());
}
void s_stdio_vsprintf(GuestCtx& c) {  // (buffer, format, va) via options arg
  // __stdio_common_vsprintf(options, buffer, count, format, locale, va)
  std::string fmt = read_narrow(c, c.gpr[9]);
  std::string out = format_core(c, fmt, stack_arg(c, 1), false);
  uint64_t count = c.gpr[8];
  static std::atomic<uint64_t> log_seq{0};
  uint64_t log_n = 0;
  if (printf_log_on(log_seq, log_n))
    std::fprintf(stderr,
                 "checkpoint printf fn=vsprintf seq=%llu count=%llu out=%zu buf=0x%llx\n",
                 (unsigned long long)log_n, (unsigned long long)count,
                 out.size(), (unsigned long long)c.gpr[RDX]);
  guest_msg("sprintf", out);
  if (c.gpr[RDX] && count) {
    size_t n = std::min<size_t>(out.size(), count - 1);
    write_narrow(c, c.gpr[RDX], out.substr(0, n));
  }
  c.gpr[RAX] = out.size();
}
void s_stdio_vswprintf(GuestCtx& c) {
  std::string fmt = wide_to_utf8(read_wide(c, c.gpr[9]));
  std::string out = format_core(c, fmt, stack_arg(c, 1), true);
  guest_msg("swprintf", out);
  std::u16string w = utf8_to_wide(out);
  uint64_t count = c.gpr[8];
  static std::atomic<uint64_t> log_seq{0};
  uint64_t log_n = 0;
  if (printf_log_on(log_seq, log_n))
    std::fprintf(stderr,
                 "checkpoint printf fn=vswprintf seq=%llu count=%llu out=%zu buf=0x%llx\n",
                 (unsigned long long)log_n, (unsigned long long)count,
                 w.size(), (unsigned long long)c.gpr[RDX]);
  if (c.gpr[RDX] && count) {
    size_t n = std::min<size_t>(w.size(), count - 1);
    write_wide(c, c.gpr[RDX], w.substr(0, n));
  }
  c.gpr[RAX] = w.size();
}
void s_stdio_vfprintf(GuestCtx& c) {
  // __stdio_common_vfprintf(options, stream, format, locale, va)
  auto o = file_at(c.gpr[RDX]);
  std::string fmt = read_narrow(c, c.gpr[8]);
  std::string out = format_core(c, fmt, stack_arg(c, 1), false);
  if (o && o->f) {
    std::fwrite(out.data(), 1, out.size(), o->f);
    std::fflush(o->f);
  } else guest_msg("fprintf", out);
  c.gpr[RAX] = out.size();
}
void s_stdio_vswscanf(GuestCtx& c) {
  // __stdio_common_vswscanf(options, buffer, count, format, locale, va)
  std::string input = wide_to_utf8(read_wide(c, c.gpr[RDX]));
  std::string fmt = wide_to_utf8(read_wide(c, c.gpr[9]));
  VaArgs args{c, stack_arg(c, 1)};
  size_t pos = 0;
  int assigned = 0;
  auto skip_ws = [&] {
    while (pos < input.size() && std::isspace((uint8_t)input[pos])) pos++;
  };
  for (size_t i = 0; i < fmt.size(); i++) {
    if (std::isspace((uint8_t)fmt[i])) { skip_ws(); continue; }
    if (fmt[i] != '%') {
      if (pos < input.size() && input[pos] == fmt[i]) pos++;
      else break;
      continue;
    }
    i++;
    bool suppress = false;
    if (i < fmt.size() && fmt[i] == '*') { suppress = true; i++; }
    while (i < fmt.size() && std::isdigit((uint8_t)fmt[i])) i++;
    std::string length;
    while (i < fmt.size() && std::strchr("hl", fmt[i])) length.push_back(fmt[i++]);
    if (i >= fmt.size()) break;
    char conv = fmt[i];
    if (conv == '%') {
      skip_ws();
      if (pos < input.size() && input[pos] == '%') pos++;
      continue;
    }
    uint64_t dest = suppress ? 0 : args.next();
    if (conv != 'c') skip_ws();
    if (pos >= input.size()) break;
    const char* begin = input.c_str() + pos;
    char* end = nullptr;
    bool ok = false;
    if (conv == 'd' || conv == 'i') {
      long long v = std::strtoll(begin, &end, conv == 'i' ? 0 : 10);
      ok = end != begin;
      if (ok && dest) {
        if (length == "ll" || length == "l") guest_write(c, dest, (int64_t)v);
        else guest_write(c, dest, (int32_t)v);
      }
    } else if (conv == 'u' || conv == 'x' || conv == 'X' || conv == 'o') {
      unsigned long long v = std::strtoull(
          begin, &end, conv == 'u' ? 10 : conv == 'o' ? 8 : 16);
      ok = end != begin;
      if (ok && dest) {
        if (length == "ll" || length == "l") guest_write(c, dest, (uint64_t)v);
        else guest_write(c, dest, (uint32_t)v);
      }
    } else if (conv == 'f' || conv == 'e' || conv == 'g' || conv == 'a') {
      double v = std::strtod(begin, &end);
      ok = end != begin;
      if (ok && dest) {
        if (length == "l") guest_write(c, dest, v);
        else guest_write(c, dest, (float)v);
      }
    } else if (conv == 's') {
      size_t start = pos;
      while (pos < input.size() && !std::isspace((uint8_t)input[pos])) pos++;
      ok = pos > start;
      if (ok && dest)
        write_wide(c, dest, utf8_to_wide(input.substr(start, pos - start)));
      end = (char*)begin + (pos - start);
    } else if (conv == 'c') {
      ok = true;
      if (dest) guest_write(c, dest, (uint16_t)input[pos]);
      pos++;
      end = (char*)begin + 1;
    }
    if (!ok) break;
    if (conv != 's' && conv != 'c') pos += (size_t)(end - begin);
    if (!suppress) assigned++;
  }
  c.gpr[RAX] = assigned ? assigned : (uint64_t)-1;
}

// ---- CRT runtime ----
// Lifted guest functions are NOT in the find_guest_fn registry (that
// holds synthetic bridges only); they resolve through dispatch() by
// VA via the adapter bridge. The old initterm/run_atexit looked only
// in the registry, so every .CRT$XC* global constructor was silently
// skipped -- device dispatch 5485: thunk mov rax,[0x147de7010];
// jmp [rax+8] on a BSS global object whose vtable ctor never ran.
extern "C" __attribute__((weak)) uint64_t recomp_call_guest_proc(
    uint64_t va, uint64_t rcx, uint64_t rdx, uint64_t r8, uint64_t r9);
bool call_guest_initializer(GuestCtx& c, uint64_t fn_at, uint64_t& result) {
  GuestFn fn = find_guest_fn(fn_at);
  if (!fn && c.image_base && fn_at >= c.image_base)
    fn = find_guest_fn(fn_at - c.image_base);
  if (fn) {
    // Direct host call: preserve callee-saved + rsp like a guest ret.
    static const int kSaved[] = {3, 5, 6, 7, 12, 13, 14, 15};
    uint64_t saved[8], rsp = c.gpr[RSP];
    for (int i = 0; i < 8; i++) saved[i] = c.gpr[kSaved[i]];
    fn(c);
    result = c.gpr[RAX];
    for (int i = 0; i < 8; i++) c.gpr[kSaved[i]] = saved[i];
    c.gpr[RSP] = rsp;
    return true;
  }
  if (recomp_call_guest_proc && c.image_base &&
      fn_at >= c.image_base + 0x1000 &&
      fn_at < c.image_base + 0x4600000ull) {
    result = recomp_call_guest_proc(fn_at, 0, 0, 0, 0);
    return true;
  }
  return false;
}
std::mutex g_atexit_m;
std::vector<uint64_t> g_atexit_fns;
void run_atexit_list(GuestCtx& c, std::vector<uint64_t> fns,
                     const char* what) {
  { char d[64]; std::snprintf(d, sizeof d, "count=%zu", fns.size());
    shutdown_trace(what, d, 0); }
  for (auto it = fns.rbegin(); it != fns.rend(); ++it) {
    uint64_t result = 0;
    if (!call_guest_initializer(c, *it, result))
      std::fprintf(stderr,
                   "checkpoint %s unresolved fn=0x%llx (not run)\n",
                   what, (unsigned long long)*it);
  }
}
void run_atexit(GuestCtx& c) {
  std::vector<uint64_t> fns;
  {
    std::lock_guard<std::mutex> g(g_atexit_m);
    fns.swap(g_atexit_fns);
  }
  run_atexit_list(c, fns, "atexit");
}
// thread_local dtors run at guest-thread exit, not process exit;
// registration happens on that thread, so the list is host-TLS.
thread_local std::vector<uint64_t> g_tls_atexit_fns;
void s_crt_atexit(GuestCtx& c) {
  if (!c.gpr[RCX]) { c.gpr[RAX] = (uint64_t)-1; return; }
  std::lock_guard<std::mutex> g(g_atexit_m);
  g_atexit_fns.push_back(c.gpr[RCX]);
  c.gpr[RAX] = 0;
}
void s_register_onexit_function(GuestCtx& c) {  // (table, fn)
  if (!c.gpr[RCX] || !c.gpr[RDX]) { c.gpr[RAX] = (uint64_t)-1; return; }
  std::lock_guard<std::mutex> g(g_atexit_m);
  g_atexit_fns.push_back(c.gpr[RDX]);
  c.gpr[RAX] = 0;
}
void s_register_thread_local_atexit(GuestCtx& c) {
  if (!c.gpr[RCX]) { c.gpr[RAX] = (uint64_t)-1; return; }
  g_tls_atexit_fns.push_back(c.gpr[RCX]);
  c.gpr[RAX] = 0;
}
void s_exit(GuestCtx& c) {
  shutdown_trace("exit", "", (int64_t)c.gpr[RCX]);
  run_atexit(c);
  throw GuestExit{(int)c.gpr[RCX]};
}
void s__exit(GuestCtx& c) { shutdown_trace("_exit","",(int64_t)c.gpr[RCX]); throw GuestExit{(int)c.gpr[RCX]}; }
void s_abort(GuestCtx& c) { shutdown_trace("abort","",3); throw GuestExit{3}; }
void s_terminate(GuestCtx& c) { shutdown_trace("terminate","",3); throw GuestExit{3}; }
void s_cexit(GuestCtx& c) { shutdown_trace("_cexit","",0); run_atexit(c); c.gpr[RAX] = 0; }
void s_c_exit(GuestCtx& c) { c.gpr[RAX] = 0; }
void s_invalid_parameter(GuestCtx& c) { shutdown_trace("invalid_parameter","",3); throw GuestExit{3}; }
void s_raise(GuestCtx& c) {  // signal: SIGABRT(22)/SIGTERM(15) terminate
  int sig = (int)c.gpr[RCX];
  if (sig == 22 || sig == 15 || sig == 11) throw GuestExit{3};
  c.gpr[RAX] = 0;
}
void s_strerror(GuestCtx& c) {
  static std::mutex m;
  static std::unordered_map<const uint8_t*, uint64_t> slots;
  std::lock_guard<std::mutex> g(m);
  auto it = slots.find(c.mem);
  if (it == slots.end()) it = slots.emplace(c.mem, alloc_guest(c, 256)).first;
  const char* msg = std::strerror((int)c.gpr[RCX]);
  if (it->second) write_narrow(c, it->second, msg ? msg : "Unknown error");
  c.gpr[RAX] = it->second;
}
void initterm_impl(GuestCtx& c, bool with_result) {
  // (_PVFV* first, _PVFV* last); null entries skipped, -1 terminators
  // too. Every other entry MUST run: an unresolved initializer is
  // logged by VA and counted, never silently skipped (5485 root).
  uint64_t first = c.gpr[RCX], last = c.gpr[RDX];
  int result = 0;
  unsigned long called = 0, unresolved = 0, nulls = 0;
  if (!first || last < first || ((last - first) & 7)) {
    std::fprintf(stderr,
                 "checkpoint initterm bad_range first=0x%llx last=0x%llx\n",
                 (unsigned long long)first, (unsigned long long)last);
    c.gpr[RAX] = (uint64_t)-1;
    return;
  }
  for (uint64_t at = first; at < last; at += 8) {
    uint64_t fn_at = 0;
    if (!guest_read(c, at, fn_at)) {
      std::fprintf(stderr,
                   "checkpoint initterm unreadable at=0x%llx\n",
                   (unsigned long long)at);
      unresolved++;
      break;
    }
    if (!fn_at || fn_at == ~0ull) { nulls++; continue; }
    uint64_t r = 0;
    if (!call_guest_initializer(c, fn_at, r)) {
      unresolved++;
      if (unresolved <= 32)
        std::fprintf(stderr,
                     "checkpoint initterm unresolved fn=0x%llx "
                     "table=0x%llx index=%llu (ctor NOT run)\n",
                     (unsigned long long)fn_at,
                     (unsigned long long)first,
                     (unsigned long long)((at - first) / 8));
      continue;
    }
    called++;
    if (with_result && (int32_t)r != 0) {
      result = (int32_t)r;
      break;
    }
  }
  std::fprintf(stderr,
               "checkpoint initterm%s first=0x%llx last=0x%llx "
               "called=%lu unresolved=%lu null=%lu result=%d\n",
               with_result ? "_e" : "", (unsigned long long)first,
               (unsigned long long)last, called, unresolved, nulls,
               result);
  std::fflush(stderr);
  c.gpr[RAX] = (uint64_t)(int64_t)result;
}
void s_initterm(GuestCtx& c) { initterm_impl(c, false); }
void s_initterm_e(GuestCtx& c) { initterm_impl(c, true); }
void s_configure_narrow_argv(GuestCtx& c) { c.gpr[RAX] = 0; }
void s_initialize_narrow_environment(GuestCtx& c) { c.gpr[RAX] = 0; }
void s_get_narrow_command_line(GuestCtx& c) {
  static std::mutex m;
  static std::unordered_map<const uint8_t*, uint64_t> slots;
  std::lock_guard<std::mutex> g(m);
  auto it = slots.find(c.mem);
  if (it == slots.end()) {
    uint64_t at = alloc_guest(c, 512);
    if (at) write_narrow(c, at, "\"C:\\Games\\DevilMayCry5\\DevilMayCry5.exe\"");
    it = slots.emplace(c.mem, at).first;
  }
  c.gpr[RAX] = it->second;
}
void s_initialize_onexit_table(GuestCtx& c) {
  if (!c.gpr[RCX] || !guest_range(c, c.gpr[RCX], 24)) {
    c.gpr[RAX] = (uint64_t)-1;
    return;
  }
  std::memset(guest_ptr(c, c.gpr[RCX]), 0, 24);
  c.gpr[RAX] = 0;
}
void s_seh_filter_exe(GuestCtx& c) { c.gpr[RAX] = 1; }  // EXECUTE_HANDLER
static int g_app_type = 0;
void s_set_app_type(GuestCtx& c) { g_app_type = (int)c.gpr[RCX]; c.gpr[RAX] = 0; }

// ---- CONCRT concurrent_queue base ----
struct ConcQueue {
  uint64_t elem_size = 8; uint64_t pushes = 0, pops = 0;
  std::deque<std::vector<uint8_t>> items;
  std::mutex m;
};
std::mutex g_conc_m;
std::unordered_map<uint64_t, std::shared_ptr<ConcQueue>> g_conc;
std::shared_ptr<ConcQueue> conc_at(uint64_t self, bool create = true) {
  std::lock_guard<std::mutex> g(g_conc_m);
  auto it = g_conc.find(self);
  if (it != g_conc.end()) return it->second;
  if (!create) return nullptr;
  auto q = std::make_shared<ConcQueue>();
  g_conc[self] = q;
  return q;
}
void s_conc_ctor(GuestCtx& c) {  // (this, elementSize)
  auto q = conc_at(c.gpr[RCX]);
  std::lock_guard<std::mutex> g(q->m);
  q->elem_size = c.gpr[RDX] ? c.gpr[RDX] : 8;
  q->items.clear();
  c.gpr[RAX] = c.gpr[RCX];
}
void s_conc_dtor(GuestCtx& c) {
  std::lock_guard<std::mutex> g(g_conc_m);
  g_conc.erase(c.gpr[RCX]);
  c.gpr[RAX] = c.gpr[RCX];
}
void s_conc_push(GuestCtx& c) {  // (this, const void* item)
  auto q = conc_at(c.gpr[RCX]);
  std::lock_guard<std::mutex> g(q->m);
  std::vector<uint8_t> item((size_t)q->elem_size, 0);
  if (guest_range(c, c.gpr[RDX], item.size()))
    std::memcpy(item.data(), c.mem + c.gpr[RDX], item.size());
  q->items.push_back(std::move(item));
  // Discriminator: job queue depth/push/pop identity was invisible
  // in the waiter26 stall (scheduler stopped posting vs queue lost).
  if (++q->pushes <= 64 || q->pushes % 1000 == 0)
    std::fprintf(stderr,
        "checkpoint conc_queue push this=0x%llx elem=%llu depth=%zu "
        "pushes=%llu tid=%u\n",
        (unsigned long long)c.gpr[RCX],
        (unsigned long long)q->elem_size, q->items.size(),
        (unsigned long long)q->pushes, guest_current_tid());
  c.gpr[RAX] = 0;
}
void s_conc_pop(GuestCtx& c) {  // (this, void* out) -> bool
  auto q = conc_at(c.gpr[RCX]);
  std::lock_guard<std::mutex> g(q->m);
  if (q->items.empty()) {
    static std::atomic<int> empty_logs{0};
    if (empty_logs.fetch_add(1) < 64)
      std::fprintf(stderr,
          "checkpoint conc_queue pop_empty this=0x%llx pushes=%llu "
          "pops=%llu tid=%u\n",
          (unsigned long long)c.gpr[RCX],
          (unsigned long long)q->pushes,
          (unsigned long long)q->pops, guest_current_tid());
    c.gpr[RAX] = 0; return; }
  auto item = q->items.front();
  q->items.pop_front();
  if (guest_range(c, c.gpr[RDX], item.size()))
    std::memcpy(c.mem + c.gpr[RDX], item.data(), item.size());
  if (++q->pops <= 64 || q->pops % 1000 == 0)
    std::fprintf(stderr,
        "checkpoint conc_queue pop this=0x%llx depth=%zu pops=%llu "
        "tid=%u\n",
        (unsigned long long)c.gpr[RCX], q->items.size(),
        (unsigned long long)q->pops, guest_current_tid());
  c.gpr[RAX] = 1;
}
void s_conc_empty(GuestCtx& c) {
  auto q = conc_at(c.gpr[RCX]);
  std::lock_guard<std::mutex> g(q->m);
  c.gpr[RAX] = q->items.empty() ? 1 : 0;
}
void s_conc_finish_clear(GuestCtx& c) {
  auto q = conc_at(c.gpr[RCX]);
  std::lock_guard<std::mutex> g(q->m);
  std::fprintf(stderr,
      "checkpoint conc_queue finish_clear this=0x%llx depth=%zu "
      "pushes=%llu pops=%llu tid=%u\n",
      (unsigned long long)c.gpr[RCX], q->items.size(),
      (unsigned long long)q->pushes, (unsigned long long)q->pops,
      guest_current_tid());
  q->items.clear();
  c.gpr[RAX] = 0;
}
void s_conc_throw(GuestCtx& c) { throw GuestExit{3}; }

// ---- OLE / SHELL / misc small DLLs ----
// Real COM init is per-thread: first CoInitializeEx on a thread is
// S_OK, repeats on the same thread S_FALSE. The old process-global
// count handed S_FALSE to every thread after the first (Wwise audio
// thread included) -- still a success HRESULT, but not Win32.
thread_local int g_co_init_count = 0;
thread_local uint32_t g_co_model = 0;  // 0=none 2=apartment 1=multi
void co_initialize_impl(GuestCtx& c, uint32_t coinit, const char* api) {
  // COINIT_APARTMENTTHREADED=2, MULTITHREADED=0, DISABLE_OLE1DDE=4,
  // SPEED_OVER_MEMORY=8. Real failures: bad flags E_INVALIDARG,
  // re-init with the other model RPC_E_CHANGED_MODE (count NOT
  // bumped). The old shim succeeded everything, so a Wwise audio
  // thread that changed model looked fine here and would abort
  // sink init on the HRESULT it actually checks.
  uint32_t model = (coinit & 2) ? 2 : 1;
  uint64_t hr;
  if (coinit & ~0xEu) hr = 0x80070057ull;             // E_INVALIDARG
  else if (g_co_init_count > 0 && g_co_model != model)
    hr = 0x80010106ull;                               // RPC_E_CHANGED_MODE
  else {
    hr = g_co_init_count == 0 ? 0 : 1;                // S_OK / S_FALSE
    g_co_model = model;
    g_co_init_count++;
  }
  char detail[96];
  std::snprintf(detail, sizeof detail, "%s coinit=0x%x model=%s count=%d",
                api, coinit, model == 2 ? "apartment" : "multi",
                g_co_init_count);
  audio_attempt(api, detail, hr);
  wwise_gate("co_initialize", detail, hr);
  std::fprintf(stderr, "checkpoint %s coinit=0x%x hr=0x%llx\n", api,
               coinit, (unsigned long long)hr);
  c.gpr[RAX] = hr;
}
void s_co_initialize_ex(GuestCtx& c) {  // (reserved, coinit)
  co_initialize_impl(c, (uint32_t)c.gpr[RDX], "CoInitializeEx");
}
void s_co_initialize(GuestCtx& c) {  // (reserved=NULL) apartment model
  if (c.gpr[RCX]) {  // pvReserved must be NULL
    wwise_gate("co_initialize", "CoInitialize reserved!=NULL", 0x80070057ull);
    c.gpr[RAX] = 0x80070057ull; return;
  }
  co_initialize_impl(c, 2, "CoInitialize");
}
void s_co_uninitialize(GuestCtx& c) {
  if (g_co_init_count > 0 && --g_co_init_count == 0) g_co_model = 0;
  audio_attempt("CoUninitialize", "", (uint64_t)g_co_init_count);
  wwise_gate("co_initialize", "CoUninitialize", (uint64_t)g_co_init_count);
  c.gpr[RAX] = 0;
}
void s_co_create_guid(GuestCtx& c) {
  if (!guest_range(c, c.gpr[RCX], 16)) { c.gpr[RAX] = 0x80070057u; return; }
  static std::atomic<uint64_t> counter{0};
  uint64_t n = ++counter;
  uint64_t seed = (uint64_t)std::time(nullptr) * 2654435761ull ^ n * 40503ull;
  uint8_t guid[16];
  for (int i = 0; i < 16; i++) {
    seed = seed * 6364136223846793005ull + 1442695040888963407ull;
    guid[i] = (uint8_t)(seed >> 56);
  }
  guid[7] = (guid[7] & 0x0F) | 0x40;  // version 4
  guid[8] = (guid[8] & 0x3F) | 0x80;  // variant
  for (int i = 0; i < 16; i++) guest_write(c, c.gpr[RCX] + i, guid[i]);
  c.gpr[RAX] = 0;
}
const char* folder_path_for(uint32_t csidl) {
  switch (csidl & 0xFF) {
    case 0x1A: return "C:\\Users\\Player\\AppData\\Roaming";
    case 0x1C: return "C:\\Users\\Player\\AppData\\Local";
    case 0x23: return "C:\\ProgramData";
    case 0x26: return "C:\\Program Files";
    default: return "C:\\Users\\Player\\Documents";
  }
}
void s_sh_get_folder_path_w(GuestCtx& c) {  // (hwnd, csidl, token, flags, path)
  // Path buffer is the 5th (stack) arg. Reading c.gpr[9] (flags, usually
  // 0) wrote the string nowhere and returned S_OK with the guest buffer
  // untouched/empty -- an empty path input to the normalize routine that
  // underflows its length math (dispatch 5361, rip 0x142533534).
  uint64_t buf = stack_arg(c, 0);
  if (!buf) { c.gpr[RAX] = 0x80070057u; return; }
  write_wide(c, buf, utf8_to_wide(folder_path_for((uint32_t)c.gpr[RDX])));
  c.gpr[RAX] = 0;
}
void s_sh_get_folder_path_a(GuestCtx& c) {
  uint64_t buf = stack_arg(c, 0);
  if (!buf) { c.gpr[RAX] = 0x80070057u; return; }
  const char* path = folder_path_for((uint32_t)c.gpr[RDX]);
  for (size_t i = 0;; i++) { guest_write(c, buf + i, (uint8_t)path[i]); if (!path[i]) break; }
  c.gpr[RAX] = 0;
}
void s_command_line_to_argv_w(GuestCtx& c) {  // (cmdline, argcOut)
  // Windows rules: backslashes literal unless before a quote (2n -> n
  // literal + quote toggles, 2n+1 -> n literal + literal quote).
  std::string cmd = wide_to_utf8(read_wide(c, c.gpr[RCX]));
  std::vector<std::string> argv;
  for (size_t i = 0; i < cmd.size();) {
    while (i < cmd.size() && (cmd[i] == ' ' || cmd[i] == '\t')) i++;
    if (i >= cmd.size()) break;
    std::string arg;
    bool quoted = false;
    while (i < cmd.size() && (quoted || (cmd[i] != ' ' && cmd[i] != '\t'))) {
      if (cmd[i] == '\\') {
        size_t n = 0;
        while (i < cmd.size() && cmd[i] == '\\') { n++; i++; }
        if (i < cmd.size() && cmd[i] == '"') {
          arg.append(n / 2, '\\');
          if (n % 2) arg.push_back('"');
          else quoted = !quoted;
          i++;
        } else arg.append(n, '\\');
      } else if (cmd[i] == '"') { quoted = !quoted; i++; }
      else arg.push_back(cmd[i++]);
    }
    argv.push_back(arg);
  }
  if (argv.empty()) argv.push_back("C:\\Games\\DevilMayCry5\\DevilMayCry5.exe");
  // Single allocation, strings inline after table: guest argv scan can
  // never see a null entry (dispatch 994 deref-null), LocalFree-safe.
  size_t bytes = (argv.size() + 1) * 8;
  for (auto& a : argv) bytes += (utf8_to_wide(a).size() + 1) * 2;
  uint64_t table = alloc_guest(c, bytes);
  if (!table) { set_last_error(8); c.gpr[RAX] = 0; return; }
  uint64_t at = table + (argv.size() + 1) * 8;
  for (size_t i = 0; i < argv.size(); i++) {
    std::u16string w = utf8_to_wide(argv[i]);
    write_wide(c, at, w);
    guest_write(c, table + i * 8, at);
    at += (w.size() + 1) * 2;
  }
  guest_write(c, table + argv.size() * 8, (uint64_t)0);
  // argc out-param is int*: write exactly 4 bytes (adjacent locals
  // are the caller's). Device #994: argc=1 logged yet the guest
  // option scan ran over 103 stack slots with a null first entry,
  // so log the table/out addresses and the out slot readback --
  // one run settles whether the caller used this table/argc at all
  // or built its scan range from a clobbered register/local.
  uint64_t out_before = 0;
  if (c.gpr[RDX]) guest_read(c, c.gpr[RDX], out_before);
  if (c.gpr[RDX]) guest_write(c, c.gpr[RDX], (int32_t)argv.size());
  uint64_t out_after = 0;
  if (c.gpr[RDX]) guest_read(c, c.gpr[RDX], out_after);
  std::fprintf(stderr,
               "checkpoint argv argc=%zu argv0=%s table=0x%llx "
               "argc_out=0x%llx out_before=0x%llx out_after=0x%llx\n",
               argv.size(), argv[0].c_str(),
               (unsigned long long)table,
               (unsigned long long)c.gpr[RDX],
               (unsigned long long)out_before,
               (unsigned long long)out_after);
  c.gpr[RAX] = table;
}
void s_drag_accept_files(GuestCtx& c) { c.gpr[RAX] = 0; }
void s_time_begin_period(GuestCtx& c) {  // (periodMs) TIMERR_*
  uint32_t ms = (uint32_t)c.gpr[RCX];
  c.gpr[RAX] = (ms >= 1 && ms <= 1000000) ? 0 : 97;  // TIMERR_NOCANDO
  char d[64]; std::snprintf(d, sizeof d, "timeBeginPeriod ms=%u", ms);
  wwise_gate("time_period", d, c.gpr[RAX]);
}
void s_time_end_period(GuestCtx& c) {
  uint32_t ms = (uint32_t)c.gpr[RCX];
  c.gpr[RAX] = (ms >= 1 && ms <= 1000000) ? 0 : 97;
  char d[64]; std::snprintf(d, sizeof d, "timeEndPeriod ms=%u", ms);
  wwise_gate("time_period", d, c.gpr[RAX]);
}
void s_time_get_dev_caps(GuestCtx& c) {  // (TIMECAPS*, size)
  if (!guest_range(c, c.gpr[RCX], 8) || c.gpr[RDX] < 8) {
    c.gpr[RAX] = 97; return;
  }
  guest_write(c, c.gpr[RCX], (uint32_t)1);       // wPeriodMin
  guest_write(c, c.gpr[RCX] + 4, (uint32_t)1000000);  // wPeriodMax
  wwise_gate("time_period", "timeGetDevCaps min=1", 0);
  c.gpr[RAX] = 0;
}
void s_time_get_time(GuestCtx& c) {
  using namespace std::chrono;
  c.gpr[RAX] = (uint32_t)duration_cast<milliseconds>(
      steady_clock::now().time_since_epoch()).count();
}
void s_wave_out_get_num_devs(GuestCtx& c) {
  // One render device, consistent with the WASAPI endpoint: a
  // waveOut fallback probe must not conclude "no audio device".
  wwise_gate("wasapi", "waveOutGetNumDevs=1", 1);
  c.gpr[RAX] = 1;
}
template <bool W> void s_wave_out_get_dev_caps(GuestCtx& c) {
  // (deviceId, WAVEOUTCAPS*, size): wMid/wPid/vDriverVersion/
  // szPname[32]/dwFormats/wChannels/wReserved1/dwSupport
  uint64_t at = c.gpr[RDX];
  uint32_t size = (uint32_t)c.gpr[8];
  uint32_t name_bytes = W ? 64 : 32;
  if ((uint32_t)c.gpr[RCX] != 0 && (uint32_t)c.gpr[RCX] != 0xFFFFFFFFu) {
    c.gpr[RAX] = 2; return;  // MMSYSERR_BADDEVICEID
  }
  if (!guest_range(c, at, size) || size < 8 + name_bytes + 12) {
    c.gpr[RAX] = 11; return;  // MMSYSERR_INVALPARAM
  }
  std::memset(guest_ptr(c, at), 0, size);
  guest_write(c, at, (uint16_t)1);           // wMid Microsoft
  guest_write(c, at + 2, (uint16_t)1);       // wPid
  guest_write(c, at + 4, (uint32_t)0x0100);  // vDriverVersion 1.0
  const char* name = "Speakers (dmc5rt)";
  for (size_t i = 0; name[i]; i++) {
    if (W) guest_write(c, at + 8 + i * 2, (uint16_t)name[i]);
    else guest_write(c, at + 8 + i, (uint8_t)name[i]);
  }
  uint64_t tail = at + 8 + name_bytes;
  guest_write(c, tail, (uint32_t)0x000FFFFF);  // dwFormats incl 48/96kHz S16
  guest_write(c, tail + 4, (uint16_t)2);       // wChannels
  guest_write(c, tail + 8, (uint32_t)0x2C);    // dwSupport vol|LR|pitch|rate
  wwise_gate("wasapi", W ? "waveOutGetDevCapsW" : "waveOutGetDevCapsA", 0);
  c.gpr[RAX] = 0;  // MMSYSERR_NOERROR
}
void s_wave_out_open(GuestCtx& c) {
  // (phwo, deviceId, format, callback, instance, flags) stack0..2
  if (c.gpr[RCX]) guest_write(c, c.gpr[RCX], (uint64_t)0x574F0001ull);
  wwise_gate("wasapi", "waveOutOpen", 0);
  c.gpr[RAX] = 0;
}
void s_wave_out_get_volume(GuestCtx& c) {
  if (c.gpr[RDX]) guest_write(c, c.gpr[RDX], (uint32_t)0xFFFFFFFFu);
  c.gpr[RAX] = 0;
}
void s_wave_out_set_volume(GuestCtx& c) { c.gpr[RAX] = 0; }
void s_mixer_get_num_devs(GuestCtx& c) { c.gpr[RAX] = 1; }
void s_get_stock_object(GuestCtx& c) {
  c.gpr[RAX] = 0x4000 + (c.gpr[RCX] & 0xFF);  // pseudo GDI handle
}
void s_imm_associate_context(GuestCtx& c) { c.gpr[RAX] = 0; }
void s_imm_get_default_ime_wnd(GuestCtx& c) { c.gpr[RAX] = 0; }
void s_xinput_not_connected(GuestCtx& c) {
  c.gpr[RAX] = 1167;  // ERROR_DEVICE_NOT_CONNECTED (no pad bound yet)
}
// Says which XInput entry points the game really calls, and how often.
void trace_xinput(const char* what, uint32_t index) {
  static std::atomic<uint64_t> n{0};
  const uint64_t k = ++n;
  if (k <= 12 || k % 2000 == 0)
    std::fprintf(stderr, "checkpoint input_xinput %s index=%u n=%llu\n", what,
                 index, (unsigned long long)k);
}
// One virtual controller at index 0, fed by the on-screen buttons.
void s_xinput_get_state(GuestCtx& c) {
  trace_xinput("GetState", (uint32_t)c.gpr[RCX]);
  if ((uint32_t)c.gpr[RCX] != 0 || !c.gpr[RDX]) { s_xinput_not_connected(c); return; }
  const XInputGamepad pad = xinput_from_pad(app_pad_state());
  static std::mutex m;
  static XInputGamepad last{};
  static uint32_t packet = 0;
  XInputState out{};
  {
    std::lock_guard<std::mutex> lock(m);
    if (std::memcmp(&pad, &last, sizeof pad) != 0) {
      last = pad;
      if (++packet <= 40)
        std::fprintf(stderr, "checkpoint input_pad buttons=0x%x lt=%u rt=%u\n",
                     pad.buttons, pad.lt, pad.rt);
    }
    out.packet = packet;
  }
  out.pad = pad;
  c.gpr[RAX] = guest_write(c, c.gpr[RDX], out) ? 0u : 87u;
}
void s_xinput_set_state(GuestCtx& c) {
  trace_xinput("SetState", (uint32_t)c.gpr[RCX]);
  if ((uint32_t)c.gpr[RCX] != 0) { s_xinput_not_connected(c); return; }
  c.gpr[RAX] = 0;  // vibration accepted, not played
}
void s_xinput_get_capabilities(GuestCtx& c) {
  trace_xinput("GetCapabilities", (uint32_t)c.gpr[RCX]);
  if ((uint32_t)c.gpr[RCX] != 0 || !c.gpr[8]) { s_xinput_not_connected(c); return; }
  struct { uint8_t type, subtype; uint16_t flags; XInputGamepad pad;
           uint16_t left_motor, right_motor; } caps{};
  caps.type = 1;     // XINPUT_DEVTYPE_GAMEPAD
  caps.subtype = 1;  // XINPUT_DEVSUBTYPE_GAMEPAD
  caps.pad = {0xF3FF, 255, 255, -64, -64, -64, -64};
  static_assert(sizeof caps == 20, "XINPUT_CAPABILITIES is 20 bytes");
  c.gpr[RAX] = guest_write(c, c.gpr[8], caps) ? 0u : 87u;
}
void s_xinput_keystroke(GuestCtx& c) {
  trace_xinput("GetKeystroke", (uint32_t)c.gpr[RCX]);
  c.gpr[RAX] = (uint32_t)c.gpr[RCX] == 0 || (uint32_t)c.gpr[RCX] == 255
                   ? 4306u /* ERROR_EMPTY */ : 1167u;
}
void s_xinput_enable(GuestCtx& c) {
  trace_xinput("Enable", (uint32_t)c.gpr[RCX]);
  c.gpr[RAX] = 0;
}
// Dynamic-probe exports: real documented failure, out-params nulled.
// D3DCompile: no HLSL compiler in the runtime yet (game ships DXBC;
// a compile request fails E_NOTIMPL instead of fake success).
// nvapi_QueryInterface: NULL = function unavailable, caller falls
// back to the non-NVAPI path (Adreno has no NVAPI on real Windows).
void s_d3d_compile_notimpl(GuestCtx& c) {
  // (src, len, name, defines, include, entry, target, f1, f2, ppCode, ppErr)
  uint64_t pp_code = stack_arg(c, 5), pp_err = stack_arg(c, 6);
  if (pp_code) guest_write(c, pp_code, (uint64_t)0);
  if (pp_err) guest_write(c, pp_err, (uint64_t)0);
  wwise_gate("load_library", "D3DCompile E_NOTIMPL", 0x80004001ull);
  c.gpr[RAX] = 0x80004001ull;  // E_NOTIMPL
}
void s_nvapi_query_interface(GuestCtx& c) { c.gpr[RAX] = 0; }
void s_e_notimpl_rdx_out(GuestCtx& c) {
  if (c.gpr[RDX]) guest_write(c, c.gpr[RDX], (uint64_t)0);
  c.gpr[RAX] = 0x80004001ull;
}
void s_sym_initialize_w(GuestCtx& c) { c.gpr[RAX] = 1; }
void s_sym_cleanup(GuestCtx& c) { c.gpr[RAX] = 1; }
void s_image_directory_entry_to_data(GuestCtx& c) {
  // (base, mappedAsImage, directoryEntry, sizeOut): parse guest PE headers
  uint64_t base = c.gpr[RCX] ? c.gpr[RCX]
                             : (c.image_base ? c.image_base : 0);
  uint32_t entry = (uint32_t)c.gpr[8];
  uint32_t pe_off = 0;
  if (!guest_read(c, base + 0x3C, pe_off) || entry >= 16) {
    set_last_error(kErrInvalidParameter); c.gpr[RAX] = 0; return;
  }
  uint32_t magic = 0;
  guest_read(c, base + pe_off, magic);
  if (magic != 0x4550) {  // "PE\0\0"
    set_last_error(kErrInvalidParameter); c.gpr[RAX] = 0; return;
  }
  uint64_t dir = base + pe_off + 24 + 112 + entry * 8;  // PE32+ data dirs
  uint32_t rva = 0, size = 0;
  guest_read(c, dir, rva);
  guest_read(c, dir + 4, size);
  if (c.gpr[9]) guest_write(c, c.gpr[9], size);
  c.gpr[RAX] = rva ? base + rva : 0;
}
void s_get_user_name_w(GuestCtx& c) {  // (buffer, sizeInOut)
  uint32_t size = 0;
  if (c.gpr[RDX]) guest_read(c, c.gpr[RDX], size);
  std::u16string name = utf8_to_wide("Player");
  if (!c.gpr[RCX] || size <= name.size()) {
    if (c.gpr[RDX]) guest_write(c, c.gpr[RDX], (uint32_t)name.size() + 1);
    set_last_error(kErrInsufficientBuffer); c.gpr[RAX] = 0; return;
  }
  write_wide(c, c.gpr[RCX], name);
  if (c.gpr[RDX]) guest_write(c, c.gpr[RDX], (uint32_t)name.size() + 1);
  c.gpr[RAX] = 1;
}
void s_get_user_name_a(GuestCtx& c) {  // (buffer, sizeInOut incl NUL)
  uint32_t size = 0;
  if (c.gpr[RDX]) guest_read(c, c.gpr[RDX], size);
  const char* name = "Player";
  size_t n = std::strlen(name);
  if (!c.gpr[RCX] || size <= n) {
    if (c.gpr[RDX]) guest_write(c, c.gpr[RDX], (uint32_t)n + 1);
    set_last_error(kErrInsufficientBuffer); c.gpr[RAX] = 0; return;
  }
  for (size_t i = 0; i <= n; i++) guest_write(c, c.gpr[RCX] + i, (uint8_t)name[i]);
  if (c.gpr[RDX]) guest_write(c, c.gpr[RDX], (uint32_t)n + 1);
  c.gpr[RAX] = 1;
}
// Registry key identity: MMDevices endpoint discovery is
// enumeration-based (Render\{guid}\Properties). One constant handle
// for every key + no RegEnum* made the endpoint list unreadable, so
// a pre-sink gate could conclude "no audio device" before AK ever
// attempted XAudio2/WASAPI. Handles now carry their normalized path;
// the MMDevices tree below is the one canonical endpoint (same GUID
// as SetupDi detail + MMDevice GetId in shim_batch4).
const char* kRenderGuid = "{a1b2c3d4-1234-4abc-8def-0123456789ab}";
const char* kCaptureGuid = "{a1b2c3d4-1234-4abc-8def-0123456789ac}";
std::string reg_norm(std::string p) {
  for (char& ch : p) { if (ch == '/') ch = '\\'; ch = std::tolower((uint8_t)ch); }
  while (!p.empty() && p.back() == '\\') p.pop_back();
  return p;
}
std::unordered_map<uint64_t, std::string>& reg_keys() {
  static std::unordered_map<uint64_t, std::string> m; return m;
}
std::string reg_path_of(uint64_t h) {
  auto it = reg_keys().find(h);
  return it == reg_keys().end() ? "" : it->second;
}
bool reg_is_mmdevices(const std::string& p) {
  return p.find("mmdevices\\audio") != std::string::npos;
}
// Child key names of a normalized path; empty = leaf/unknown.
std::vector<std::string> reg_children(const std::string& p) {
  std::string base = "software\\microsoft\\windows\\currentversion\\mmdevices\\audio";
  if (p == base) return {"Render", "Capture"};
  if (p == base + "\\render") return {kRenderGuid};
  if (p == base + "\\capture") return {kCaptureGuid};
  if (p == base + "\\render\\" + kRenderGuid ||
      p == base + "\\capture\\" + kCaptureGuid) return {"Properties"};
  return {};
}
bool reg_path_known(const std::string& p) {
  if (!reg_is_mmdevices(p)) return true;  // synthetic success elsewhere
  std::string base = "software\\microsoft\\windows\\currentversion\\mmdevices\\audio";
  return p == base || p == base + "\\render" || p == base + "\\capture" ||
         p == base + "\\render\\" + kRenderGuid ||
         p == base + "\\capture\\" + kCaptureGuid ||
         p == base + "\\render\\" + kRenderGuid + "\\properties" ||
         p == base + "\\capture\\" + kCaptureGuid + "\\properties";
}
uint64_t reg_mint(const std::string& path) {
  static std::atomic<uint64_t> n{0x52454700};
  uint64_t h = ++n;
  reg_keys()[h] = reg_norm(path);
  return h;
}
void reg_open_common(GuestCtx& c, const std::string& sub, const char* api) {
  uint64_t out = stack_arg(c, 0);
  std::string path = reg_norm(sub);
  // Root-relative MMDevices opens (subkey may start at MMDevices).
  if (path.rfind("mmdevices\\", 0) == 0)
    path = "software\\microsoft\\windows\\currentversion\\" + path;
  bool ok = reg_path_known(path);
  if (out) guest_write(c, out, ok ? reg_mint(path) : (uint64_t)0);
  std::fprintf(stderr, "checkpoint path %s subkey=\"%s\" ok=%d\n", api,
               sub.c_str(), ok ? 1 : 0);
  audio_attempt(api, sub.c_str(), ok ? 0 : 2);
  wwise_gate("registry", (std::string(api) + " " + sub).c_str(), ok ? 0 : 2);
  c.gpr[RAX] = ok ? 0 : 2;  // ERROR_FILE_NOT_FOUND for unknown endpoint
}
void s_reg_open_key_ex_w(GuestCtx& c) {
  reg_open_common(c, wide_to_utf8(read_wide(c, c.gpr[RDX], 256)),
                  "RegOpenKeyExW");
}
void s_reg_open_key_ex_a(GuestCtx& c) {
  reg_open_common(c, read_narrow(c, c.gpr[RDX], 256), "RegOpenKeyExA");
}
template <bool W> void s_reg_enum_key_ex(GuestCtx& c) {
  // (key, index, nameBuf, nameLenChars*, reserved, class, classLen, ft)
  auto kids = reg_children(reg_path_of(c.gpr[RCX]));
  uint32_t idx = (uint32_t)c.gpr[RDX];
  if (idx >= kids.size()) { c.gpr[RAX] = 259; return; }  // NO_MORE_ITEMS
  uint32_t cap = 0;
  if (c.gpr[9]) guest_read(c, c.gpr[9], cap);
  uint32_t need = (uint32_t)kids[idx].size();
  if (!c.gpr[8] || cap <= need) {
    if (c.gpr[9]) guest_write(c, c.gpr[9], need + 1);
    c.gpr[RAX] = 234; return;  // ERROR_MORE_DATA
  }
  if (W) write_wide(c, c.gpr[8], utf8_to_wide(kids[idx]));
  else for (size_t i = 0;; i++) { guest_write(c, c.gpr[8] + i, (uint8_t)kids[idx][i]); if (!kids[idx][i]) break; }
  if (c.gpr[9]) guest_write(c, c.gpr[9], need);
  c.gpr[RAX] = 0;
}
struct RegEnumVal { const char* name; };
std::vector<std::string> reg_value_names(const std::string& p) {
  if (p.find("\\properties") != std::string::npos)
    return {"{a45c254e-df1c-4efd-8020-67d146a850e0},14",
            "{b3f8fa53-0004-438e-9003-51a46e139bfc},2"};
  if (reg_is_mmdevices(p) &&
      (p.find(kRenderGuid) != std::string::npos ||
       p.find(kCaptureGuid) != std::string::npos))
    return {"devicestate"};
  return {};
}
template <bool W> void s_reg_enum_value(GuestCtx& c) {
  // (key, index, nameBuf, nameLen*, reserved, type*, data stack0, size stack1)
  auto names = reg_value_names(reg_path_of(c.gpr[RCX]));
  uint32_t idx = (uint32_t)c.gpr[RDX];
  if (idx >= names.size()) { c.gpr[RAX] = 259; return; }
  uint32_t cap = 0;
  if (c.gpr[9]) guest_read(c, c.gpr[9], cap);
  uint32_t need = (uint32_t)names[idx].size();
  if (!c.gpr[8] || cap <= need) {
    if (c.gpr[9]) guest_write(c, c.gpr[9], need + 1);
    c.gpr[RAX] = 234; return;
  }
  if (W) write_wide(c, c.gpr[8], utf8_to_wide(names[idx]));
  else for (size_t i = 0;; i++) { guest_write(c, c.gpr[8] + i, (uint8_t)names[idx][i]); if (!names[idx][i]) break; }
  if (c.gpr[9]) guest_write(c, c.gpr[9], need);
  // Type/data outs (stack0=type* is arg6? RegEnumValue: reserved r9
  // is arg5? ABI: rcx key, rdx idx, r8 name, r9 len, stack0 reserved,
  // stack1 type, stack2 data, stack3 size)
  uint64_t type_ptr = stack_arg(c, 1), data = stack_arg(c, 2),
           size_ptr = stack_arg(c, 3);
  if (type_ptr || data) {
    // Reuse query typing by name.
    extern void reg_query_common_fwd(GuestCtx&, const std::string&, bool,
                                     uint64_t, uint64_t, uint64_t);
    reg_query_common_fwd(c, names[idx], W, type_ptr, data, size_ptr);
    if (c.gpr[RAX] != 0) return;
  }
  c.gpr[RAX] = 0;
}
template <bool W> void s_reg_query_info_key(GuestCtx& c) {
  // (key, class, classLen, reserved, subKeys*, maxSubLen*, maxClassLen*,
  //  values* stack0, maxValName* stack1, maxValLen* stack2, sec* stack3, ft stack4)
  std::string p = reg_path_of(c.gpr[RCX]);
  auto kids = reg_children(p);
  auto vals = reg_value_names(p);
  if (stack_arg(c, 4)) {}  // last-write time: leave
  // stack args shift: subKeys is arg5 = stack0 in Win64? rcx,rdx,r8,r9
  // then stack0=subKeys. Map accordingly.
  auto put = [&](int i, uint32_t v) {
    uint64_t at = stack_arg(c, i);
    if (at) guest_write(c, at, v);
  };
  put(0, (uint32_t)kids.size()); put(1, 64); put(2, 0);
  put(3, (uint32_t)vals.size()); put(4, 64); put(5, 256); put(6, 0);
  c.gpr[RAX] = 0;
}
// Typed registry values. Device dispatch 5368: CurrentVersion key queried
// ReleaseID (cap 64), CurrentBuild (cap 64), UBR (cap 4 = DWORD). The old
// shim returned one 114-byte driver-store REG_SZ for every name, so all
// three got ERROR_MORE_DATA, buffers stayed empty, and the caller's path
// normalize underflowed. Values must match real types/sizes: version
// strings short REG_SZ, UBR/major/minor REG_DWORD, paths REG_SZ.
struct RegVal { uint32_t type; const char* sz; uint32_t dw; };
RegVal reg_value_for(const std::string& raw_name) {
  std::string name = raw_name;
  for (char& ch : name) ch = std::tolower((uint8_t)ch);
  auto has = [&](const char* s) { return name.find(s) != std::string::npos; };
  // GUID-named MMDevices property values (Properties subkey).
  if (has("{a45c254e-df1c-4efd-8020-67d146a850e0},14"))
    return {1, "Speakers (dmc5rt)", 0};  // PKEY_Device_FriendlyName
  if (has("{b3f8fa53-0004-438e-9003-51a46e139bfc},2"))
    return {4, nullptr, 1};  // PKEY_AudioEndpoint_FormFactor=Speakers
  if (has("disable") || has("deny")) return {4, nullptr, 0};
  // REG_DWORD values (type 4)
  if (name == "ubr") return {4, nullptr, 3803};  // 19045.3803
  if (name == "currentmajorversionnumber") return {4, nullptr, 10};
  if (name == "currentminorversionnumber") return {4, nullptr, 0};
  if (name == "installdate") return {4, nullptr, 1700000000};
  if (name == "installtime") return {4, nullptr, 1700000000};
  if (has("enable") || has("allow"))
    return {4, nullptr, 1};
  // MMDevices audio endpoint values (WASAPI registry surface): an
  // active render endpoint, not the generic "0"/Adreno fallbacks.
  if (name == "devicestate") return {4, nullptr, 1};  // ACTIVE
  if (has("friendlyname") || has("devicedesc"))
    return {1, "Speakers (dmc5rt)", 0};
  if (has("formfactor")) return {4, nullptr, 1};  // Speakers
  if (has("endpoint") || has("audio") || has("render"))
    return {1, "Speakers (dmc5rt)", 0};
  // CurrentVersion REG_SZ values, consistent with RtlGetVersion 10.0.19045
  if (name == "releaseid" || name == "displayversion") return {1, "22H2", 0};
  if (name == "currentbuild" || name == "currentbuildnumber")
    return {1, "19045", 0};
  if (name == "currentversion") return {1, "6.3", 0};
  if (name == "productname") return {1, "Windows 10 Pro", 0};
  if (name == "editionid") return {1, "Professional", 0};
  if (name == "installationtype") return {1, "Client", 0};
  if (name == "buildlab" || name == "buildlabex")
    return {1, "19041.1.amd64fre.vb_release.191206-1406", 0};
  if (name == "registeredowner") return {1, "Player", 0};
  if (name == "systemroot") return {1, "C:\\Windows", 0};
  if (name == "path")
    return {2, "C:\\Windows\\System32;C:\\Windows", 0};  // REG_EXPAND_SZ
  if (has("path") || has("dir") || has("root") || has("folder"))
    return {1, "C:\\Windows\\System32\\DriverStore\\FileRepository\\adreno825", 0};
  if (has("version")) return {1, "10.0.19045.3803", 0};
  if (has("name")) return {1, "Adreno 825", 0};
  return {1, "0", 0};  // short, never empty, fits small caps
}
void reg_query_common(GuestCtx& c, const std::string& name, bool wide,
                      uint64_t type_ptr, uint64_t data, uint64_t size_ptr,
                      const char* api) {
  RegVal v = reg_value_for(name);
  uint32_t need = v.type == 4
                      ? 4
                      : (uint32_t)(std::strlen(v.sz) + 1) * (wide ? 2 : 1);
  if (type_ptr) guest_write(c, type_ptr, v.type);
  uint32_t cap = 0;
  if (size_ptr) guest_read(c, size_ptr, cap);
  if (size_ptr) guest_write(c, size_ptr, need);
  std::fprintf(stderr,
               "checkpoint path %s name=\"%s\" type=%u cap=%u need=%u\n",
               api, name.c_str(), v.type, cap, need);
  audio_attempt(api, name.c_str(), v.type);
  if (!data) { c.gpr[RAX] = 0; return; }  // size query only
  if (cap < need) { c.gpr[RAX] = 234; return; }  // ERROR_MORE_DATA
  if (v.type == 4) {
    guest_write(c, data, v.dw);
  } else if (wide) {
    write_wide(c, data, utf8_to_wide(v.sz));
  } else {
    for (size_t i = 0;; i++) {
      guest_write(c, data + i, (uint8_t)v.sz[i]);
      if (!v.sz[i]) break;
    }
  }
  c.gpr[RAX] = 0;
}
void reg_query_common_fwd(GuestCtx& c, const std::string& name, bool wide,
                          uint64_t t, uint64_t d, uint64_t sz) {
  reg_query_common(c, name, wide, t, d, sz, "RegEnumValue");
}
void s_reg_query_value_ex_w(GuestCtx& c) {
  // (key, valueName, reserved, type*, data stack0, size* stack1)
  reg_query_common(c, wide_to_utf8(read_wide(c, c.gpr[RDX], 256)), true,
                   c.gpr[9], stack_arg(c, 0), stack_arg(c, 1),
                   "RegQueryValueExW");
}
void s_reg_query_value_ex_a(GuestCtx& c) {
  reg_query_common(c, read_narrow(c, c.gpr[RDX], 256), false, c.gpr[9],
                   stack_arg(c, 0), stack_arg(c, 1), "RegQueryValueExA");
}
void s_reg_create_key_ex(GuestCtx& c) {
  // (root, subkey, reserved, class, options, sam, secAttr stack0,
  //  keyOut stack1, disposition stack2)
  if (stack_arg(c, 1)) guest_write(c, stack_arg(c, 1), (uint64_t)0x52454731);
  if (stack_arg(c, 2)) guest_write(c, stack_arg(c, 2), (uint32_t)2);
  c.gpr[RAX] = 0;
}
void s_reg_get_value_w(GuestCtx& c) {
  // (key, subkey, valueName r8, flags r9, type* stack0, data stack1,
  //  size* stack2)
  reg_query_common(c, wide_to_utf8(read_wide(c, c.gpr[8], 256)), true,
                   stack_arg(c, 0), stack_arg(c, 1), stack_arg(c, 2),
                   "RegGetValueW");
}
void s_reg_get_value_a(GuestCtx& c) {
  reg_query_common(c, read_narrow(c, c.gpr[8], 256), false, stack_arg(c, 0),
                   stack_arg(c, 1), stack_arg(c, 2), "RegGetValueA");
}
const char* env_value_for(const std::string& n) {
  if (n == "SystemRoot" || n == "windir") return "C:\\Windows";
  if (n == "SystemDrive") return "C:";
  if (n == "ProgramFiles" || n == "ProgramW6432") return "C:\\Program Files";
  if (n == "ProgramFiles(x86)") return "C:\\Program Files (x86)";
  if (n == "ProgramData" || n == "ALLUSERSPROFILE") return "C:\\ProgramData";
  if (n == "USERPROFILE" || n == "HOME") return "C:\\Users\\Player";
  if (n == "APPDATA") return "C:\\Users\\Player\\AppData\\Roaming";
  if (n == "LOCALAPPDATA") return "C:\\Users\\Player\\AppData\\Local";
  if (n == "TEMP" || n == "TMP")
    return "C:\\Users\\Player\\AppData\\Local\\Temp";
  if (n == "USERNAME") return "Player";
  if (n == "COMPUTERNAME") return "DMC5RT";
  if (n == "PATH") return "C:\\Windows\\System32;C:\\Windows";
  if (n == "NUMBER_OF_PROCESSORS") return "8";
  if (n == "PROCESSOR_ARCHITECTURE") return "AMD64";
  if (n == "OS") return "Windows_NT";
  if (n == "ComSpec") return "C:\\Windows\\System32\\cmd.exe";
  if (n == "PATHEXT") return ".COM;.EXE;.BAT;.CMD";
  return nullptr;  // unknown: existence probes must not false-positive
}
void s_get_env_var_w(GuestCtx& c) {  // (name, buffer, sizeChars)
  std::string n = wide_to_utf8(read_wide(c, c.gpr[RCX], 256));
  const char* v = env_value_for(n);
  if (!v) { set_last_error(203); c.gpr[RAX] = 0; return; }
  std::fprintf(stderr, "checkpoint path GetEnvironmentVariableW %s=\"%s\"\n",
               n.c_str(), v);
  uint64_t need = std::strlen(v) + 1;
  if (!c.gpr[RDX] || c.gpr[8] < need) { c.gpr[RAX] = need; return; }
  write_wide(c, c.gpr[RDX], utf8_to_wide(v));
  c.gpr[RAX] = need - 1;
}
void s_get_env_var_a(GuestCtx& c) {
  std::string n = read_narrow(c, c.gpr[RCX], 256);
  const char* v = env_value_for(n);
  if (!v) { set_last_error(203); c.gpr[RAX] = 0; return; }
  uint64_t need = std::strlen(v) + 1;
  if (!c.gpr[RDX] || c.gpr[8] < need) { c.gpr[RAX] = need; return; }
  for (size_t i = 0;; i++) {
    guest_write(c, c.gpr[RDX] + i, (uint8_t)v[i]);
    if (!v[i]) break;
  }
  c.gpr[RAX] = need - 1;
}
void s_expand_env_w(GuestCtx& c) {  // (src, dst, sizeChars) %VAR% expand
  std::string src = wide_to_utf8(read_wide(c, c.gpr[RCX], 1024));
  std::string out;
  for (size_t i = 0; i < src.size();) {
    if (src[i] == '%') {
      size_t j = src.find('%', i + 1);
      if (j != std::string::npos && j > i + 1) {
        const char* ev = env_value_for(src.substr(i + 1, j - i - 1));
        out += ev ? ev : src.substr(i, j - i + 1);
        i = j + 1;
        continue;
      }
    }
    out.push_back(src[i++]);
  }
  std::fprintf(stderr, "checkpoint path ExpandEnvironmentStringsW \"%s\"\n",
               out.c_str());
  uint64_t need = out.size() + 1;
  if (!c.gpr[RDX] || c.gpr[8] < need) { c.gpr[RAX] = need; return; }
  write_wide(c, c.gpr[RDX], utf8_to_wide(out));
  c.gpr[RAX] = need;
}
void s_sh_get_known_folder_path(GuestCtx& c) {
  // (folderId, flags, token, pathOut*) CoTaskMem wide string out.
  uint64_t at = alloc_guest(c, 512);
  if (at)
    write_wide(c, at, utf8_to_wide("C:\\Users\\Player\\AppData\\Local"));
  if (c.gpr[9]) guest_write(c, c.gpr[9], at);
  std::fprintf(stderr, "checkpoint path SHGetKnownFolderPath out=0x%llx\n",
               (unsigned long long)at);
  c.gpr[RAX] = at ? 0 : 0x8007000Eu;
}
void s_get_drive_type(GuestCtx& c) { c.gpr[RAX] = 3; }  // DRIVE_FIXED
void s_get_logical_drives(GuestCtx& c) { c.gpr[RAX] = 1u << 2; }  // C:
void s_reg_close_key(GuestCtx& c) { c.gpr[RAX] = 0; }
void s_hid_get_hid_guid(GuestCtx& c) {
  // {4D1E55B2-F16F-11CF-88CB-001111000030}
  static const uint8_t guid[16] = {0xB2, 0x55, 0x1E, 0x4D, 0xF1, 0x16, 0xCF,
                                   0x11, 0x88, 0xCB, 0x00, 0x11, 0x11, 0x00,
                                   0x00, 0x30};
  if (guest_range(c, c.gpr[RCX], 16))
    std::memcpy(c.mem + c.gpr[RCX], guid, 16);
  c.gpr[RAX] = 0;
}
void s_setup_di_get_class_devs_w(GuestCtx& c) {
  set_last_error(kErrFileNotFound);
  c.gpr[RAX] = ~0ull;  // INVALID_HANDLE_VALUE: no device class present
}
void s_setup_di_destroy(GuestCtx& c) { c.gpr[RAX] = 1; }
static int g_mf_count = 0;
void s_mf_startup(GuestCtx& c) { g_mf_count++; c.gpr[RAX] = 0; }
void s_mf_shutdown(GuestCtx& c) {
  if (g_mf_count > 0) g_mf_count--;
  c.gpr[RAX] = 0;
}
}  // namespace

void start_pad_key_bridge(uint64_t hwnd) {
  static std::atomic<bool> started{false};
  // Only inside the app, where the shell library holds the pad state.
  void* shell = dlopen("libdmc5recomp_shell.so", RTLD_NOW | RTLD_NOLOAD);
  if (!shell || started.exchange(true)) return;
  std::thread([hwnd] {
    uint32_t last = 0;
    for (;;) {
      std::this_thread::sleep_for(std::chrono::milliseconds(8));
      const uint32_t now = pad_keys(app_pad_state());
      if (now == last) continue;
      for (uint32_t i = 0; i < kPadKeyCount; ++i)
        if ((now ^ last) & (1u << i)) {
          const bool down = (now >> i) & 1u;
          input_post_key(hwnd, kPadKeyVk[i], down);
          std::fprintf(stderr, "checkpoint input_key vk=0x%x down=%d\n",
                       kPadKeyVk[i], down ? 1 : 0);
        }
      last = now;
    }
  }).detach();
}

bool batch3_close_handle(uint64_t handle) {
  std::shared_ptr<FileObj> o;
  {
    std::lock_guard<std::mutex> g(g_files_m);
    auto it = g_files.find(handle);
    if (it == g_files.end()) return false;
    o = it->second;
    g_files.erase(it);
  }
  unregister_waitable_handle(handle);
  if (o->f && o->closable) std::fclose(o->f);
  return true;
}

void run_thread_local_atexit(GuestCtx& c) {
  std::vector<uint64_t> fns;
  fns.swap(g_tls_atexit_fns);
  run_atexit_list(c, fns, "thread_local_atexit");
}
void register_batch3_shims() {
    register_shim("kernel32.dll", "LocalAlloc", s_local_alloc);
  register_shim("kernel32.dll", "LocalFree", s_local_free);
  register_shim("kernel32.dll", "GetProcAddress", s_get_proc_address);
  register_shim("kernel32.dll", "LoadLibraryA", s_load_library_a);
  register_shim("kernel32.dll", "LoadLibraryW", s_load_library_w);
  register_shim("kernel32.dll", "LoadLibraryExA", s_load_library_a);
  register_shim("kernel32.dll", "LoadLibraryExW", s_load_library_w);
  register_shim("kernel32.dll", "FreeLibrary", s_free_library);
  register_shim("kernel32.dll", "GetModuleHandleExA", s_get_module_handle_ex_a);
  register_shim("kernel32.dll", "GetModuleHandleExW", s_get_module_handle_ex_w);
  register_shim("kernel32.dll", "GetModuleFileNameW", s_get_module_file_name_w);
  register_shim("kernel32.dll", "GetModuleFileNameA", s_get_module_file_name_a);
  register_shim("kernel32.dll", "GetCurrentDirectoryA", s_get_current_directory_a);
  register_shim("kernel32.dll", "GetSystemDirectoryA", s_get_system_directory_a);
  register_shim("kernel32.dll", "GetWindowsDirectoryW", s_get_windows_directory_w);
  register_shim("kernel32.dll", "GetWindowsDirectoryA", s_get_windows_directory_a);
  register_shim("kernel32.dll", "GetTempPathW", s_get_temp_path_w);
  register_shim("kernel32.dll", "GetTempPathA", s_get_temp_path_a);
  register_shim("kernel32.dll", "GetSystemDirectoryW", s_get_system_directory_w);
  register_shim("kernel32.dll", "GetCurrentDirectoryW", s_get_current_directory_w);
  register_shim("kernel32.dll", "GetComputerNameW", s_get_computer_name_w);
  register_shim("kernel32.dll", "GetComputerNameA", s_get_computer_name_a);
  register_shim("kernel32.dll", "GetComputerNameExW", s_get_computer_name_ex<true>);
  register_shim("kernel32.dll", "GetComputerNameExA", s_get_computer_name_ex<false>);
  register_shim("kernel32.dll", "GetCommandLineW", s_get_command_line_w);
  register_shim("kernel32.dll", "GetStartupInfoW", s_get_startup_info_w);
  register_shim("kernel32.dll", "GetSystemInfo", s_get_system_info);
  register_shim("kernel32.dll", "GlobalMemoryStatusEx", s_global_memory_status_ex);
  register_shim("kernel32.dll", "GetDiskFreeSpaceExW", s_get_disk_free_space_ex_w);
  register_shim("kernel32.dll", "GetLocaleInfoW", s_get_locale_info_w);
  register_shim("kernel32.dll", "GetLocaleInfoEx", s_get_locale_info_ex);
  register_shim("kernel32.dll", "GetUserDefaultLangID", s_get_user_default_lang_id);
  register_shim("kernel32.dll", "GetTimeZoneInformation", s_get_time_zone_information);
  register_shim("kernel32.dll", "IsProcessorFeaturePresent", s_is_processor_feature_present);
  register_shim("kernel32.dll", "InitializeSListHead", s_initialize_slist_head);
  register_shim("kernel32.dll", "VerSetConditionMask", s_ver_set_condition_mask);
  register_shim("kernel32.dll", "VerifyVersionInfoW", s_verify_version_info_w);
  register_shim("kernel32.dll", "VerifyVersionInfoA", s_verify_version_info_a);
  register_shim("kernel32.dll", "GetVersionExW", s_get_version_ex_w);
  register_shim("kernel32.dll", "GetVersionExA", s_get_version_ex_a);
  register_shim("kernel32.dll", "GetVersion", s_get_version);
  register_shim("ntdll.dll", "RtlGetVersion", s_rtl_get_version);
  register_shim("kernel32.dll", "MultiByteToWideChar", s_multi_byte_to_wide_char);
  register_shim("kernel32.dll", "WideCharToMultiByte", s_wide_char_to_multi_byte);
  register_shim("kernel32.dll", "lstrcmpiA", s_lstrcmpi_a);
  register_shim("kernel32.dll", "OutputDebugStringA", s_output_debug_string_a);
  register_shim("kernel32.dll", "OutputDebugStringW", s_output_debug_string_w);
  register_shim("kernel32.dll", "DebugBreak", s_debug_break);
  register_shim("kernel32.dll", "FatalAppExitW", s_fatal_app_exit_w);
  register_shim("kernel32.dll", "FatalAppExitA", s_fatal_app_exit_a);
  register_shim("kernel32.dll", "SetUnhandledExceptionFilter", s_set_unhandled_exception_filter);
  register_shim("kernel32.dll", "UnhandledExceptionFilter", s_unhandled_exception_filter);
  register_shim("kernel32.dll", "RaiseException", s_raise_exception);
  register_shim("kernel32.dll", "RtlCaptureContext", s_rtl_capture_context);
  register_shim("kernel32.dll", "RtlLookupFunctionEntry", s_rtl_lookup_function_entry);
  register_shim("kernel32.dll", "RtlVirtualUnwind", s_rtl_virtual_unwind);
  register_shim("kernel32.dll", "FormatMessageW", s_format_message_w);
  register_shim("kernel32.dll", "CreateFileW", s_create_file_w);
  register_shim("kernel32.dll", "ReadFile", s_read_file);
  register_shim("kernel32.dll", "GetOverlappedResult", s_get_overlapped_result);
  register_shim("kernel32.dll", "CancelIo", s_cancel_io);
  register_shim("kernel32.dll", "CancelIoEx", s_cancel_io);
  register_shim("kernel32.dll", "WriteFile", s_write_file);
  register_shim("kernel32.dll", "SetFilePointer", s_set_file_pointer);
  register_shim("kernel32.dll", "GetFileSize", s_get_file_size);
  register_shim("kernel32.dll", "GetFileSizeEx", s_get_file_size_ex);
  register_shim("kernel32.dll", "DeleteFileW", s_delete_file_w);
  register_shim("kernel32.dll", "RemoveDirectoryW", s_remove_directory_w);
  register_shim("kernel32.dll", "CreateDirectoryW", s_create_directory_w);
  register_shim("kernel32.dll", "CopyFileW", s_copy_file_w);
  register_shim("kernel32.dll", "MoveFileW", s_move_file_w);
  register_shim("kernel32.dll", "ReplaceFileW", s_replace_file_w);
  register_shim("kernel32.dll", "GetFileAttributesW", s_get_file_attributes_w);
  register_shim("kernel32.dll", "FindFirstFileW", s_find_first_file_w);
  register_shim("kernel32.dll", "FindNextFileW", s_find_next_file_w);
  register_shim("kernel32.dll", "FindClose", s_find_close);
  register_shim("kernel32.dll", "GetFullPathNameW", s_get_full_path_name_w);
  register_shim("kernel32.dll", "GetFullPathNameA", s_get_full_path_name_a);
  register_shim("kernel32.dll", "GetPrivateProfileStringW", s_get_private_profile_string_w);
  register_shim("kernel32.dll", "WritePrivateProfileStringW", s_write_private_profile_string_w);
  // CRT math
    register_shim("api-ms-win-crt-math-l1-1-0.dll", "__setusermatherr", s_setusermatherr);
  register_shim("api-ms-win-crt-math-l1-1-0.dll", "acos", math1<std::acos>);
  register_shim("api-ms-win-crt-math-l1-1-0.dll", "acosf", math1f<std::acos>);
  register_shim("api-ms-win-crt-math-l1-1-0.dll", "asin", math1<std::asin>);
  register_shim("api-ms-win-crt-math-l1-1-0.dll", "asinf", math1f<std::asin>);
  register_shim("api-ms-win-crt-math-l1-1-0.dll", "atan", math1<std::atan>);
  register_shim("api-ms-win-crt-math-l1-1-0.dll", "atanf", math1f<std::atan>);
  register_shim("api-ms-win-crt-math-l1-1-0.dll", "atan2", math2<std::atan2>);
  register_shim("api-ms-win-crt-math-l1-1-0.dll", "atan2f", math2f<std::atan2>);
  register_shim("api-ms-win-crt-math-l1-1-0.dll", "ceil", math1<std::ceil>);
  register_shim("api-ms-win-crt-math-l1-1-0.dll", "ceilf", math1f<std::ceil>);
  register_shim("api-ms-win-crt-math-l1-1-0.dll", "cos", math1<std::cos>);
  register_shim("api-ms-win-crt-math-l1-1-0.dll", "cosf", s_cosf);
  register_shim("api-ms-win-crt-math-l1-1-0.dll", "cosh", math1<std::cosh>);
  register_shim("api-ms-win-crt-math-l1-1-0.dll", "coshf", math1f<std::cosh>);
  register_shim("api-ms-win-crt-math-l1-1-0.dll", "exp", math1<std::exp>);
  register_shim("api-ms-win-crt-math-l1-1-0.dll", "expf", math1f<std::exp>);
  register_shim("api-ms-win-crt-math-l1-1-0.dll", "floor", math1<std::floor>);
  register_shim("api-ms-win-crt-math-l1-1-0.dll", "floorf", math1f<std::floor>);
  register_shim("api-ms-win-crt-math-l1-1-0.dll", "fmod", math2<std::fmod>);
  register_shim("api-ms-win-crt-math-l1-1-0.dll", "fmodf", math2f<std::fmod>);
  register_shim("api-ms-win-crt-math-l1-1-0.dll", "frexp", s_frexp);
  register_shim("api-ms-win-crt-math-l1-1-0.dll", "log", math1<std::log>);
  register_shim("api-ms-win-crt-math-l1-1-0.dll", "logf", math1f<std::log>);
  register_shim("api-ms-win-crt-math-l1-1-0.dll", "log10", math1<std::log10>);
  register_shim("api-ms-win-crt-math-l1-1-0.dll", "log10f", math1f<std::log10>);
  register_shim("api-ms-win-crt-math-l1-1-0.dll", "log2f", math1f<std::log2>);
  register_shim("api-ms-win-crt-math-l1-1-0.dll", "modf", s_modf);
  register_shim("api-ms-win-crt-math-l1-1-0.dll", "pow", math2<std::pow>);
  register_shim("api-ms-win-crt-math-l1-1-0.dll", "powf", math2f<std::pow>);
  register_shim("api-ms-win-crt-math-l1-1-0.dll", "sin", math1<std::sin>);
  register_shim("api-ms-win-crt-math-l1-1-0.dll", "sinf", s_sinf);
  register_shim("api-ms-win-crt-math-l1-1-0.dll", "sinh", math1<std::sinh>);
  register_shim("api-ms-win-crt-math-l1-1-0.dll", "sinhf", math1f<std::sinh>);
  register_shim("api-ms-win-crt-math-l1-1-0.dll", "sqrt", math1<std::sqrt>);
  register_shim("api-ms-win-crt-math-l1-1-0.dll", "sqrtf", math1f<std::sqrt>);
  register_shim("api-ms-win-crt-math-l1-1-0.dll", "tan", math1<std::tan>);
  register_shim("api-ms-win-crt-math-l1-1-0.dll", "tanf", math1f<std::tan>);
  register_shim("api-ms-win-crt-math-l1-1-0.dll", "tanh", math1<std::tanh>);
  register_shim("api-ms-win-crt-math-l1-1-0.dll", "tanhf", math1f<std::tanh>);
  // CRT heap / stdio / runtime / filesystem / locale
    register_shim("api-ms-win-crt-heap-l1-1-0.dll", "malloc", s_malloc);
  register_shim("api-ms-win-crt-heap-l1-1-0.dll", "calloc", s_calloc);
  register_shim("api-ms-win-crt-heap-l1-1-0.dll", "realloc", s_realloc);
  register_shim("api-ms-win-crt-heap-l1-1-0.dll", "free", s_free);
  register_shim("api-ms-win-crt-heap-l1-1-0.dll", "_set_new_mode", s_set_new_mode);
    register_shim("api-ms-win-crt-stdio-l1-1-0.dll", "__acrt_iob_func", s_acrt_iob_func);
  register_shim("api-ms-win-crt-stdio-l1-1-0.dll", "__stdio_common_vsprintf", s_stdio_vsprintf);
  register_shim("api-ms-win-crt-stdio-l1-1-0.dll", "__stdio_common_vsprintf_s", s_stdio_vsprintf);
  register_shim("api-ms-win-crt-stdio-l1-1-0.dll", "__stdio_common_vswprintf", s_stdio_vswprintf);
  register_shim("api-ms-win-crt-stdio-l1-1-0.dll", "__stdio_common_vswprintf_s", s_stdio_vswprintf);
  register_shim("api-ms-win-crt-stdio-l1-1-0.dll", "__stdio_common_vfprintf", s_stdio_vfprintf);
  register_shim("api-ms-win-crt-stdio-l1-1-0.dll", "__stdio_common_vswscanf", s_stdio_vswscanf);
  register_shim("api-ms-win-crt-stdio-l1-1-0.dll", "fopen", s_fopen);
  register_shim("api-ms-win-crt-stdio-l1-1-0.dll", "fclose", s_fclose);
  register_shim("api-ms-win-crt-stdio-l1-1-0.dll", "fflush", s_fflush);
  register_shim("api-ms-win-crt-stdio-l1-1-0.dll", "ferror", s_ferror);
  register_shim("api-ms-win-crt-stdio-l1-1-0.dll", "fread", s_fread);
  register_shim("api-ms-win-crt-stdio-l1-1-0.dll", "fwrite", s_fwrite);
  register_shim("api-ms-win-crt-stdio-l1-1-0.dll", "__p__commode", s_p_commode);
  register_shim("api-ms-win-crt-stdio-l1-1-0.dll", "_set_fmode", s_set_fmode);
    register_shim("api-ms-win-crt-runtime-l1-1-0.dll", "_invalid_parameter_noinfo_noreturn", s_invalid_parameter);
  register_shim("api-ms-win-crt-runtime-l1-1-0.dll", "_exit", s__exit);
  register_shim("api-ms-win-crt-runtime-l1-1-0.dll", "abort", s_abort);
  register_shim("api-ms-win-crt-runtime-l1-1-0.dll", "strerror", s_strerror);
  register_shim("api-ms-win-crt-runtime-l1-1-0.dll", "_c_exit", s_c_exit);
  register_shim("api-ms-win-crt-runtime-l1-1-0.dll", "_cexit", s_cexit);
  register_shim("api-ms-win-crt-runtime-l1-1-0.dll", "_configure_narrow_argv", s_configure_narrow_argv);
  register_shim("api-ms-win-crt-runtime-l1-1-0.dll", "_crt_atexit", s_crt_atexit);
  register_shim("api-ms-win-crt-runtime-l1-1-0.dll", "_get_narrow_winmain_command_line", s_get_narrow_command_line);
  register_shim("api-ms-win-crt-runtime-l1-1-0.dll", "_initialize_narrow_environment", s_initialize_narrow_environment);
  register_shim("api-ms-win-crt-runtime-l1-1-0.dll", "_initialize_onexit_table", s_initialize_onexit_table);
  register_shim("api-ms-win-crt-runtime-l1-1-0.dll", "_initterm", s_initterm);
  register_shim("api-ms-win-crt-runtime-l1-1-0.dll", "_initterm_e", s_initterm_e);
  register_shim("api-ms-win-crt-runtime-l1-1-0.dll", "_register_onexit_function", s_register_onexit_function);
  register_shim("api-ms-win-crt-runtime-l1-1-0.dll", "_register_thread_local_exe_atexit_callback",
                s_register_thread_local_atexit);
  register_shim("api-ms-win-crt-runtime-l1-1-0.dll", "_seh_filter_exe", s_seh_filter_exe);
  register_shim("api-ms-win-crt-runtime-l1-1-0.dll", "_set_app_type", s_set_app_type);
  register_shim("api-ms-win-crt-runtime-l1-1-0.dll", "exit", s_exit);
  register_shim("api-ms-win-crt-runtime-l1-1-0.dll", "raise", s_raise);
  register_shim("api-ms-win-crt-runtime-l1-1-0.dll", "terminate", s_terminate);
  register_shim("api-ms-win-crt-filesystem-l1-1-0.dll", "remove", s_remove);
  register_shim("api-ms-win-crt-locale-l1-1-0.dll", "_configthreadlocale",
                s_configthreadlocale);
  // VCRUNTIME strings
    register_shim("vcruntime140.dll", "strchr", s_strchr);
  register_shim("vcruntime140.dll", "strrchr", s_strrchr);
  register_shim("vcruntime140.dll", "strstr", s_strstr);
  register_shim("vcruntime140.dll", "memchr", s_memchr);
  register_shim("vcruntime140.dll", "memcmp", s_memcmp);
  register_shim("vcruntime140.dll", "wcschr", s_wcschr);
  register_shim("vcruntime140.dll", "wcsrchr", s_wcsrchr);
  register_shim("vcruntime140.dll", "wcsstr", s_wcsstr);
  // CONCRT concurrent_queue
    register_shim("concrt140.dll", "??0_Concurrent_queue_base_v4@details@Concurrency@@IEAA@_K@Z", s_conc_ctor);
  register_shim("concrt140.dll", "??1_Concurrent_queue_base_v4@details@Concurrency@@MEAA@XZ", s_conc_dtor);
  register_shim("concrt140.dll", "?_Internal_push@_Concurrent_queue_base_v4@details@Concurrency@@IEAAXPEBX@Z", s_conc_push);
  register_shim("concrt140.dll", "?_Internal_pop_if_present@_Concurrent_queue_base_v4@details@Concurrency@@IEAA_NPEAX@Z", s_conc_pop);
  register_shim("concrt140.dll", "?_Internal_empty@_Concurrent_queue_base_v4@details@Concurrency@@IEBA_NXZ", s_conc_empty);
  register_shim("concrt140.dll", "?_Internal_finish_clear@_Concurrent_queue_base_v4@details@Concurrency@@IEAAXXZ", s_conc_finish_clear);
  register_shim("concrt140.dll", "?_Internal_throw_exception@_Concurrent_queue_base_v4@details@Concurrency@@IEBAXXZ", s_conc_throw);
  // OLE / SHELL / ADVAPI / misc
  register_shim("ole32.dll", "CoTaskMemAlloc", s_co_task_mem_alloc);
  register_shim("ole32.dll", "CoTaskMemFree", s_co_task_mem_free);
  register_shim("ole32.dll", "CoInitializeEx", s_co_initialize_ex);
  register_shim("ole32.dll", "CoInitialize", s_co_initialize);
  register_shim("ole32.dll", "CoUninitialize", s_co_uninitialize);
  register_shim("ole32.dll", "CoCreateGuid", s_co_create_guid);
  register_shim("shell32.dll", "SHGetFolderPathW", s_sh_get_folder_path_w);
  register_shim("shell32.dll", "SHGetFolderPathA", s_sh_get_folder_path_a);
  register_shim("shell32.dll", "SHGetKnownFolderPath", s_sh_get_known_folder_path);
  register_shim("kernel32.dll", "GetEnvironmentVariableW", s_get_env_var_w);
  register_shim("kernel32.dll", "GetEnvironmentVariableA", s_get_env_var_a);
  register_shim("kernel32.dll", "ExpandEnvironmentStringsW", s_expand_env_w);
  register_shim("kernel32.dll", "GetDriveTypeW", s_get_drive_type);
  register_shim("kernel32.dll", "GetDriveTypeA", s_get_drive_type);
  register_shim("kernel32.dll", "GetLogicalDrives", s_get_logical_drives);
  register_shim("shell32.dll", "CommandLineToArgvW", s_command_line_to_argv_w);
  register_shim("shell32.dll", "DragAcceptFiles", s_drag_accept_files);
  register_shim("advapi32.dll", "GetUserNameW", s_get_user_name_w);
  register_shim("advapi32.dll", "GetUserNameA", s_get_user_name_a);
  register_shim("advapi32.dll", "RegOpenKeyExW", s_reg_open_key_ex_w);
  register_shim("advapi32.dll", "RegOpenKeyExA", s_reg_open_key_ex_a);
  register_shim("advapi32.dll", "RegCreateKeyExW", s_reg_create_key_ex);
  register_shim("advapi32.dll", "RegCreateKeyExA", s_reg_create_key_ex);
  register_shim("advapi32.dll", "RegQueryValueExW", s_reg_query_value_ex_w);
  register_shim("advapi32.dll", "RegQueryValueExA", s_reg_query_value_ex_a);
  register_shim("advapi32.dll", "RegGetValueW", s_reg_get_value_w);
  register_shim("advapi32.dll", "RegGetValueA", s_reg_get_value_a);
  register_shim("advapi32.dll", "RegCloseKey", s_reg_close_key);
  register_shim("advapi32.dll", "RegEnumKeyExW", s_reg_enum_key_ex<true>);
  register_shim("advapi32.dll", "RegEnumKeyExA", s_reg_enum_key_ex<false>);
  register_shim("advapi32.dll", "RegEnumValueW", s_reg_enum_value<true>);
  register_shim("advapi32.dll", "RegEnumValueA", s_reg_enum_value<false>);
  register_shim("advapi32.dll", "RegQueryInfoKeyW", s_reg_query_info_key<true>);
  register_shim("advapi32.dll", "RegQueryInfoKeyA", s_reg_query_info_key<false>);
  register_shim("winmm.dll", "timeBeginPeriod", s_time_begin_period);
  register_shim("winmm.dll", "timeEndPeriod", s_time_end_period);
  register_shim("winmm.dll", "timeGetDevCaps", s_time_get_dev_caps);
  register_shim("winmm.dll", "timeGetTime", s_time_get_time);
  register_shim("winmm.dll", "waveOutGetNumDevs", s_wave_out_get_num_devs);
  register_shim("winmm.dll", "waveOutGetDevCapsW", s_wave_out_get_dev_caps<true>);
  register_shim("winmm.dll", "waveOutGetDevCapsA", s_wave_out_get_dev_caps<false>);
  register_shim("winmm.dll", "waveOutOpen", s_wave_out_open);
  register_shim("winmm.dll", "waveOutGetVolume", s_wave_out_get_volume);
  register_shim("winmm.dll", "waveOutSetVolume", s_wave_out_set_volume);
  register_shim("winmm.dll", "mixerGetNumDevs", s_mixer_get_num_devs);
  register_shim("gdi32.dll", "GetStockObject", s_get_stock_object);
  register_shim("gdi32.dll", "D3DKMTOpenAdapterFromDeviceName",
                s_d3dkmt_open_adapter);
  register_shim("gdi32.dll", "D3DKMTOpenAdapterFromHdc",
                s_d3dkmt_open_adapter);
  register_shim("gdi32.dll", "D3DKMTCloseAdapter", s_d3dkmt_close_adapter);
  register_shim("gdi32.dll", "D3DKMTQueryStatistics",
                s_d3dkmt_query_statistics);
  register_shim("gdi32.dll", "D3DKMTQueryAdapterInfo",
                s_d3dkmt_query_adapter_info);
  register_shim("gdi32.dll", "D3DKMTCreateDevice", s_d3dkmt_create_device);
  for (const char* n : {"D3DKMTDestroyDevice", "D3DKMTEscape",
                        "D3DKMTGetContextSchedulingPriority"})
    register_shim("gdi32.dll", n, s_d3dkmt_not_supported);
  register_shim("imm32.dll", "ImmAssociateContext", s_imm_associate_context);
  register_shim("imm32.dll", "ImmGetDefaultIMEWnd", s_imm_get_default_ime_wnd);
  for (const char* dll : {"xinput1_3.dll", "xinput1_4.dll", "xinput9_1_0.dll"}) {
    for (const char* n : {"XInputGetState", "ordinal:2"})
      register_shim(dll, n, s_xinput_get_state);
    for (const char* n : {"XInputSetState", "ordinal:3"})
      register_shim(dll, n, s_xinput_set_state);
    for (const char* n : {"XInputGetCapabilities", "ordinal:4"})
      register_shim(dll, n, s_xinput_get_capabilities);
    register_shim(dll, "XInputGetKeystroke", s_xinput_keystroke);
    register_shim(dll, "XInputGetBatteryInformation", s_xinput_not_connected);
    register_shim(dll, "ordinal:5", s_xinput_enable);
  }
  for (const char* dll : {"d3dcompiler_47.dll", "d3dcompiler_43.dll"})
    for (const char* n : {"D3DCompile", "D3DCompile2", "D3DCompileFromFile"})
      register_shim(dll, n, s_d3d_compile_notimpl);
  register_shim("nvapi64.dll", "nvapi_QueryInterface",
                s_nvapi_query_interface);
  register_shim("gameinput.dll", "GameInputCreate", s_e_notimpl_rdx_out);
  register_shim("dwrite.dll", "DWriteCreateFactory", s_e_notimpl_rdx_out);
  register_shim("d2d1.dll", "D2D1CreateFactory", s_e_notimpl_rdx_out);
  register_shim("dbghelp.dll", "SymInitializeW", s_sym_initialize_w);
  register_shim("dbghelp.dll", "SymCleanup", s_sym_cleanup);
  register_shim("dbghelp.dll", "ImageDirectoryEntryToData",
                s_image_directory_entry_to_data);
  register_shim("hid.dll", "HidD_GetHidGuid", s_hid_get_hid_guid);
  // SetupDiGetClassDevsW: batch4 synthetic adapter (duplicate removed)
  register_shim("setupapi.dll", "SetupDiDestroyDeviceInfoList", s_setup_di_destroy);
  register_shim("mfplat.dll", "MFStartup", s_mf_startup);
  register_shim("mfplat.dll", "MFShutdown", s_mf_shutdown);
  register_dx_shims();
}
}  // namespace dmc5rt
