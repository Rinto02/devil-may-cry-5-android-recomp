#include "dmc5rt/win32_shim.h"
#include <exception>
#include <typeinfo>
#include "dmc5rt/dx11_vulkan.h"
#include "dmc5rt/window.h"
#include "dmc5rt/raw_input.h"
#include "dmc5rt/log.h"
#include <algorithm>
#include <atomic>
#include <cctype>
#include <cerrno>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <ctime>
#include <limits>
#include <string>
#include <thread>
#include <mutex>
#include <condition_variable>
#include <unordered_map>
#include <unordered_set>
#include <deque>
#include <functional>
#include <vector>
#if defined(__unix__) || defined(__ANDROID__)
#include <csignal>
#include <sys/mman.h>
#include <sys/resource.h>
#include <sys/syscall.h>
#include <sched.h>
#include <unistd.h>
#include <pthread.h>
#endif
#include <memory>
// M2 real shims for the census-pinned surface core. Args rcx,rdx,r8,r9
// (+ stack at rsp+0x28...), return rax / xmm0 for double. Unbound imports
// stay nullptr: caller logs+stops. Phase F batch adds the easy CRT/KERNEL32
// surface from docs/import-matrix.json (secure strings, conversions,
// error/thread-id, time, condition variables) with real semantics.
namespace dmc5rt {
static thread_local uint32_t tls_last_error = 0;
void set_last_error(uint32_t error) { tls_last_error = error; }
uint32_t last_error() { return tls_last_error; }
namespace {
// Win32 error codes used below.
constexpr uint32_t kErrInvalidHandle = 6;
constexpr uint32_t kErrInvalidParameter = 87;
constexpr uint32_t kErrModNotFound = 126;
constexpr uint32_t kErrTooManyPosts = 298;
constexpr uint32_t kErrTimeout = 1460;
// Bump-allocate zeroed guest memory (shared heap with VirtualAlloc).
uint64_t alloc_guest(GuestCtx& c, uint64_t size) {
  if (!size) return 0;
  return guest_alloc(c, (size_t)size);
}
// Guest errno cell: one stable address per guest memory (errno identity).
uint64_t errno_slot(GuestCtx& c) {
  static std::mutex m;
  static std::unordered_map<const uint8_t*, uint64_t> slots;
  std::lock_guard<std::mutex> g(m);
  auto it = slots.find(c.mem);
  if (it != slots.end() && it->second + 4 <= c.mem_size) return it->second;
  uint64_t at = alloc_guest(c, 16);
  if (at) slots[c.mem] = at;
  return at;
}
void set_guest_errno(GuestCtx& c, int e) {
  uint64_t at = errno_slot(c);
  if (at) guest_write(c, at, (int32_t)e);
}
uint64_t now_ns() {
  return (uint64_t)std::chrono::duration_cast<std::chrono::nanoseconds>(
      std::chrono::steady_clock::now().time_since_epoch()).count();
}
}  // namespace
static void s_tick(GuestCtx& c) { c.gpr[RAX] = now_ns() / 1000000; }
static void s_tick32(GuestCtx& c) {  // GetTickCount wraps at 32 bits
  c.gpr[RAX] = (uint32_t)(now_ns() / 1000000);
}
static void s_qpc(GuestCtx& c) {
  uint64_t v = now_ns() / 100;  // 10 MHz ticks
  c.gpr[RAX] = guest_write(c, c.gpr[RCX], v) ? 1 : 0;
}
static void s_qpf(GuestCtx& c) {
  uint64_t v = 10000000;
  c.gpr[RAX] = guest_write(c, c.gpr[RCX], v) ? 1 : 0;
}
static thread_local uint32_t tls_guest_tid = 0;
static void s_tid(GuestCtx& c) {
  // CreateThread allocates the id and the thread body records it in
  // tls_guest_tid, so id_out and GetCurrentThreadId agree (hash of the
  // host id never matched the handle-derived id_out).
  if (!tls_guest_tid) tls_guest_tid = 0x1000;  // main thread
  c.gpr[RAX] = tls_guest_tid;
}
uint32_t guest_current_tid() { if (!tls_guest_tid) tls_guest_tid = 0x1000; return tls_guest_tid; }
void guest_set_current_tid(uint32_t tid) { tls_guest_tid = tid; }
static void s_pid(GuestCtx& c) { c.gpr[RAX] = 601150; }
static void s_sleep(GuestCtx& c) {
  uint32_t ms = (uint32_t)c.gpr[RCX];
  // Sleep the full duration: capping at 100 ms turns timed waits into
  // busy-spin polling (415 Sleep refs). INFINITE sleeps in slices.
  if (ms == 0xffffffffu) {
    diag_wait_begin("SleepINFINITE", 0, ms);
    for (;;) std::this_thread::sleep_for(std::chrono::seconds(1));
  } else if (ms) {
    std::this_thread::sleep_for(std::chrono::milliseconds(ms));
  } else {
    // Sleep(0) spin loops (main trace: Sleep/0x1425824b0) can starve the
    // task that would wake them on 8 cores; yield, and briefly park every
    // 256 spins so init/Term ordering is not pure scheduler luck.
    static thread_local uint64_t spins = 0;
    ++spins;
    // Present=3 stall (2026-12-28): ~1M Sleep(0)/10s polling a guest
    // flag, waiters parked, reads frozen. Name the spin site (ret +
    // guest tid) rate-limited so the next log identifies the loop
    // instead of just "Sleep". Park 1ms every 64 spins (was 256) so
    // the worker that sets the flag gets CPU on 8 cores.
    if (spins == 1 || spins == 10000 || spins == 100000 ||
        spins % 1000000 == 0) {
      // Parked pollers only reach ~250 Sleep(0)/s, so the old
      // 1M-only repeat never fired on device (count=1 forever).
      // Log the guest return-address chain from the stack so the
      // next stall log names who polls which flag, not just ret.
      uint64_t ret = 0; guest_read(c, c.gpr[RSP], ret);
      char chain[256] = {0}; size_t at = 0; int found = 0;
      for (uint64_t off = 0; off < 0x400 && found < 8; off += 8) {
        uint64_t v = 0;
        if (!guest_read(c, c.gpr[RSP] + off, v)) break;
        if (v < 0x140001000ull || v >= 0x144600000ull) continue;
        at += (size_t)std::snprintf(chain + at, sizeof(chain) - at,
                                    "%s0x%llx", found ? "," : "",
                                    (unsigned long long)v);
        found++;
      }
      std::fprintf(stderr,
          "checkpoint sleep_spin count=%llu tid=%u ret=0x%llx chain=%s\n",
          (unsigned long long)spins, guest_current_tid(),
          (unsigned long long)ret, chain);
    }
    // Dead-stall log 2026-12-28 15:42: two guest workers spun
    // Sleep(0) 43M times each (~1M/s, priority above-normal) while
    // presents/reads froze and waiters parked 76s -- the pollers
    // burned the cores the flag-setting/compiler/IO workers needed.
    // Burst cap: >2048 Sleep(0) inside 50ms = flag poll, park 1ms
    // per poll (1000 polls/s is plenty for a loading flag); a poll
    // sustained >2s parks 4ms. Short bursts keep pure yield.
    // Window-reset bug in the first burst cap: after parking began,
    // the 50ms window expired, win_spins reset, and the next 2048
    // polls yielded unparked -- device still saw ~117k Sleep(0)/s
    // per spinner. Sustained-poll state now only resets after a
    // real >100ms gap between Sleep(0) calls, so once a flag poll
    // is proven sustained every poll parks (1ms, 4ms after 2s).
    static thread_local auto last_spin = std::chrono::steady_clock::now();
    static thread_local auto poll_since = std::chrono::steady_clock::now();
    static thread_local uint64_t burst_spins = 0;
    auto now = std::chrono::steady_clock::now();
    if (now - last_spin > std::chrono::milliseconds(100)) {
      burst_spins = 0; poll_since = now;
    }
    last_spin = now;
    if (++burst_spins > 2048) {
      auto park = now - poll_since > std::chrono::seconds(2)
                      ? std::chrono::milliseconds(4)
                      : std::chrono::milliseconds(1);
      std::this_thread::sleep_for(park);
      last_spin = std::chrono::steady_clock::now();
    } else {
      std::this_thread::yield();
    }
  }
  c.gpr[RAX] = 0;
}
// VirtualAlloc family. Identity mode (device): real mmap, guest VA ==
// host VA. Returning the bump offset (0x150000000) unmapped faulted at
// dispatch 966 (write to base+0x28). Registry backs Free/Protect/Query.
struct VRegion { uint64_t base, size; uint32_t protect; bool committed; bool released = false; };
static uint64_t g_quarantine_bytes;
static void quarantine_log(uint64_t n) {
  uint64_t before = g_quarantine_bytes; g_quarantine_bytes += n;
  if ((before >> 26) != (g_quarantine_bytes >> 26))
    std::fprintf(stderr, "checkpoint quarantine bytes=%llu (guest free never unmaps)\n", (unsigned long long)g_quarantine_bytes);
}
static std::mutex& vregions_m() { static std::mutex m; return m; }
static std::vector<VRegion>& vregions() { static std::vector<VRegion> v; return v; }
static int host_prot(uint32_t p) {
#if defined(__unix__) || defined(__ANDROID__)
  // RW floor (device 2026-12-26 rip=0x1424cf394 recurrence):
  // guest VA must never become inaccessible -- NOACCESS/READONLY
  // downgrade via VirtualAlloc reserve/commit or VirtualProtect
  // faults teardown/UAF reads that are benign on Windows
  // committed heap, and recomp has no SEH delivery to recover.
  // Requested protect is still stored/reported via VirtualQuery.
  switch (p & 0xff) {
    case 0x01: case 0x02:
    case 0x04: case 0x08: return PROT_READ | PROT_WRITE;
    case 0x10: return PROT_EXEC;
    case 0x20: return PROT_READ | PROT_EXEC;
    case 0x40: case 0x80: return PROT_READ | PROT_WRITE | PROT_EXEC;
    default: return PROT_READ | PROT_WRITE;
  }
#else
  (void)p; return 0;
#endif
}
#if defined(__unix__) || defined(__ANDROID__)
// Windows VirtualAlloc returns 64 KiB-aligned bases (allocation
// granularity); mmap only guarantees the page. The guest allocator
// finds its 64 KiB page header with `ptr & ~0xFFFF` (free path
// 0x142587264), so a 4 KiB-aligned base sends header updates into
// unrelated memory. Over-map by 64 KiB and trim the slack.
static void* map_granular(void* hint, size_t size, int prot) {
  const uintptr_t kGran = 0x10000;
  // The rest of the last granule stays mapped: guest over-reads just
  // past a region were harmless before (neighbouring mappings).
  size = (size + kGran - 1) & ~(size_t)(kGran - 1);
  void* p = hint ? mmap(hint, size, prot, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0)
                 : MAP_FAILED;
  if (p != MAP_FAILED) {
    if (!((uintptr_t)p & (kGran - 1))) return p;
    munmap(p, size);
  }
  p = mmap(nullptr, size + kGran, prot, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
  if (p == MAP_FAILED) return p;
  uintptr_t base = (uintptr_t)p, al = (base + kGran - 1) & ~(kGran - 1);
  size_t head = al - base;  // 0..kGran-page, so the tail is never empty
  if (head) munmap(p, head);
  munmap((void*)(al + size), kGran - head);
  return (void*)al;
}
#endif
static void s_valloc(GuestCtx& c) {  // (addr,size,type,protect)
  uint64_t addr = c.gpr[RCX], raw = c.gpr[RDX];
  uint32_t type = (uint32_t)c.gpr[8], protect = (uint32_t)c.gpr[9];
  if (!raw || raw > (1ull << 40)) { set_last_error(kErrInvalidParameter); c.gpr[RAX] = 0; return; }
  uint64_t size = (raw + 0xfff) & ~0xfffull;
  if (!c.identity_mem) {  // flat guest memory: bump heap
    if (!c.bump) c.bump = 0x100000;
    if (c.bump + size > c.mem_size || c.bump + size < c.bump) { c.gpr[RAX] = 0; return; }
    std::memset(c.mem + c.bump, 0, (size_t)size);
    c.gpr[RAX] = c.bump; c.bump += size; return;
  }
#if defined(__unix__) || defined(__ANDROID__)
  bool commit = (type & 0x1000) != 0, reserve = (type & 0x2000) != 0;
  if (addr && commit && !reserve) {  // commit inside an existing reservation
    uint64_t page = addr & ~0xfffull;
    std::lock_guard<std::mutex> g(vregions_m());
    for (auto& r : vregions())
      if (page >= r.base && page + size <= r.base + r.size) {
        if (mprotect((void*)(uintptr_t)page, (size_t)size, host_prot(protect))) {
          set_last_error(kErrInvalidParameter); c.gpr[RAX] = 0; return;
        }
        r.committed = true; r.protect = protect; c.gpr[RAX] = page; return;
      }
    set_last_error(kErrInvalidParameter); c.gpr[RAX] = 0; return;
  }
  {
    // Reuse released VirtualAlloc regions before mapping a fresh
    // bionic VA range. MADV_DONTNEED/VirtualFree left the region
    // mapped only for teardown-race safety; the OS pages can be
    // restored and the guest region returned immediately.
    std::lock_guard<std::mutex> g(vregions_m());
    for (auto& r : vregions()) {
      if (!r.released || r.size < size) continue;
      if (addr && (r.base & ~0xffffull) != (addr & ~0xffffull)) continue;
      int prot = host_prot(protect);
      if (mprotect((void*)(uintptr_t)r.base, (size_t)r.size, prot))
        continue;
      madvise((void*)(uintptr_t)r.base, (size_t)r.size, MADV_NORMAL);
      std::memset((void*)(uintptr_t)r.base, 0, (size_t)size);
      r.size = size;
      r.protect = protect;
      r.committed = commit;
      r.released = false;
      c.gpr[RAX] = r.base;
      return;
    }
  }
  int prot = host_prot(protect);  // reserve stays RW-mapped (above)
  void* hint = addr ? (void*)(uintptr_t)(addr & ~0xffffull) : nullptr;
  // requested base taken or unaligned: any aligned base wins
  void* p = map_granular(hint, (size_t)size, prot);
  if (p == MAP_FAILED) { set_last_error(8); c.gpr[RAX] = 0; return; }  // ERROR_NOT_ENOUGH_MEMORY
  {
    std::lock_guard<std::mutex> g(vregions_m());
    vregions().push_back({(uint64_t)(uintptr_t)p, size, protect, commit});
  }
  c.gpr[RAX] = (uint64_t)(uintptr_t)p;
#else
  c.gpr[RAX] = alloc_guest(c, size);
#endif
}
static void s_vfree(GuestCtx& c) {  // (addr,size,freeType)
  uint64_t addr = c.gpr[RCX]; uint32_t type = (uint32_t)c.gpr[8];
  if (!addr) { set_last_error(kErrInvalidParameter); c.gpr[RAX] = 0; return; }
  if (!c.identity_mem) { c.gpr[RAX] = 1; return; }
#if defined(__unix__) || defined(__ANDROID__)
  std::lock_guard<std::mutex> g(vregions_m());
  for (auto it = vregions().begin(); it != vregions().end(); ++it) {
    if (addr >= it->base && addr < it->base + it->size) {
      if (type & 0x8000) {  // MEM_RELEASE: whole region, addr must be base
        if (addr != it->base) { set_last_error(kErrInvalidParameter); c.gpr[RAX] = 0; return; }
        // Quarantine, never munmap (device 2026-12-26 rip=0x1424cf394):
        // cleanup loop read [r13+0x3da0] right after deleting an array
        // element; the r13 object page was already unmapped. Guest
        // teardown races / use-after-free are benign while Windows heap
        // pages stay committed, but bionic munmap/free of mmap-backed
        // allocations makes the next field read fault. Keep VA mapped
        // RW, return physical pages via MADV_DONTNEED, mark released
        // so VirtualQuery reports MEM_FREE. Same policy as CRT free().
        madvise((void*)(uintptr_t)it->base, (size_t)it->size, MADV_DONTNEED);
        mprotect((void*)(uintptr_t)it->base, (size_t)it->size, PROT_READ | PROT_WRITE);
        it->committed = false; it->protect = 0x04; it->released = true;
        quarantine_log(it->size);
      } else if (type & 0x4000) {  // MEM_DECOMMIT: keep mapped (above)
        uint64_t page = addr & ~0xfffull;
        uint64_t n = c.gpr[RDX] ? ((c.gpr[RDX] + 0xfff) & ~0xfffull) : it->size - (page - it->base);
        madvise((void*)(uintptr_t)page, (size_t)n, MADV_DONTNEED);
        mprotect((void*)(uintptr_t)page, (size_t)n, PROT_READ | PROT_WRITE);
        quarantine_log(n);
        it->committed = false;
      }
      c.gpr[RAX] = 1; return;
    }
  }
  set_last_error(kErrInvalidParameter); c.gpr[RAX] = 0;
#else
  c.gpr[RAX] = 1;
#endif
}
static void s_vprotect(GuestCtx& c) {  // (addr,size,newProtect,oldOut)
  uint64_t page = c.gpr[RCX] & ~0xfffull;
  uint64_t size = ((c.gpr[RCX] + c.gpr[RDX] + 0xfff) & ~0xfffull) - page;
  if (!c.gpr[RDX]) { set_last_error(kErrInvalidParameter); c.gpr[RAX] = 0; return; }
  uint32_t old = 4;  // PAGE_READWRITE default for image/stack pages
  if (c.identity_mem) {
#if defined(__unix__) || defined(__ANDROID__)
    std::lock_guard<std::mutex> g(vregions_m());
    bool tracked = false;
    for (auto& r : vregions())
      if (page >= r.base && page < r.base + r.size) { old = r.protect; r.protect = (uint32_t)c.gpr[8]; tracked = true; }
    if (tracked && mprotect((void*)(uintptr_t)page, (size_t)size, host_prot((uint32_t)c.gpr[8]))) {
      set_last_error(kErrInvalidParameter); c.gpr[RAX] = 0; return;
    }
#endif
  }
  if (c.gpr[9]) guest_write(c, c.gpr[9], old);
  c.gpr[RAX] = 1;
}
static void s_vquery(GuestCtx& c) {  // (addr, buffer, length) -> bytes written
  uint64_t buf = c.gpr[RDX];
  if (c.gpr[8] < 48 || !guest_range(c, buf, 48)) { c.gpr[RAX] = 0; return; }
  uint64_t addr = c.gpr[RCX], base = addr & ~0xfffull, alloc_base = base;
  uint64_t region = 0x10000; uint32_t state = 0x1000, protect = 4, alloc_protect = 4, type = 0x20000;
  if (c.identity_mem) {
    std::lock_guard<std::mutex> g(vregions_m());
    for (auto& r : vregions())
      if (addr >= r.base && addr < r.base + r.size) {
        alloc_base = r.base; region = r.base + r.size - base;
        state = r.released ? 0x10000 : (r.committed ? 0x1000 : 0x2000);
        protect = r.committed ? r.protect : 1; alloc_protect = r.protect;
        break;
      }
  } else if (addr >= c.mem_size) {
    state = 0x10000; protect = 1; alloc_protect = 0; type = 0;
  } else region = c.mem_size - base;
  for (int i = 0; i < 48; i += 8) guest_write(c, buf + i, (uint64_t)0);
  guest_write(c, buf, base);
  guest_write(c, buf + 8, alloc_base);
  guest_write(c, buf + 16, alloc_protect);
  guest_write(c, buf + 24, region);
  guest_write(c, buf + 32, state);
  guest_write(c, buf + 36, protect);
  guest_write(c, buf + 40, type);
  c.gpr[RAX] = 48;
}

// --- M2 batch 2: CRT memory/string + sync + misc (census surface) ---
// A skipped copy or clear leaves stale data the game later trusts,
// so never do it silently.
static void span_refused(const char* fn, uint64_t at, uint64_t n) {
  static unsigned long logs = 0;
  if (logs++ < 64)
    std::fprintf(stderr, "checkpoint span_refused fn=%s at=0x%llx n=%llu\n",
                 fn, (unsigned long long)at, (unsigned long long)n);
}
static bool gcopy(GuestCtx& c, uint64_t d, uint64_t src, uint64_t n) {
  if (!n) return true;  // memmove(NULL, src, 0): dispatch 5341, bionic faults on null
  if (!guest_span_ok(c, d, n, true) || !guest_span_ok(c, src, n, false)) {
    span_refused("memcpy", d, n); return false;
  }
  std::memmove(c.mem + d, c.mem + src, (size_t)n); return true;
}
static void s_memcpy(GuestCtx& c) {
  // Null dst + zero count: caller dereferences the return (dispatch
  // 5343 mov [rsp+rbx+0x20]); hand back writable scratch, not null.
  if (!c.gpr[8] && !c.gpr[RCX]) { c.gpr[RAX] = alloc_guest(c, 64); return; }
  c.gpr[RAX] = gcopy(c, c.gpr[RCX], c.gpr[RDX], c.gpr[8]) ? c.gpr[RCX] : 0;
}
static void s_memset(GuestCtx& c) {
  if (!c.gpr[8]) { c.gpr[RAX] = c.gpr[RCX] ? c.gpr[RCX] : alloc_guest(c, 64); return; }
  if (!guest_span_ok(c, c.gpr[RCX], c.gpr[8], true)) {
    span_refused("memset", c.gpr[RCX], c.gpr[8]); c.gpr[RAX] = 0; return;
  }
  std::memset(c.mem + c.gpr[RCX], (int)c.gpr[RDX], (size_t)c.gpr[8]);
  c.gpr[RAX] = c.gpr[RCX];
}
// Bounded string scans (dispatch 11954180): unterminated guest
// buffers stop at the cap / first unmapped page and log.
constexpr uint64_t kStrScanCap = 1ull << 20;
static void str_scan_stop(const char* fn, uint64_t at, uint64_t scanned) {
  static unsigned long logs = 0;
  if (logs++ < 64)
    std::fprintf(stderr,
        "checkpoint string_scan_stop fn=%s at=0x%llx scanned=%llu "
        "(unterminated/unmapped guest buffer)\n",
        fn, (unsigned long long)at, (unsigned long long)scanned);
}
static void s_strlen(GuestCtx& c) {
  uint64_t n = 0; uint8_t b = 1;
  while (n < kStrScanCap && guest_read(c, c.gpr[RCX] + n, b) && b) n++;
  if (n >= kStrScanCap) str_scan_stop("strlen", c.gpr[RCX], n);
  c.gpr[RAX] = n;
}
static void s_strcmp(GuestCtx& c) {
  for (uint64_t i = 0; i < kStrScanCap; i++) { uint8_t a = 0, b = 0;
    bool oka = guest_read(c, c.gpr[RCX] + i, a);
    bool okb = guest_read(c, c.gpr[RDX] + i, b);
    if (!oka || !okb) { str_scan_stop("strcmp", c.gpr[RCX], i);
      c.gpr[RAX] = (uint64_t)(int64_t)((int)a - (int)b); return; }
    if (a != b || !a) { c.gpr[RAX] = (uint64_t)(int64_t)((int)a - (int)b); return; } }
  str_scan_stop("strcmp", c.gpr[RCX], kStrScanCap); c.gpr[RAX] = 0;
}
enum SyncKind { kGeneric, kEvent, kSemaphore, kThread, kMutex };
struct SyncObj {
  std::mutex m; std::condition_variable cv;  // event/semaphore/condvar state
  int kind = kGeneric;
  bool signaled = false; bool manual_reset = false;
  long count = 0; long sem_max = std::numeric_limits<long>::max();
  int waiters = 0; int pulse_tokens = 0;  // PulseEvent wake tokens
  // Mutex ownership (recursive; abandoned if owner thread exits).
  std::thread::id mutex_owner{}; int mutex_recursion = 0; bool mutex_abandoned = false;
  // SRW state: own reader/writer counts (std::mutex shared acquire was
  // exclusive and ReleaseSRWLockShared unlocked a mutex it might not
  // own -- UB; SRW release may also come from another thread).
  int srw_readers = 0; bool srw_writer = false; int srw_writer_waiters = 0;
  // SRW ownership for thread-exit release (was: writer owned by an
  // exiting thread leaked forever, every later acquire parked).
  std::thread::id srw_writer_owner{};
  std::unordered_map<std::thread::id, int> srw_reader_owners;
  // CriticalSection ownership (recursive, unlike SRW): guarded by cs_m.
  std::mutex cs_m; std::condition_variable cs_cv;
  // Threads parked on cs_cv / cv. bionic's notify is a syscall even
  // with nobody waiting, so releases check these first.
  int cs_waiters = 0; int srw_waiters = 0;
  bool cs_owned = false; std::thread::id cs_owner{}; int cs_recursion = 0;
  uint32_t cs_owner_tid = 0; uint64_t cs_owner_ret = 0;  // freeze forensics
  // Deadlock-steal guard: the stolen owner's later Leave must not
  // foreign-release the waiter's fresh ownership (see s_cs_leave).
  std::thread::id cs_stolen_owner{}; int cs_stolen_leaves = 0;
  // ConditionVariable wake tokens: a wake with no waiter is lost, as Win32.
  int cv_waiters = 0; int cv_tokens = 0;
  // Producer identity (waiter26 stall): who created this handle and
  // how often it was signaled, so a heartbeat waiter line can be
  // matched to its creation site + last producer in the same log.
  uint64_t created_ret = 0; uint32_t created_tid = 0;
  uint64_t self_key = 0;  // syncs() key, for lock-journal rollback
  uint64_t signal_count = 0; uint64_t consume_count = 0;
};
// Uncontended-lock shortcuts are opt-in with the fast call path; see
// fast_calls in tools/gen_runtime_support.c for why.
static bool fast_sync() {
  static const bool on =
      ::access("/sdcard/Download/dmc5-app/fast_calls", F_OK) == 0;
  return on;
}
static std::unordered_map<uint64_t, std::shared_ptr<SyncObj>>& syncs() {
  static std::unordered_map<uint64_t, std::shared_ptr<SyncObj>> m; return m;
}
static std::mutex& syncs_m() { static std::mutex m; return m; }
// Handles handed out by CreateEvent/CreateSemaphore, so CloseHandle only
// closes real handles and never a guest-address-keyed lock that collides.
static std::unordered_set<uint64_t>& live_handles() {
  static std::unordered_set<uint64_t> s; return s;
}
static std::shared_ptr<SyncObj> sync_at(uint64_t key, bool create = true) {
  // TLS direct-mapped cache (gameplay audit 2027-01-01: Enter+Leave
  // CS 2.08M each/30s, every call took global syncs_m + unordered_map
  // + shared_ptr refcount). Objects never erased from syncs(), so a
  // cached key->obj stays valid.
  struct Slot { uint64_t key = 0; std::shared_ptr<SyncObj> obj; };
  static thread_local Slot cache[256];
  Slot& sl = cache[(key >> 4) & 255];
  // Handles (<0x10000000) can be closed/erased: never cache them,
  // a stale TLS hit resurrects a closed event (host test).
  bool cacheable = key >= 0x10000000ull;
  if (cacheable && sl.key == key && sl.obj) return sl.obj;
  std::lock_guard<std::mutex> g(syncs_m());
  auto& m = syncs(); auto it = m.find(key);
  if (it != m.end()) {
    if (cacheable) { sl.key = key; sl.obj = it->second; }
    return it->second;
  }
  if (!create) return nullptr;
  auto o = std::make_shared<SyncObj>(); o->self_key = key;
  m[key] = o;
  if (cacheable) { sl.key = key; sl.obj = o; }
  return o;
}
// Raw-pointer variant for CS/SRW hot paths (audit 2027-01-02:
// Enter+Leave 2.08M each/30s paid shared_ptr atomic inc+dec on a
// shared control-block cache line per call). Guest-address keys
// are never erased from syncs(), so the raw pointer stays valid;
// handle keys must keep using sync_at.
static SyncObj* sync_at_raw(uint64_t key, bool create = true) {
  struct Slot { uint64_t key = 0; SyncObj* obj = nullptr; };
  static thread_local Slot cache[256];
  Slot& sl = cache[(key >> 4) & 255];
  if (key >= 0x10000000ull && sl.key == key && sl.obj) return sl.obj;
  auto o = sync_at(key, create);
  if (o && key >= 0x10000000ull) { sl.key = key; sl.obj = o.get(); }
  return o ? o.get() : nullptr;
}
static uint64_t next_handle() {
  static uint64_t h = 0x10000;
  std::lock_guard<std::mutex> g(syncs_m());
  uint64_t v = h += 0x10; live_handles().insert(v); return v;
}

// Lock journal (device 2027-01-01, lib 969a294, presents=5280
// Nero picture, then freeze): three sig11_recover return_0
// abandonments (1424af360/1424cebe0/1424cc6c0) were followed by
// every worker parked (render SleepConditionVariableCS, another
// thread EnterCriticalSection 0x700562f650, heartbeat waiters=32,
// presents stuck, audio pump alive). siglongjmp recovery abandons
// the faulting frame, so any CS/SRW/mutex it acquired is never
// released -- thread-exit cleanup exists, recovery had none.
// Journal every ownership change on this thread; gen support
// marks the journal at each guest dispatch, commits (compresses
// to net deltas) on normal return, and rolls back net acquires
// of the abandoned frame on recovery. Outer-frame locks (net
// acquires before the mark, or released inside the frame) are
// never touched/re-acquired: rollback only releases.
enum LockKind : uint8_t { kLockCs, kLockSrwEx, kLockSrwSh, kLockMutex };
struct LockEvent { uint64_t addr; int32_t delta; uint8_t kind; };
static thread_local std::vector<LockEvent> t_lock_journal;
static void lock_event(uint64_t addr, LockKind kind, int32_t delta) {
  if (addr && delta) t_lock_journal.push_back({addr, delta, (uint8_t)kind});
}

// Named kernel objects: same name+kind returns the existing object
// with ERROR_ALREADY_EXISTS, Open* finds it. Names were ignored, so a
// second Create/Open pair silently got a different event/semaphore.
static std::unordered_map<std::string, std::shared_ptr<SyncObj>>& named_objs() {
  static std::unordered_map<std::string, std::shared_ptr<SyncObj>> m; return m;
}
static std::string named_key_normalize(const std::string& key) {
  // "Local\name" and bare "name" are the same session object; the
  // split minted two events and producer/consumer never met.
  size_t colon = key.find(':');
  if (colon == std::string::npos) return key;
  std::string name = key.substr(colon + 1);
  if (name.rfind("local\\", 0) == 0) name = name.substr(6);
  return key.substr(0, colon + 1) + name;
}
template <typename Unit>
static std::string guest_name(GuestCtx& c, uint64_t at) {
  std::string n;
  if (!at) return n;
  for (uint64_t i = 0; i < 512; i++) {
    Unit v = 0;
    if (!guest_read(c, at + i * sizeof(Unit), v) || !v) break;
    n.push_back(v < 128 ? (char)std::tolower((int)v) : '?');
  }
  return n;
}
static uint64_t named_lookup(const std::string& key_in, bool* existed) {
  std::string key = named_key_normalize(key_in);
  std::lock_guard<std::mutex> g(syncs_m());
  auto it = named_objs().find(key);
  *existed = false;
  if (it == named_objs().end()) return 0;
  // Identity is the object, not the first handle: closing the
  // original while a dup stays live used to erase the name, and a
  // re-Create minted a second object (producer/consumer split).
  for (auto& kv : syncs())
    if (kv.second == it->second && live_handles().count(kv.first)) {
      *existed = true; return kv.first;
    }
  named_objs().erase(it);  // all handles closed: name dies with it
  return 0;
}
static void named_store(const std::string& key_in, uint64_t h) {
  if (key_in.empty()) return;
  std::lock_guard<std::mutex> g(syncs_m());
  auto it = syncs().find(h);
  if (it != syncs().end())
    named_objs()[named_key_normalize(key_in)] = it->second;
}
static bool run_pending_apcs(GuestCtx& c);  // defined with QueueUserAPC
// Guest return address of the current shim call ([rsp] at entry):
// names the exact guest wait site in heartbeat/wait dumps, so a
// stall tail identifies the waiter without an objdump round trip.
static uint64_t guest_ret(GuestCtx& c) {
  // Direct load in identity mode: probed guest_read (VMA scan)
  // ran on every uncontended CS Enter / SRW acquire just to
  // fill a forensic field (audit 2027-01-02). Guest stack is
  // mapped by construction at a shim call boundary.
  if (c.identity_mem && c.gpr[RSP] >= 0x10000) {
    uint64_t r; std::memcpy(&r, (void*)(uintptr_t)guest_untag(c.gpr[RSP]), 8);
    return r;
  }
  uint64_t r = 0; guest_read(c, c.gpr[RSP], r); return r;
}
static void create_event_impl(GuestCtx& c, bool manual, bool initial,
                              const std::string& name) {
  bool existed = false;
  std::string key = name.empty() ? name : "event:" + name;
  if (!key.empty()) {
    uint64_t h = named_lookup(key, &existed);
    if (existed) { set_last_error(183); c.gpr[RAX] = h; return; }  // ALREADY_EXISTS
  }
  uint64_t h = next_handle(); auto o = sync_at(h);
  {
    std::lock_guard<std::mutex> g(o->m);
    o->kind = kEvent; o->manual_reset = manual; o->signaled = initial;
    o->created_ret = guest_ret(c); o->created_tid = guest_current_tid();
  }
  // Log cap (device 2026-12-29 run_1: 630 sync_create of 5252
  // lines, tail was pure event creation at ret=0x1425338cd while
  // loading progressed presents=2280). Named objects always log;
  // unnamed first 64 + every 1000th with running count.
  { static std::atomic<int> create_logs{0};
    int n = create_logs.fetch_add(1) + 1;
    if (!name.empty() || n <= 64 || n % 1000 == 0)
      std::fprintf(stderr,
          "checkpoint sync_create kind=event handle=0x%llx manual=%d "
          "initial=%d ret=0x%llx tid=%u name=%s count=%d\n",
          (unsigned long long)h, manual ? 1 : 0, initial ? 1 : 0,
          (unsigned long long)o->created_ret, o->created_tid,
          name.empty() ? "-" : name.c_str(), n); }
  named_store(key, h);
  diag_wait_event(manual ? "CreateEventManual" : "CreateEventAuto", h,
                  initial ? "signaled" : "nonsignaled");
  c.gpr[RAX] = h;
}
static void s_create_event(GuestCtx& c) {  // (attr, manual, initial, nameW)
  create_event_impl(c, c.gpr[RDX] != 0, c.gpr[8] != 0,
                    guest_name<uint16_t>(c, c.gpr[9]));
}
static void s_create_event_a(GuestCtx& c) {
  create_event_impl(c, c.gpr[RDX] != 0, c.gpr[8] != 0,
                    guest_name<uint8_t>(c, c.gpr[9]));
}
static void s_create_event_ex(GuestCtx& c) {  // (attr,name,flags,access)
  uint32_t flags = (uint32_t)c.gpr[8];
  create_event_impl(c, (flags & 1) != 0, (flags & 2) != 0,
                    guest_name<uint16_t>(c, c.gpr[RDX]));
}
static std::atomic<int> g_signal_log{0};
static thread_local uint64_t t_signal_ret = 0;
bool signal_event_impl(uint64_t handle) {
  auto o = sync_at(handle, false);
  if (!o) return false;
  uint64_t handle_signals;
  { std::lock_guard<std::mutex> g(o->m);
    if (o->kind != kEvent && o->kind != kGeneric) return false;
    o->signaled = true; handle_signals = ++o->signal_count; }
  o->cv.notify_all();
  diag_wait_event("SetEvent", handle, "signaled");
  { int n = g_signal_log.fetch_add(1) + 1;
    // Cap was 64 then every 10000th: the LAST producer signal
    // before the waiter26 stall was invisible. Per-handle count +
    // every 1000th keeps the tail naming who signaled last.
    // Cap 128 hid the last producer signal before the stall
    // (wait_end signaled with no signal line, 2026-12-28 log).
    // 8192 lines is bounded and names caller tid/ret of the last
    // signal on every handle; beyond that every 1000th.
    if (n <= 512 || n % 1000 == 0)
      std::fprintf(stderr,
          "checkpoint signal_event handle=0x%llx count=%d "
          "handle_signals=%llu tid=%u ret=0x%llx\n",
          (unsigned long long)handle, n,
          (unsigned long long)handle_signals, guest_current_tid(),
          (unsigned long long)t_signal_ret); }
  return true;
}
static void s_set_event(GuestCtx& c) {
  t_signal_ret = guest_ret(c);
  c.gpr[RAX] = signal_event_impl(c.gpr[RCX]) ? 1 : 0;
  t_signal_ret = 0;
  if (!c.gpr[RAX]) set_last_error(kErrInvalidHandle);
}
static void s_reset_event(GuestCtx& c) {
  auto o = sync_at(c.gpr[RCX], false);
  bool ok = false;
  if (o) { std::lock_guard<std::mutex> g(o->m);
    if (o->kind == kEvent || o->kind == kGeneric) {
      o->signaled = false; o->pulse_tokens = 0; ok = true; } }
  if (!ok) set_last_error(kErrInvalidHandle);
  diag_wait_event("ResetEvent", c.gpr[RCX], ok ? "reset" : "invalid");
  c.gpr[RAX] = ok ? 1 : 0;
}
static void s_pulse_event(GuestCtx& c) {
  auto o = sync_at(c.gpr[RCX], false);
  bool ok = false;
  if (o) { std::lock_guard<std::mutex> g(o->m);
    if (o->kind == kEvent || o->kind == kGeneric) {
      // Wake current waiters: all for manual-reset, one for auto.
      // Keep pending tokens when nobody is waiting yet: our
      // scheduler timing lets Pulse land between the guest's queue
      // check and its Wait (lost wakeup -> Sleep(0) spin, presents=3
      // stall 2026-12-28). Tokens must ACCUMULATE, not overwrite:
      // device 2026-12-28 waiter26 run had 10 condvar workers and
      // every producer parked -- N wakes landing before the workers
      // slept collapsed to 1 token, so N-1 jobs had no woken worker
      // and the completion flag the pollers waited on never set.
      // A stale token only causes one spurious wake; the guest
      // rechecks its queue. Cap bounds a wake storm's spurious tail.
      if (o->manual_reset) {
        // One token per current waiter (min 1 pending): repeated
        // pulses must not manufacture wakes for future sleepers.
        long want = o->waiters ? o->waiters : 1;
        if (o->pulse_tokens < want) o->pulse_tokens = want;
      } else if (o->pulse_tokens < 1024) o->pulse_tokens++;
      ok = true; } }
  if (o) o->cv.notify_all();
  if (!ok) set_last_error(kErrInvalidHandle);
  diag_wait_event("PulseEvent", c.gpr[RCX], ok ? "pulsed" : "invalid");
  c.gpr[RAX] = ok ? 1 : 0;
}
// Wait predicate/consume by object kind. Thread handles are
// manual-reset (a second wait on an exited thread must return at
// once -- the old auto-reset consume made it block), mutex wait
// acquires ownership, semaphore decrements, auto-reset event clears.
static bool sync_ready(SyncObj& o) {  // o.m held
  switch (o.kind) {
    case kSemaphore: return o.count > 0;
    case kMutex: return o.mutex_recursion == 0 || o.mutex_abandoned ||
                        o.mutex_owner == std::this_thread::get_id();
    case kThread: return o.signaled;
    default: return o.signaled || o.pulse_tokens > 0;
  }
}
static uint32_t sync_consume(SyncObj& o) {  // o.m held, ready
  o.consume_count++;
  switch (o.kind) {
    case kSemaphore: o.count--; return 0;
    case kMutex: {
      uint32_t r = o.mutex_abandoned ? 0x80 : 0;  // WAIT_ABANDONED
      o.mutex_abandoned = false;
      o.mutex_owner = std::this_thread::get_id(); o.mutex_recursion++;
      lock_event(o.self_key, kLockMutex, 1);
      return r; }
    case kThread: return 0;  // never consumed
    default:
      if (o.pulse_tokens > 0 && !o.signaled) o.pulse_tokens--;
      else if (o.signaled && !o.manual_reset) o.signaled = false;
      return 0;
  }
}
static void wait_single_impl(GuestCtx& c, bool alertable) {
  auto o = sync_at(c.gpr[RCX], false);
  if (!o) { set_last_error(kErrInvalidHandle); c.gpr[RAX] = 0xffffffffull; return; }
  uint32_t ms = (uint32_t)c.gpr[RDX];
  { // Discriminator (trio 195/195/195, run_3): state+signals+consumed
    // at wait entry separates lost-latch from producer-stopped.
    static std::atomic<int> entry_logs{0};
    int entry_n = entry_logs.fetch_add(1) + 1;
    if (entry_n <= 64 || entry_n % 1000 == 0) {
      std::lock_guard<std::mutex> g(o->m);
      std::fprintf(stderr,
          "checkpoint wait_entry handle=0x%llx kind=%d state=%d "
          "manual=%d count=%ld signals=%llu consumed=%llu ms=%u "
          "tid=%u ret=0x%llx\n",
          (unsigned long long)c.gpr[RCX], o->kind,
          sync_ready(*o) ? 1 : 0, o->manual_reset ? 1 : 0, o->count,
          (unsigned long long)o->signal_count,
          (unsigned long long)o->consume_count, ms,
          guest_current_tid(), (unsigned long long)guest_ret(c));
    } }
  if (alertable && run_pending_apcs(c)) { c.gpr[RAX] = 0xc0; return; }
  uint64_t tok = diag_wait_begin(alertable ? "WaitForSingleObjectEx"
                                           : "WaitForSingleObject",
                                 c.gpr[RCX], ms, guest_ret(c));
  auto deadline = std::chrono::steady_clock::now() +
      std::chrono::milliseconds(ms == 0xffffffffu ? 0 : ms);
  uint32_t result = 0x102;  // WAIT_TIMEOUT
  for (;;) {
    {
      std::unique_lock<std::mutex> lk(o->m);
      o->waiters++;
      auto ready = [&] { return sync_ready(*o); };
      bool ok;
      if (alertable) {  // slice so queued APCs run (WAIT_IO_COMPLETION)
        auto slice = std::chrono::steady_clock::now() +
                     std::chrono::milliseconds(5);
        if (ms != 0xffffffffu && deadline < slice) slice = deadline;
        ok = o->cv.wait_until(lk, slice, ready);
      } else if (ms == 0xffffffffu) { o->cv.wait(lk, ready); ok = true; }
      else ok = o->cv.wait_until(lk, deadline, ready);
      o->waiters--;
      if (ok) result = sync_consume(*o);
    }
    if (result != 0x102) break;
    if (alertable && run_pending_apcs(c)) { result = 0xc0; break; }
    if (ms != 0xffffffffu &&
        std::chrono::steady_clock::now() >= deadline) break;
    if (!alertable) break;
  }
  diag_wait_end(tok, result == 0 ? "signaled" : result == 0x80 ? "abandoned"
                     : result == 0xc0 ? "apc" : "timeout");
  c.gpr[RAX] = result;
}
static void s_wait_single(GuestCtx& c) { wait_single_impl(c, false); }
static void s_wait_single_ex(GuestCtx& c) {  // (handle, ms, alertable)
  wait_single_impl(c, c.gpr[8] != 0);
}
static void create_sem_impl(GuestCtx& c, long initial, long maximum,
                            const std::string& name) {
  if (initial < 0 || maximum <= 0 || initial > maximum) {
    set_last_error(kErrInvalidParameter); c.gpr[RAX] = 0; return;
  }
  bool existed = false;
  std::string key = name.empty() ? name : "semaphore:" + name;
  if (!key.empty()) {
    uint64_t h = named_lookup(key, &existed);
    if (existed) { set_last_error(183); c.gpr[RAX] = h; return; }
  }
  uint64_t h = next_handle(); auto o = sync_at(h);
  { std::lock_guard<std::mutex> g(o->m);
    o->kind = kSemaphore; o->count = initial; o->sem_max = maximum;
    o->created_ret = guest_ret(c); o->created_tid = guest_current_tid(); }
  { static std::atomic<int> sem_create_logs{0};
    int n = sem_create_logs.fetch_add(1) + 1;
    if (!name.empty() || n <= 64 || n % 1000 == 0)
      std::fprintf(stderr,
          "checkpoint sync_create kind=semaphore handle=0x%llx initial=%ld "
          "max=%ld ret=0x%llx tid=%u name=%s count=%d\n",
          (unsigned long long)h, initial, maximum,
          (unsigned long long)o->created_ret, o->created_tid,
          name.empty() ? "-" : name.c_str(), n); }
  named_store(key, h);
  diag_wait_event("CreateSemaphore", h, "created");
  c.gpr[RAX] = h;
}
static void s_create_sem(GuestCtx& c) {  // (attr, initial, max, nameW)
  create_sem_impl(c, (long)(int32_t)c.gpr[RDX], (long)(int32_t)c.gpr[8],
                  guest_name<uint16_t>(c, c.gpr[9]));
}
static void s_create_sem_a(GuestCtx& c) {
  create_sem_impl(c, (long)(int32_t)c.gpr[RDX], (long)(int32_t)c.gpr[8],
                  guest_name<uint8_t>(c, c.gpr[9]));
}
static void s_create_sem_ex(GuestCtx& c) {  // (attr,initial,max,name,flags,access)
  uint64_t name = 0; guest_read(c, c.gpr[RSP] + 0x28, name);
  create_sem_impl(c, (long)(int32_t)c.gpr[RDX], (long)(int32_t)c.gpr[8],
                  guest_name<uint16_t>(c, name));
}
static void create_mutex_impl(GuestCtx& c, bool initial_owner,
                              const std::string& name) {
  bool existed = false;
  std::string key = name.empty() ? name : "mutex:" + name;
  if (!key.empty()) {
    uint64_t h = named_lookup(key, &existed);
    if (existed) { set_last_error(183); c.gpr[RAX] = h; return; }
  }
  uint64_t h = next_handle(); auto o = sync_at(h);
  { std::lock_guard<std::mutex> g(o->m);
    o->kind = kMutex;
    o->created_ret = guest_ret(c); o->created_tid = guest_current_tid();
    if (initial_owner) {
      o->mutex_owner = std::this_thread::get_id(); o->mutex_recursion = 1;
      lock_event(h, kLockMutex, 1);
    } }
  named_store(key, h);
  diag_wait_event("CreateMutex", h, initial_owner ? "owned" : "free");
  c.gpr[RAX] = h;
}
static void s_create_mutex(GuestCtx& c) {  // (attr, initialOwner, nameW)
  create_mutex_impl(c, c.gpr[RDX] != 0, guest_name<uint16_t>(c, c.gpr[8]));
}
static void s_create_mutex_a(GuestCtx& c) {
  create_mutex_impl(c, c.gpr[RDX] != 0, guest_name<uint8_t>(c, c.gpr[8]));
}
static void s_create_mutex_ex(GuestCtx& c) {  // (attr,name,flags,access)
  create_mutex_impl(c, (c.gpr[8] & 1) != 0,
                    guest_name<uint16_t>(c, c.gpr[RDX]));
}
static void s_release_mutex(GuestCtx& c) {
  auto o = sync_at(c.gpr[RCX], false);
  bool ok = false;
  if (o) { std::lock_guard<std::mutex> g(o->m);
    if (o->kind == kMutex && o->mutex_recursion > 0 &&
        o->mutex_owner == std::this_thread::get_id()) {
      if (--o->mutex_recursion == 0) o->cv.notify_all();
      lock_event(o->self_key, kLockMutex, -1);
      ok = true; } }
  if (!ok) set_last_error(kErrInvalidHandle);
  diag_wait_event("ReleaseMutex", c.gpr[RCX], ok ? "released" : "invalid");
  c.gpr[RAX] = ok ? 1 : 0;
}
template <typename Unit>
static void open_named_impl(GuestCtx& c, const char* kind) {
  // (access, inherit, name)
  std::string name = guest_name<Unit>(c, c.gpr[8]);
  bool existed = false;
  uint64_t h = name.empty() ? 0
      : named_lookup(std::string(kind) + ":" + name, &existed);
  if (!existed) { set_last_error(2); c.gpr[RAX] = 0; return; }  // FILE_NOT_FOUND
  uint64_t dup = next_handle();
  auto obj = sync_at(h);
  { std::lock_guard<std::mutex> g(syncs_m()); syncs()[dup] = obj; }
  diag_wait_event("OpenNamedObject", dup, kind);
  c.gpr[RAX] = dup;
}
static void s_open_event(GuestCtx& c) { open_named_impl<uint16_t>(c, "event"); }
static void s_open_event_a(GuestCtx& c) { open_named_impl<uint8_t>(c, "event"); }
static void s_open_sem(GuestCtx& c) { open_named_impl<uint16_t>(c, "semaphore"); }
static void s_open_sem_a(GuestCtx& c) { open_named_impl<uint8_t>(c, "semaphore"); }
static void s_open_mutex(GuestCtx& c) { open_named_impl<uint16_t>(c, "mutex"); }
static void s_open_mutex_a(GuestCtx& c) { open_named_impl<uint8_t>(c, "mutex"); }
static void s_release_sem(GuestCtx& c) {  // (handle, release_count, prev_out)
  auto o = sync_at(c.gpr[RCX], false);
  long release = (long)(int32_t)c.gpr[RDX];
  if (!o || (o->kind != kSemaphore && o->kind != kGeneric)) {
    set_last_error(kErrInvalidHandle); c.gpr[RAX] = 0; return; }
  if (release <= 0) { set_last_error(kErrInvalidParameter); c.gpr[RAX] = 0; return; }
  long prev;
  {
    std::lock_guard<std::mutex> g(o->m);
    if (o->count > o->sem_max - release) {
      set_last_error(kErrTooManyPosts); c.gpr[RAX] = 0; return;
    }
    prev = o->count; o->count += release;
  }
  if (c.gpr[8]) guest_write(c, c.gpr[8], (int32_t)prev);
  // Own counter (was sharing g_signal_log with signal_event, so
  // the two caps ate each other) + cap: run_1 had 727
  // release_semaphore lines. First 64 + every 1000th.
  { static std::atomic<int> release_logs{0};
    int n = release_logs.fetch_add(1) + 1;
    if (n <= 64 || n % 1000 == 0)
      std::fprintf(stderr,
                   "checkpoint release_semaphore handle=0x%llx prev=%ld now=%ld "
                   "tid=%u ret=0x%llx count=%d\n",
                   (unsigned long long)c.gpr[RCX], prev, prev + release,
                   guest_current_tid(), (unsigned long long)guest_ret(c), n); }
  diag_wait_event("ReleaseSemaphore", c.gpr[RCX], "released");
  o->cv.notify_all();
  c.gpr[RAX] = 1;
}
// SRWLock / CriticalSection / ConditionVariable keyed by guest address.
static void s_srw_init(GuestCtx& c) {
  auto o = sync_at(c.gpr[RCX]);
  bool live = false;
  { std::lock_guard<std::mutex> g(o->m);
    // Same ownership-steal as cs_init_live (scan 2027-01-01):
    // resetting a held SRW freed it under its owner, the owner's
    // release then cleared the NEXT owner's lock. Idle only.
    if (o->srw_readers || o->srw_writer || o->srw_waiters) live = true;
    else {
      o->srw_readers = 0; o->srw_writer = false; o->srw_writer_waiters = 0;
      o->srw_writer_owner = {}; o->srw_reader_owners.clear();
    } }
  if (live) {
    static std::atomic<int> logs{0};
    if (logs.fetch_add(1) < 64)
      std::fprintf(stderr,
          "checkpoint srw_init_live srw=0x%llx tid=%u ret=0x%llx "
          "action=keep_owner\n",
          (unsigned long long)c.gpr[RCX], guest_current_tid(),
          (unsigned long long)guest_ret(c));
  } else o->cv.notify_all();
  c.gpr[RAX] = 0;
}
static bool srw_acquire(SyncObj* o, bool shared,
                        bool try_only, uint64_t addr, uint64_t ret = 0) {
  std::unique_lock<std::mutex> lk(o->m);
  auto can = [&] { return shared ? (!o->srw_writer && !o->srw_writer_waiters)
                                 : (!o->srw_writer && !o->srw_readers); };
  if (try_only && !can()) return false;
  // Register only when actually contended: registering every
  // uncontended SRW acquire churned the waiter registry and evicted
  // real long waiters (presents stall evidence bug).
  uint64_t tok = 0;
  if (!try_only && !can()) {
    lk.unlock();
    tok = diag_wait_begin(
        shared ? "AcquireSRWLockShared" : "AcquireSRWLockExclusive",
        addr, 0xffffffffu, ret);
    lk.lock();
  }
  if (!can()) {
    o->srw_waiters++;
    if (!shared) o->srw_writer_waiters++;
    o->cv.wait(lk, can);
    if (!shared) o->srw_writer_waiters--;
    o->srw_waiters--;
  }
  if (shared) { o->srw_readers++;
                o->srw_reader_owners[std::this_thread::get_id()]++; }
  else { o->srw_writer = true;
         o->srw_writer_owner = std::this_thread::get_id(); }
  lock_event(addr, shared ? kLockSrwSh : kLockSrwEx, 1);
  lk.unlock();
  if (tok) diag_wait_end(tok, "acquired");
  return true;
}
static void srw_release(SyncObj* o, bool shared,
                        uint64_t addr) {
  bool waiting = false, owned = false;
  { std::lock_guard<std::mutex> g(o->m);
    // Win32 allows SRW release from another thread: always release,
    // journal only when this thread owned it (rollback owner-check
    // then prevents a double release after a foreign release).
    if (shared) { if (o->srw_readers > 0) o->srw_readers--;
      auto it = o->srw_reader_owners.find(std::this_thread::get_id());
      if (it != o->srw_reader_owners.end() && it->second > 0) {
        owned = true;
        if (--it->second <= 0) o->srw_reader_owners.erase(it);
      } }
    else { owned = o->srw_writer &&
             o->srw_writer_owner == std::this_thread::get_id();
           o->srw_writer = false; o->srw_writer_owner = {}; }
    waiting = o->srw_waiters > 0; }
  if (owned) lock_event(addr, shared ? kLockSrwSh : kLockSrwEx, -1);
  if (!waiting) return;  // no futex syscall, no trace lock
  o->cv.notify_all();
  diag_wait_event(shared ? "ReleaseSRWLockShared" : "ReleaseSRWLockExclusive",
                  addr, "released");
}
static void s_srw_acq_ex(GuestCtx& c) {
  srw_acquire(sync_at_raw(c.gpr[RCX]), false, false, c.gpr[RCX], guest_ret(c)); c.gpr[RAX] = 0; }
static void s_srw_acq_sh(GuestCtx& c) {
  srw_acquire(sync_at_raw(c.gpr[RCX]), true, false, c.gpr[RCX], guest_ret(c)); c.gpr[RAX] = 0; }
static void s_srw_try_ex(GuestCtx& c) {
  c.gpr[RAX] = srw_acquire(sync_at_raw(c.gpr[RCX]), false, true, c.gpr[RCX]) ? 1 : 0; }
static void s_srw_try_sh(GuestCtx& c) {
  c.gpr[RAX] = srw_acquire(sync_at_raw(c.gpr[RCX]), true, true, c.gpr[RCX]) ? 1 : 0; }
static void s_srw_rel_ex(GuestCtx& c) {
  auto* o = sync_at_raw(c.gpr[RCX], false);
  if (o) srw_release(o, false, c.gpr[RCX]); c.gpr[RAX] = 0; }
static void s_srw_rel_sh(GuestCtx& c) {
  auto* o = sync_at_raw(c.gpr[RCX], false);
  if (o) srw_release(o, true, c.gpr[RCX]); c.gpr[RAX] = 0; }
static void s_cs_init(GuestCtx& c) {
  auto o = sync_at(c.gpr[RCX]);
  bool live = false; uint32_t owner_tid = 0; int waiters = 0;
  { std::lock_guard<std::mutex> g(o->cs_m);
    // Address reuse: resetting a live CS stole ownership -- waiter
    // acquired, real owner Leave became non-owner no-op, and the
    // queue deadlocked (presents=4860 freeze, cs_leave_non_owner
    // right at the stall). Only reset an idle CS.
    if (o->cs_owned || o->cs_waiters) {
      live = true; owner_tid = o->cs_owner_tid; waiters = o->cs_waiters;
    } else { o->cs_owned = false; o->cs_recursion = 0; } }
  if (live) {
    static std::atomic<int> logs{0};
    if (logs.fetch_add(1) < 64)
      std::fprintf(stderr,
          "checkpoint cs_init_live cs=0x%llx owner_tid=%u waiters=%d "
          "tid=%u ret=0x%llx action=keep_owner\n",
          (unsigned long long)c.gpr[RCX], owner_tid, waiters,
          guest_current_tid(), (unsigned long long)guest_ret(c));
  } else o->cs_cv.notify_all();
  c.gpr[RAX] = 1;
}
// CriticalSection is recursive for the owning thread (SRW is not).
static uint64_t cs_deadlock_ms() {
  const char* e = std::getenv("DMC5_CS_DEADLOCK_MS");
  long v = e ? std::atol(e) : 0;
  return v > 0 ? (uint64_t)v : 15000;
}
static void cs_acquire(SyncObj* o, int recursion,
                       uint64_t addr = 0, uint64_t ret = 0) {
  std::unique_lock<std::mutex> lk(o->cs_m);
  auto me = std::this_thread::get_id();
  o->cs_waiters++;
  auto since = std::chrono::steady_clock::now();
  while (o->cs_owned && o->cs_owner != me) {
    if (o->cs_cv.wait_for(lk, std::chrono::seconds(1)) ==
        std::cv_status::no_timeout)
      continue;
    // Deadlock recovery (presents=7986 freeze, lib daa658c):
    // producer tid=8276 + worker 8232 parked EnterCriticalSection
    // 0x700a7e3390, every other worker condvar/event parked,
    // presents frozen 50s+, no cs_leave_non_owner -- the owner
    // itself was parked in an INFINITE shim wait, so it could
    // never Leave. Only steal when that cycle is proven: this
    // waiter starved past the threshold AND the owner is still
    // INFINITE-parked. Owner's later Leave is a logged non-owner
    // no-op. Recovery, not guest-root fix.
    auto blocked = std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::steady_clock::now() - since).count();
    uint64_t thresh = cs_deadlock_ms();
    if ((uint64_t)blocked < thresh || !o->cs_owner_tid ||
        o->cs_owner_tid == guest_current_tid())
      continue;
    uint32_t owner_tid = o->cs_owner_tid;
    uint64_t owner_ret = o->cs_owner_ret;
    int owner_recursion = o->cs_recursion;
    lk.unlock();
    bool owner_parked = diag_guest_waiting_infinite(owner_tid, thresh);
    lk.lock();
    if (!owner_parked || !o->cs_owned || o->cs_owner == me ||
        o->cs_owner_tid != owner_tid)
      continue;
    std::fprintf(stderr,
        "checkpoint cs_deadlock_recover cs=0x%llx owner_tid=%u "
        "owner_ret=0x%llx recursion=%d waiter_tid=%u blocked_ms=%lld "
        "action=force_release\n",
        (unsigned long long)addr, owner_tid,
        (unsigned long long)owner_ret, owner_recursion,
        guest_current_tid(), (long long)blocked);
    std::fflush(stderr);
    o->cs_stolen_owner = o->cs_owner;
    o->cs_stolen_leaves = owner_recursion > 0 ? owner_recursion : 1;
    o->cs_owned = false; o->cs_recursion = 0; o->cs_owner_tid = 0;
    o->cs_cv.notify_all();
  }
  o->cs_waiters--;
  o->cs_owned = true; o->cs_owner = me; o->cs_recursion = recursion;
  o->cs_owner_tid = guest_current_tid();
  o->cs_owner_ret = ret;  // was stale: only fast/try paths set it
}
static void s_cs_enter(GuestCtx& c) {
  auto* o = sync_at_raw(c.gpr[RCX]);
  {
    std::lock_guard<std::mutex> g(o->cs_m);
    auto me = std::this_thread::get_id();
    if (o->cs_owned && o->cs_owner == me) {
      o->cs_recursion++; lock_event(c.gpr[RCX], kLockCs, 1);
      c.gpr[RAX] = 0; return;
    }
    // Free lock: take it here. Wait tracking (global mutex, slot
    // scans, formatting) is only for threads that really block.
    if (!o->cs_owned && !o->cs_waiters) {  // no barging; diag only when blocking (FPS garbage: 5 global-mutex diag ops per uncontended Enter)
      o->cs_owned = true; o->cs_owner = me; o->cs_recursion = 1;
      o->cs_owner_tid = guest_current_tid();
      o->cs_owner_ret = guest_ret(c);
      lock_event(c.gpr[RCX], kLockCs, 1);
      c.gpr[RAX] = 0; return;
    }
  }
  // Contended CS waits were invisible in heartbeat (only 3 waiters
  // shown while 28 threads existed, presents=3 stall): register so
  // heartbeat names the CS address + guest ret of blocked threads.
  uint32_t owner_tid = 0; uint64_t owner_ret = 0;
  { std::lock_guard<std::mutex> g(o->cs_m);
    if (o->cs_owned) { owner_tid = o->cs_owner_tid;
                       owner_ret = o->cs_owner_ret; } }
  uint64_t tok = diag_wait_begin("EnterCriticalSection",
                                 c.gpr[RCX], 0xffffffffu, guest_ret(c));
  diag_wait_set_owner(tok, owner_tid, owner_ret);
  cs_acquire(o, 1, c.gpr[RCX], guest_ret(c));
  lock_event(c.gpr[RCX], kLockCs, 1);
  diag_wait_end(tok, "acquired");
  c.gpr[RAX] = 0;
}
static void s_cs_leave(GuestCtx& c) {
  auto* o = sync_at_raw(c.gpr[RCX], false);
  bool non_owner = false; uint32_t owner_tid = 0; int recursion = 0;
  uint64_t owner_ret = 0;
  bool stolen_leave = false;
  if (o) {
    std::lock_guard<std::mutex> g(o->cs_m);
    auto me = std::this_thread::get_id();
    if (o->cs_stolen_leaves > 0 && o->cs_stolen_owner == me &&
        !(o->cs_owned && o->cs_owner == me)) {
      // Deadlock recovery stole this CS from us; our Leave must
      // not foreign-release the waiter's fresh ownership.
      stolen_leave = true;
      if (--o->cs_stolen_leaves <= 0) o->cs_stolen_owner = {};
    } else if (o->cs_owned) {
      bool mine = o->cs_owner == me;
      if (!mine) {
        // Foreign Leave (presents=5685 freeze, lib 6324940):
        // 4 CS in the job array (stride 0x38) were Leave-d by a
        // thread that did not Enter them (ret 0x1424c7e2b vs
        // Enter ret 0x142500494), owners parked on condvars,
        // producer blocked Enter -- presents frozen 30s+ even
        // after deadlock recovery. Real Windows LeaveCritical-
        // Section does not check the owner thread: it decrements
        // recursion and releases/wakes regardless (same foreign-
        // release SRW already allowed here). Our non-owner no-op
        // kept those CS owned forever. Release like Windows;
        // journal only when this thread owned it, so sig11
        // rollback owner-check cannot double-release.
        non_owner = true;
        owner_tid = o->cs_owner_tid; recursion = o->cs_recursion;
        owner_ret = o->cs_owner_ret;
      }
      if (mine) lock_event(c.gpr[RCX], kLockCs, -1);
      if (--o->cs_recursion <= 0) {
        o->cs_owned = false; o->cs_recursion = 0; o->cs_owner_tid = 0;
        if (o->cs_waiters) o->cs_cv.notify_all();
      }
    }
  }
  (void)stolen_leave;
  if (non_owner) {
    static std::atomic<int> logs{0};
    if (logs.fetch_add(1) < 64)
      std::fprintf(stderr,
          "checkpoint cs_leave_non_owner cs=0x%llx tid=%u ret=0x%llx "
          "owner_tid=%u owner_ret=0x%llx recursion=%d action=foreign_release\n",
          (unsigned long long)c.gpr[RCX], guest_current_tid(),
          (unsigned long long)guest_ret(c), owner_tid,
          (unsigned long long)owner_ret, recursion);
  }
  c.gpr[RAX] = 0;
}
static void s_cs_try(GuestCtx& c) {  // TryEnterCriticalSection
  auto* o = sync_at_raw(c.gpr[RCX]);
  std::lock_guard<std::mutex> g(o->cs_m);
  auto me = std::this_thread::get_id();
  if (!o->cs_owned) { o->cs_owned = true; o->cs_owner = me; o->cs_recursion = 1;
    o->cs_owner_tid = guest_current_tid(); o->cs_owner_ret = guest_ret(c);
    lock_event(c.gpr[RCX], kLockCs, 1); c.gpr[RAX] = 1; }
  else if (o->cs_owner == me) { o->cs_recursion++;
    lock_event(c.gpr[RCX], kLockCs, 1); c.gpr[RAX] = 1; }
  else c.gpr[RAX] = 0;
}
static void s_cs_delete(GuestCtx& c) {
  // Erasing while waiters hold the object split the CS in two:
  // owner Leave found nothing, waiters parked forever, re-init at
  // the same address created an independent lock. Keep the object,
  // release + notify; a later init reuses the same identity.
  auto o = sync_at(c.gpr[RCX], false);
  if (o) {
    bool live = false; uint32_t owner_tid = 0;
    { std::lock_guard<std::mutex> g(o->cs_m);
      // Same ownership-steal as cs_init_live: deleting a held CS
      // freed it under its owner (presents=4860 freeze class).
      if (o->cs_owned || o->cs_waiters) {
        live = true; owner_tid = o->cs_owner_tid;
      } else { o->cs_owned = false; o->cs_recursion = 0; } }
    if (live) {
      static std::atomic<int> logs{0};
      if (logs.fetch_add(1) < 64)
        std::fprintf(stderr,
            "checkpoint cs_delete_live cs=0x%llx owner_tid=%u tid=%u "
            "ret=0x%llx action=keep_owner\n",
            (unsigned long long)c.gpr[RCX], owner_tid,
            guest_current_tid(), (unsigned long long)guest_ret(c));
    } else o->cs_cv.notify_all();
  }
  c.gpr[RAX] = 0;
}

// Net deltas of journal[mark:], first-seen order, zeros dropped.
static std::vector<LockEvent> lock_net_since(uint64_t mark) {
  std::vector<LockEvent> net;
  if (mark >= t_lock_journal.size()) return net;
  for (size_t i = (size_t)mark; i < t_lock_journal.size(); i++) {
    const LockEvent& e = t_lock_journal[i];
    bool merged = false;
    for (auto& n : net)
      if (n.addr == e.addr && n.kind == e.kind) {
        n.delta += e.delta; merged = true; break;
      }
    if (!merged) net.push_back(e);
  }
  net.erase(std::remove_if(net.begin(), net.end(),
                           [](const LockEvent& e) { return !e.delta; }),
            net.end());
  return net;
}
extern "C" uint64_t recomp_lock_journal_mark() {
  return t_lock_journal.size();
}
// Normal dispatch return: compress this frame's segment to net
// deltas so an outer frame's rollback still sees locks this frame
// left held, without the journal growing per lock operation.
extern "C" void recomp_lock_journal_commit(uint64_t mark) {
  if (mark >= t_lock_journal.size()) return;
  if (t_lock_journal.size() - (size_t)mark == 1) return;  // already net
  std::vector<LockEvent> net = lock_net_since(mark);
  t_lock_journal.resize((size_t)mark);
  t_lock_journal.insert(t_lock_journal.end(), net.begin(), net.end());
}
// Recovery return: release net acquires of the abandoned frame
// (owner-checked; a lock re-acquired by another thread after an
// in-frame release is left alone). Net releases of outer locks
// are logged, never re-acquired -- blocking in recovery is worse.
extern "C" int recomp_lock_journal_rollback(uint64_t mark) {
  std::vector<LockEvent> net = lock_net_since(mark);
  t_lock_journal.resize((size_t)std::min<uint64_t>(
      mark, t_lock_journal.size()));
  if (net.empty()) {
    // Log released=0 too (2027-01-01 crash run: 3 sig11_recover
    // lines, no rollback line at all -- net-empty vs rollback
    // never ran was unprovable from the log).
    std::fprintf(stderr,
        "checkpoint recover_lock_rollback released=0 "
        "outer_released=0 tid=%u locks=-\n", guest_current_tid());
    std::fflush(stderr);
    return 0;
  }
  auto me = std::this_thread::get_id();
  int released = 0, outer_released = 0;
  char addrs[192] = {0}; size_t at = 0;
  for (const LockEvent& e : net) {
    if (e.delta < 0) { outer_released += -e.delta; continue; }
    auto o = sync_at(e.addr, false);
    bool wake = false, wake_cs = false;
    if (o && e.kind == kLockCs) {
      std::lock_guard<std::mutex> g(o->cs_m);
      if (o->cs_owned && o->cs_owner == me) {
        o->cs_recursion -= e.delta;
        if (o->cs_recursion <= 0) {
          o->cs_owned = false; o->cs_recursion = 0; wake_cs = true;
        }
        released += e.delta;
      }
    } else if (o) {
      std::lock_guard<std::mutex> g(o->m);
      if (e.kind == kLockSrwEx && o->srw_writer &&
          o->srw_writer_owner == me) {
        o->srw_writer = false; o->srw_writer_owner = {};
        released += 1; wake = true;
      } else if (e.kind == kLockSrwSh) {
        auto it = o->srw_reader_owners.find(me);
        if (it != o->srw_reader_owners.end()) {
          int n = std::min({it->second, (int)e.delta, o->srw_readers});
          it->second -= n; o->srw_readers -= n;
          if (o->srw_readers < 0) o->srw_readers = 0;
          if (it->second <= 0) o->srw_reader_owners.erase(it);
          released += n; wake = n > 0;
        }
      } else if (e.kind == kLockMutex && o->kind == kMutex &&
                 o->mutex_recursion > 0 && o->mutex_owner == me) {
        o->mutex_recursion -= e.delta;
        released += e.delta;
        if (o->mutex_recursion <= 0) {
          o->mutex_recursion = 0; o->mutex_abandoned = true; wake = true;
        }
      }
    }
    if (wake) o->cv.notify_all();
    if (wake_cs) o->cs_cv.notify_all();
    if (at < sizeof(addrs) - 24)
      at += (size_t)std::snprintf(addrs + at, sizeof(addrs) - at,
          "%s%s:0x%llx%+d", at ? "," : "",
          e.kind == kLockCs ? "cs" : e.kind == kLockSrwEx ? "srw_ex"
          : e.kind == kLockSrwSh ? "srw_sh" : "mutex",
          (unsigned long long)e.addr, e.delta);
  }
  std::fprintf(stderr,
      "checkpoint recover_lock_rollback released=%d outer_released=%d "
      "tid=%u locks=%s\n", released, outer_released,
      guest_current_tid(), addrs);
  std::fflush(stderr);
  return released;
}
static void s_filetime(GuestCtx& c) {  // 100ns ticks since 1601, wall clock
  uint64_t ns = (uint64_t)std::chrono::duration_cast<std::chrono::nanoseconds>(
      std::chrono::system_clock::now().time_since_epoch()).count();
  guest_write(c, c.gpr[RCX], ns / 100 + 116444736000000000ull);
  c.gpr[RAX] = 0;
}
static void s_zero(GuestCtx& c) { c.gpr[RAX] = 0; }
static void s_heap(GuestCtx& c) { c.gpr[RAX] = 0x60000; }
static std::mutex& heap_ptrs_m() { static std::mutex m; return m; }
static std::unordered_set<uint64_t>& heap_ptrs() { static std::unordered_set<uint64_t> s; return s; }
static void s_heap_alloc(GuestCtx& c) {  // (heap, flags, size)
  uint64_t p = alloc_guest(c, c.gpr[8] ? c.gpr[8] : 16);
  if (p && c.identity_mem) { std::lock_guard<std::mutex> g(heap_ptrs_m()); heap_ptrs().insert(p); }
  if (!p && (c.gpr[RDX] & 4)) set_last_error(8);  // HEAP_GENERATE_EXCEPTIONS: still honest null
  c.gpr[RAX] = p;
}
static void s_heap_free(GuestCtx& c) {  // (heap, flags, ptr)
  uint64_t p = c.gpr[8];
  if (p) guest_free(c, p);
  c.gpr[RAX] = 1;
}

// ================= Phase F batch: CRT string/convert/utility/time ========
// Guest wchar_t is 16-bit; host wchar_t is not, so wide strings are handled
// as uint16_t units throughout. Invalid pointers fail closed (EINVAL /
// last-error) instead of faulting or pretending success.
static uint16_t towupper16(uint16_t ch) {
  if (ch >= 'a' && ch <= 'z') return ch - 32;
  if (ch >= 0xE0 && ch <= 0xFE && ch != 0xF7) return ch - 32;   // Latin-1
  if (ch == 0xFF) return 0x178;                                  // ÿ -> Ÿ
  if (ch >= 0x3B1 && ch <= 0x3C1) return ch - 32;                // Greek
  if (ch == 0x3C2) return 0x3A3;                                 // ς -> Σ
  if (ch >= 0x3C3 && ch <= 0x3CB) return ch - 32;
  if (ch >= 0x430 && ch <= 0x44F) return ch - 32;                // Cyrillic
  if (ch == 0x451) return 0x401;                                 // ё -> Ё
  return ch;
}
static uint16_t towlower16(uint16_t ch) {
  if (ch >= 'A' && ch <= 'Z') return ch + 32;
  if (ch >= 0xC0 && ch <= 0xDE && ch != 0xD7) return ch + 32;
  if (ch == 0x178) return 0xFF;
  if (ch >= 0x391 && ch <= 0x3A1) return ch + 32;
  if (ch >= 0x3A3 && ch <= 0x3AB) return ch + 32;
  if (ch >= 0x410 && ch <= 0x42F) return ch + 32;
  if (ch == 0x401) return 0x451;
  return ch;
}
template <typename Unit>
static bool get_unit(GuestCtx& c, uint64_t addr, uint64_t i, Unit& v) {
  if (i > (std::numeric_limits<uint64_t>::max)() / sizeof(Unit)) return false;
  return guest_read(c, addr + i * sizeof(Unit), v);
}
template <typename Unit>
static bool put_unit(GuestCtx& c, uint64_t addr, uint64_t i, Unit v) {
  if (i > (std::numeric_limits<uint64_t>::max)() / sizeof(Unit)) return false;
  return guest_write(c, addr + i * sizeof(Unit), v);
}
// Length in units, capped at max_units and at guest memory end.
template <typename Unit>
static uint64_t unit_len(GuestCtx& c, uint64_t addr, uint64_t max_units) {
  if (!addr || addr >= c.mem_size) return 0;
  // Identity mem_size is 2^48: cap the scan itself, guest_read
  // stops at the first unmapped page.
  uint64_t cap = std::min({max_units, kStrScanCap,
                           (uint64_t)(c.mem_size - addr) / sizeof(Unit)});
  uint64_t n = 0; Unit v = 1;
  while (n < cap && get_unit(c, addr, n, v) && v) n++;
  if (n >= cap && cap >= kStrScanCap) str_scan_stop("unit_len", addr, n);
  return n;
}
template <typename Unit>
static Unit fold_unit(Unit v) {  // case-fold for the *icmp family
  if (sizeof(Unit) == 1) return (v >= 'A' && v <= 'Z') ? (Unit)(v + 32) : v;
  return (Unit)towlower16((uint16_t)v);
}
template <typename Unit>
static void copy_units(GuestCtx& c, uint64_t dst, uint64_t src, uint64_t n) {
  for (uint64_t i = 0; i < n; i++) {
    Unit v = 0; if (!get_unit(c, src, i, v)) v = 0;
    if (!put_unit(c, dst, i, v)) return;
  }
}
// Secure-string core: returns 0 or an errno code (EINVAL/ERANGE/STRUNCATE),
// MSVC semantics including dst[0]=0 on error when dst is writable.
template <typename Unit>
static int secure_copy(GuestCtx& c, uint64_t dst, uint64_t dstsz, uint64_t src) {
  if (!dst || !dstsz) return EINVAL;
  if (!src) { put_unit<Unit>(c, dst, 0, 0); return EINVAL; }
  uint64_t len = unit_len<Unit>(c, src, dstsz);  // >= dstsz means too long
  if (len >= dstsz) { put_unit<Unit>(c, dst, 0, 0); return ERANGE; }
  if (!guest_range(c, dst, (size_t)(len + 1) * sizeof(Unit))) return EINVAL;
  copy_units<Unit>(c, dst, src, len + 1);
  return 0;
}
template <typename Unit>
static int secure_cat(GuestCtx& c, uint64_t dst, uint64_t dstsz, uint64_t src) {
  if (!dst || !dstsz) return EINVAL;
  if (!src) { put_unit<Unit>(c, dst, 0, 0); return EINVAL; }
  uint64_t dlen = unit_len<Unit>(c, dst, dstsz);
  if (dlen >= dstsz) { put_unit<Unit>(c, dst, 0, 0); return EINVAL; }  // unterminated
  uint64_t slen = unit_len<Unit>(c, src, dstsz);
  if (dlen + slen >= dstsz) { put_unit<Unit>(c, dst, 0, 0); return ERANGE; }
  if (!guest_range(c, dst, (size_t)(dlen + slen + 1) * sizeof(Unit))) return EINVAL;
  copy_units<Unit>(c, dst + dlen * sizeof(Unit), src, slen + 1);
  return 0;
}
template <typename Unit>
static int secure_ncopy(GuestCtx& c, uint64_t dst, uint64_t dstsz,
                        uint64_t src, uint64_t count) {
  if (!dst || !dstsz) return EINVAL;
  if (!src) { put_unit<Unit>(c, dst, 0, 0); return EINVAL; }
  bool truncate = count == (std::numeric_limits<uint64_t>::max)();  // _TRUNCATE
  uint64_t slen = unit_len<Unit>(c, src, truncate ? dstsz : count);
  uint64_t n = truncate ? slen : std::min(count, slen);
  if (n >= dstsz) {
    if (!truncate) { put_unit<Unit>(c, dst, 0, 0); return ERANGE; }
    if (!guest_range(c, dst, (size_t)dstsz * sizeof(Unit))) return EINVAL;
    copy_units<Unit>(c, dst, src, dstsz - 1);
    put_unit<Unit>(c, dst, dstsz - 1, 0);
    return 80;  // STRUNCATE
  }
  if (!guest_range(c, dst, (size_t)(n + 1) * sizeof(Unit))) return EINVAL;
  copy_units<Unit>(c, dst, src, n);
  put_unit<Unit>(c, dst, n, 0);
  return 0;
}
template <typename Unit>
static int secure_ncat(GuestCtx& c, uint64_t dst, uint64_t dstsz,
                       uint64_t src, uint64_t count) {
  if (!dst || !dstsz) return EINVAL;
  if (!src) { put_unit<Unit>(c, dst, 0, 0); return EINVAL; }
  uint64_t dlen = unit_len<Unit>(c, dst, dstsz);
  if (dlen >= dstsz) { put_unit<Unit>(c, dst, 0, 0); return EINVAL; }
  bool truncate = count == (std::numeric_limits<uint64_t>::max)();
  uint64_t room = dstsz - dlen - 1;  // units that fit before the NUL
  uint64_t slen = unit_len<Unit>(c, src, truncate ? room + 1 : count);
  uint64_t n = truncate ? slen : std::min(count, slen);
  if (n > room) {
    if (!truncate) { put_unit<Unit>(c, dst, 0, 0); return ERANGE; }
    copy_units<Unit>(c, dst + dlen * sizeof(Unit), src, room);
    put_unit<Unit>(c, dst, dstsz - 1, 0);
    return 80;  // STRUNCATE
  }
  copy_units<Unit>(c, dst + dlen * sizeof(Unit), src, n);
  put_unit<Unit>(c, dst, dlen + n, 0);
  return 0;
}
static void secure_result(GuestCtx& c, int e) {
  if (e) set_guest_errno(c, e);
  c.gpr[RAX] = (uint64_t)(int64_t)e;
}
static void s_strcpy_s(GuestCtx& c) { secure_result(c, secure_copy<uint8_t>(c, c.gpr[RCX], c.gpr[RDX], c.gpr[8])); }
static void s_wcscpy_s(GuestCtx& c) { secure_result(c, secure_copy<uint16_t>(c, c.gpr[RCX], c.gpr[RDX], c.gpr[8])); }
static void s_strcat_s(GuestCtx& c) { secure_result(c, secure_cat<uint8_t>(c, c.gpr[RCX], c.gpr[RDX], c.gpr[8])); }
static void s_wcscat_s(GuestCtx& c) { secure_result(c, secure_cat<uint16_t>(c, c.gpr[RCX], c.gpr[RDX], c.gpr[8])); }
static void s_strncpy_s(GuestCtx& c) { secure_result(c, secure_ncopy<uint8_t>(c, c.gpr[RCX], c.gpr[RDX], c.gpr[8], c.gpr[9])); }
static void s_wcsncpy_s(GuestCtx& c) { secure_result(c, secure_ncopy<uint16_t>(c, c.gpr[RCX], c.gpr[RDX], c.gpr[8], c.gpr[9])); }
static void s_wcsncat_s(GuestCtx& c) { secure_result(c, secure_ncat<uint16_t>(c, c.gpr[RCX], c.gpr[RDX], c.gpr[8], c.gpr[9])); }
// Plain bounded strings.
template <typename Unit>
static int64_t cmp_units(GuestCtx& c, uint64_t a, uint64_t b,
                         uint64_t n, bool fold) {
  if (!a || !b) return (!a && !b) ? 0 : (!a ? -1 : 1);
  uint64_t cap = std::min(n, kStrScanCap);
  for (uint64_t i = 0; i < cap; i++) {
    Unit x = 0, y = 0;
    bool okx = get_unit(c, a, i, x), oky = get_unit(c, b, i, y);
    if (!okx || !oky) { str_scan_stop("cmp_units", a, i);
      return (int64_t)x - (int64_t)y; }
    if (fold) { x = fold_unit(x); y = fold_unit(y); }
    if (x != y) return (int64_t)x - (int64_t)y;
    if (!x) return 0;
  }
  if (n > cap) str_scan_stop("cmp_units", a, cap);
  return 0;
}
static void s_strncmp(GuestCtx& c) { c.gpr[RAX] = (uint64_t)cmp_units<uint8_t>(c, c.gpr[RCX], c.gpr[RDX], c.gpr[8], false); }
static void s_wcsncmp(GuestCtx& c) { c.gpr[RAX] = (uint64_t)cmp_units<uint16_t>(c, c.gpr[RCX], c.gpr[RDX], c.gpr[8], false); }
static void s_strnicmp(GuestCtx& c) { c.gpr[RAX] = (uint64_t)cmp_units<uint8_t>(c, c.gpr[RCX], c.gpr[RDX], c.gpr[8], true); }
static void s_wcsnicmp(GuestCtx& c) { c.gpr[RAX] = (uint64_t)cmp_units<uint16_t>(c, c.gpr[RCX], c.gpr[RDX], c.gpr[8], true); }
static void s_stricmp(GuestCtx& c) { c.gpr[RAX] = (uint64_t)cmp_units<uint8_t>(c, c.gpr[RCX], c.gpr[RDX], ~0ull, true); }
static void s_wcsicmp(GuestCtx& c) { c.gpr[RAX] = (uint64_t)cmp_units<uint16_t>(c, c.gpr[RCX], c.gpr[RDX], ~0ull, true); }
template <typename Unit>
static void ncopy_plain(GuestCtx& c) {  // strncpy/wcsncpy: zero-pad to n
  uint64_t dst = c.gpr[RCX], src = c.gpr[RDX], n = c.gpr[8];
  if (dst && src && n && guest_range(c, dst, (size_t)std::min<uint64_t>(n, c.mem_size) * sizeof(Unit))) {
    uint64_t len = std::min(n, unit_len<Unit>(c, src, n));
    copy_units<Unit>(c, dst, src, len);
    for (uint64_t i = len; i < n; i++) if (!put_unit<Unit>(c, dst, i, 0)) break;
  }
  c.gpr[RAX] = dst;
}
static void s_strncpy(GuestCtx& c) { ncopy_plain<uint8_t>(c); }
static void s_wcsncpy(GuestCtx& c) { ncopy_plain<uint16_t>(c); }
static void s_wcsncat(GuestCtx& c) {  // append at most n units + NUL
  uint64_t dst = c.gpr[RCX], src = c.gpr[RDX], n = c.gpr[8];
  if (dst && src) {
    uint64_t dlen = unit_len<uint16_t>(c, dst, ~0ull);
    uint64_t add = std::min(n, unit_len<uint16_t>(c, src, n));
    copy_units<uint16_t>(c, dst + dlen * 2, src, add);
    put_unit<uint16_t>(c, dst, dlen + add, 0);
  }
  c.gpr[RAX] = dst;
}
static void s_strnlen(GuestCtx& c) { c.gpr[RAX] = unit_len<uint8_t>(c, c.gpr[RCX], c.gpr[RDX]); }
static void s_wcsnlen(GuestCtx& c) { c.gpr[RAX] = unit_len<uint16_t>(c, c.gpr[RCX], c.gpr[RDX]); }
static void wcs_case_inplace(GuestCtx& c, bool upper) {
  uint64_t s = c.gpr[RCX];
  if (s) {
    uint64_t len = unit_len<uint16_t>(c, s, ~0ull);
    for (uint64_t i = 0; i < len; i++) {
      uint16_t v = 0; get_unit(c, s, i, v);
      put_unit<uint16_t>(c, s, i, upper ? towupper16(v) : towlower16(v));
    }
  }
  c.gpr[RAX] = s;  // nullptr in, nullptr out (MSVC would invoke invalid-param)
}
static void s_wcsupr(GuestCtx& c) { wcs_case_inplace(c, true); }
static void s_wcslwr(GuestCtx& c) { wcs_case_inplace(c, false); }
// Character classification / case (C locale; wide adds Latin-1/Greek/Cyrillic).
static void s_toupper(GuestCtx& c) {
  int32_t ch = (int32_t)c.gpr[RCX];
  c.gpr[RAX] = (uint64_t)(int64_t)((ch >= 'a' && ch <= 'z') ? ch - 32 : ch);
}
static void s_towupper(GuestCtx& c) {
  int32_t ch = (int32_t)c.gpr[RCX];
  c.gpr[RAX] = (uint64_t)(int64_t)(ch < 0 ? ch : towupper16((uint16_t)ch));
}
static void s_towlower(GuestCtx& c) {
  int32_t ch = (int32_t)c.gpr[RCX];
  c.gpr[RAX] = (uint64_t)(int64_t)(ch < 0 ? ch : towlower16((uint16_t)ch));
}
static void s_isalpha(GuestCtx& c) {
  int32_t ch = (int32_t)c.gpr[RCX];
  c.gpr[RAX] = (ch >= 'A' && ch <= 'Z') || (ch >= 'a' && ch <= 'z') ? 1 : 0;
}
static void s_isdigit(GuestCtx& c) {
  int32_t ch = (int32_t)c.gpr[RCX];
  c.gpr[RAX] = (ch >= '0' && ch <= '9') ? 1 : 0;
}
static void s_iswspace(GuestCtx& c) {
  uint32_t ch = (uint32_t)c.gpr[RCX];
  bool ws = ch == ' ' || (ch >= '\t' && ch <= '\r') || ch == 0x85 || ch == 0xA0 ||
            ch == 0x1680 || (ch >= 0x2000 && ch <= 0x200A) || ch == 0x2028 ||
            ch == 0x2029 || ch == 0x202F || ch == 0x205F || ch == 0x3000;
  c.gpr[RAX] = ws ? 1 : 0;
}
// ---- Conversions. Windows long/unsigned long are 32-bit. ----
template <typename Unit>
static uint64_t parse_int(GuestCtx& c, uint64_t str, uint64_t endptr_arg,
                          int base, bool is_signed, int bits) {
  auto finish = [&](uint64_t result, uint64_t consumed) {
    if (endptr_arg) guest_write(c, endptr_arg, str + consumed * sizeof(Unit));
    return result;
  };
  if (!str) { set_guest_errno(c, EINVAL); return finish(0, 0); }
  if (base == 1 || base < 0 || base > 36) {
    set_guest_errno(c, EINVAL); return finish(0, 0);
  }
  uint64_t i = 0; Unit v = 0;
  auto peek = [&](uint64_t k) -> uint32_t {
    Unit u = 0; return get_unit(c, str, k, u) ? (uint32_t)u : 0;
  };
  while (peek(i) == ' ' || (peek(i) >= '\t' && peek(i) <= '\r')) i++;
  bool neg = false;
  if (peek(i) == '+' || peek(i) == '-') { neg = peek(i) == '-'; i++; }
  if ((base == 0 || base == 16) && peek(i) == '0' &&
      (peek(i + 1) == 'x' || peek(i + 1) == 'X')) {
    uint32_t d = peek(i + 2);
    bool hex = (d >= '0' && d <= '9') || (d >= 'a' && d <= 'f') || (d >= 'A' && d <= 'F');
    if (hex) { base = 16; i += 2; }
  }
  if (base == 0) base = peek(i) == '0' ? 8 : 10;
  uint64_t pos_limit = bits == 64 ? (uint64_t)INT64_MAX : (uint64_t)INT32_MAX;
  uint64_t limit = is_signed ? (neg ? pos_limit + 1 : pos_limit)
                             : (bits == 64 ? ~0ull : 0xFFFFFFFFull);
  uint64_t mag = 0; bool any = false, overflow = false;
  for (;; i++) {
    uint32_t ch = peek(i); int digit;
    if (ch >= '0' && ch <= '9') digit = (int)ch - '0';
    else if (ch >= 'a' && ch <= 'z') digit = (int)ch - 'a' + 10;
    else if (ch >= 'A' && ch <= 'Z') digit = (int)ch - 'A' + 10;
    else break;
    if (digit >= base) break;
    any = true;
    if (!overflow) {
      if (mag > (limit - (uint64_t)digit) / (uint64_t)base) { overflow = true; mag = limit; }
      else mag = mag * (uint64_t)base + (uint64_t)digit;
    }
  }
  (void)v;
  if (!any) return finish(0, 0);  // endptr = original, errno untouched
  if (overflow) set_guest_errno(c, ERANGE);
  uint64_t result;
  if (is_signed) result = neg ? (uint64_t)(-(int64_t)mag) : mag;
  else result = neg ? (bits == 64 ? ~mag + 1 : (uint64_t)(uint32_t)(0u - (uint32_t)mag)) : mag;
  if (bits == 32 && is_signed) result = (uint64_t)(int64_t)(int32_t)result;
  return finish(result, i);
}
static void s_strtol(GuestCtx& c) { c.gpr[RAX] = parse_int<uint8_t>(c, c.gpr[RCX], c.gpr[RDX], (int32_t)c.gpr[8], true, 32); }
static void s_wcstol(GuestCtx& c) { c.gpr[RAX] = parse_int<uint16_t>(c, c.gpr[RCX], c.gpr[RDX], (int32_t)c.gpr[8], true, 32); }
static void s_strtoul(GuestCtx& c) { c.gpr[RAX] = parse_int<uint8_t>(c, c.gpr[RCX], c.gpr[RDX], (int32_t)c.gpr[8], false, 32); }
static void s_wcstoul(GuestCtx& c) { c.gpr[RAX] = parse_int<uint16_t>(c, c.gpr[RCX], c.gpr[RDX], (int32_t)c.gpr[8], false, 32); }
static void s_strtoui64(GuestCtx& c) { c.gpr[RAX] = parse_int<uint8_t>(c, c.gpr[RCX], c.gpr[RDX], (int32_t)c.gpr[8], false, 64); }
static void s_wcstoui64(GuestCtx& c) { c.gpr[RAX] = parse_int<uint16_t>(c, c.gpr[RCX], c.gpr[RDX], (int32_t)c.gpr[8], false, 64); }
static void s_wcstoi64(GuestCtx& c) { c.gpr[RAX] = parse_int<uint16_t>(c, c.gpr[RCX], c.gpr[RDX], (int32_t)c.gpr[8], true, 64); }
static void s_atoi(GuestCtx& c) {  // overflow clamps (C leaves it undefined)
  c.gpr[RAX] = parse_int<uint8_t>(c, c.gpr[RCX], 0, 10, true, 32);
}
static void s_atol(GuestCtx& c) { s_atoi(c); }
template <typename Unit>
static void atof_impl(GuestCtx& c) {
  std::string s;
  for (uint64_t i = 0; c.gpr[RCX] && i < 8192; i++) {
    Unit v = 0;
    if (!get_unit(c, c.gpr[RCX], i, v) || !v || v >= 128) break;
    s.push_back((char)v);
  }
  errno = 0;
  double d = std::strtod(s.c_str(), nullptr);
  if (errno == ERANGE) set_guest_errno(c, ERANGE);
  std::memset(c.ymm[0], 0, 32);
  std::memcpy(c.ymm[0], &d, sizeof(d));  // Win64 double return: xmm0
}
static void s_atof(GuestCtx& c) { atof_impl<uint8_t>(c); }
static void s_wtof(GuestCtx& c) { atof_impl<uint16_t>(c); }
static void s_itow_s(GuestCtx& c) {  // (value, buf, size, radix)
  int32_t value = (int32_t)c.gpr[RCX];
  uint64_t buf = c.gpr[RDX], size = c.gpr[8];
  int radix = (int32_t)c.gpr[9];
  if (!buf || !size || radix < 2 || radix > 36) {
    if (buf && size) put_unit<uint16_t>(c, buf, 0, 0);
    secure_result(c, EINVAL); return;
  }
  bool neg = radix == 10 && value < 0;  // other radices: value is unsigned
  uint32_t mag = neg ? (uint32_t)(-(int64_t)value) : (uint32_t)value;
  char digits[40]; int nd = 0;
  do {
    int d = (int)(mag % (uint32_t)radix);
    digits[nd++] = (char)(d < 10 ? '0' + d : 'a' + d - 10);
    mag /= (uint32_t)radix;
  } while (mag);
  uint64_t need = (uint64_t)nd + (neg ? 1 : 0) + 1;
  if (need > size) { put_unit<uint16_t>(c, buf, 0, 0); secure_result(c, ERANGE); return; }
  uint64_t at = 0;
  if (neg) put_unit<uint16_t>(c, buf, at++, '-');
  while (nd) put_unit<uint16_t>(c, buf, at++, (uint16_t)digits[--nd]);
  put_unit<uint16_t>(c, buf, at, 0);
  secure_result(c, 0);
}
// ---- Utility / math / runtime ----
static uint64_t xmm0_bits(GuestCtx& c) {
  uint64_t bits; std::memcpy(&bits, c.ymm[0], 8); return bits;
}
static void s_fpclass(GuestCtx& c) {  // _FPCLASS_* flags for double in xmm0
  uint64_t b = xmm0_bits(c);
  bool sign = (b >> 63) != 0;
  uint64_t exp = (b >> 52) & 0x7FF, frac = b & ((1ull << 52) - 1);
  int r;
  if (exp == 0x7FF)
    r = frac ? ((frac & (1ull << 51)) ? 0x0002 : 0x0001)  // QNAN / SNAN
             : (sign ? 0x0004 : 0x0200);                  // NINF / PINF
  else if (exp == 0)
    r = frac ? (sign ? 0x0010 : 0x0080)                   // ND / PD
             : (sign ? 0x0020 : 0x0040);                  // NZ / PZ
  else
    r = sign ? 0x0008 : 0x0100;                           // NN / PN
  c.gpr[RAX] = (uint64_t)r;
}
static void s_finite(GuestCtx& c) {
  c.gpr[RAX] = (((xmm0_bits(c) >> 52) & 0x7FF) != 0x7FF) ? 1 : 0;
}
static void s_ldiv(GuestCtx& c) {  // ldiv_t {long quot, rem} packs into rax
  int32_t a = (int32_t)c.gpr[RCX], b = (int32_t)c.gpr[RDX];
  int32_t quot = 0, rem = 0;
  if (b == 0) set_guest_errno(c, EDOM);  // C: undefined; fail soft, no trap
  else if (a == INT32_MIN && b == -1) { quot = INT32_MIN; rem = 0; }
  else { quot = a / b; rem = a % b; }    // truncates toward zero
  c.gpr[RAX] = (uint64_t)(uint32_t)quot | ((uint64_t)(uint32_t)rem << 32);
}
static void s_rand(GuestCtx& c) {  // MSVC UCRT rand: per-thread LCG, seed 1
  static thread_local uint32_t seed = 1;
  seed = seed * 214013u + 2531011u;
  c.gpr[RAX] = (seed >> 16) & 0x7FFF;
}
static void s_errno(GuestCtx& c) { c.gpr[RAX] = errno_slot(c); }
// Guest comparator callbacks for bsearch/qsort: resolve a guest VA or RVA
// to a registered lifted function. No registered comparator = honest
// failure (log + no result), never a guessed ordering.
static GuestFn resolve_guest_fn(GuestCtx& c, uint64_t addr) {
  if (GuestFn f = find_guest_fn(addr)) return f;
  if (c.image_base && addr >= c.image_base)
    return find_guest_fn(addr - c.image_base);
  return nullptr;
}
static int call_cmp(GuestCtx& c, GuestFn cmp, uint64_t a, uint64_t b) {
  uint64_t saved_gpr[16]; uint8_t saved_ymm[16][32]; uint32_t saved_flags = c.eflags;
  std::memcpy(saved_gpr, c.gpr, sizeof(saved_gpr));
  std::memcpy(saved_ymm, c.ymm, sizeof(saved_ymm));
  c.gpr[RCX] = a; c.gpr[RDX] = b;
  cmp(c);
  int32_t r = (int32_t)c.gpr[RAX];
  std::memcpy(c.gpr, saved_gpr, sizeof(saved_gpr));
  std::memcpy(c.ymm, saved_ymm, sizeof(saved_ymm));
  c.eflags = saved_flags;
  return r;
}
static void s_bsearch(GuestCtx& c) {  // (key, base, num, size, cmp[stack])
  uint64_t key = c.gpr[RCX], base = c.gpr[RDX], num = c.gpr[8], size = c.gpr[9];
  uint64_t cmp_addr = 0;
  guest_read(c, c.gpr[RSP] + 0x28, cmp_addr);
  GuestFn cmp = resolve_guest_fn(c, cmp_addr);
  c.gpr[RAX] = 0;
  if (!cmp || !key || !base || !size || num > c.mem_size / size ||
      !guest_range(c, base, (size_t)(num * size))) {
    if (!cmp) DMC5RT_LOG("dmc5rt", "[shim] bsearch: comparator not a registered guest fn");
    return;
  }
  uint64_t lo = 0, hi = num;
  while (lo < hi) {
    uint64_t mid = lo + (hi - lo) / 2;
    int r = call_cmp(c, cmp, key, base + mid * size);
    if (r == 0) { c.gpr[RAX] = base + mid * size; return; }
    if (r < 0) hi = mid; else lo = mid + 1;
  }
}
static void s_qsort(GuestCtx& c) {  // (base, num, size, cmp)
  uint64_t base = c.gpr[RCX], num = c.gpr[RDX], size = c.gpr[8];
  GuestFn cmp = resolve_guest_fn(c, c.gpr[9]);
  c.gpr[RAX] = 0;
  if (!cmp || !base || !size || num < 2) {
    if (!cmp && num >= 2)
      DMC5RT_LOG("dmc5rt", "[shim] qsort: comparator not a registered guest fn");
    return;
  }
  if (num > c.mem_size / size || !guest_range(c, base, (size_t)(num * size))) return;
  std::vector<uint64_t> idx((size_t)num);
  for (uint64_t i = 0; i < num; i++) idx[(size_t)i] = i;
  std::sort(idx.begin(), idx.end(), [&](uint64_t a, uint64_t b) {
    return call_cmp(c, cmp, base + a * size, base + b * size) < 0;
  });
  std::vector<uint8_t> tmp(c.mem + base, c.mem + base + num * size);
  for (uint64_t i = 0; i < num; i++)
    std::memcpy(c.mem + base + i * size, tmp.data() + idx[(size_t)i] * size, (size_t)size);
}
// ---- Time ----
static int64_t days_from_civil(int64_t y, unsigned m, unsigned d) {
  y -= m <= 2;
  int64_t era = (y >= 0 ? y : y - 399) / 400;
  unsigned yoe = (unsigned)(y - era * 400);
  unsigned doy = (153 * (m + (m > 2 ? -3 : 9)) + 2) / 5 + d - 1;
  unsigned doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
  return era * 146097 + (int64_t)doe - 719468;  // days since 1970-01-01
}
static void civil_from_days(int64_t z, int64_t& y, unsigned& m, unsigned& d) {
  z += 719468;
  int64_t era = (z >= 0 ? z : z - 146096) / 146097;
  unsigned doe = (unsigned)(z - era * 146097);
  unsigned yoe = (doe - doe / 1460 + doe / 36524 - doe / 146096) / 365;
  y = (int64_t)yoe + era * 400;
  unsigned doy = doe - (365 * yoe + yoe / 4 - yoe / 100);
  unsigned mp = (5 * doy + 2) / 153;
  d = doy - (153 * mp + 2) / 5 + 1;
  m = mp + (mp < 10 ? 3 : -9);
  y += m <= 2;
}
static void s_time64(GuestCtx& c) {
  int64_t sec = (int64_t)std::chrono::duration_cast<std::chrono::seconds>(
      std::chrono::system_clock::now().time_since_epoch()).count();
  if (c.gpr[RCX]) guest_write(c, c.gpr[RCX], sec);
  c.gpr[RAX] = (uint64_t)sec;
}
static void s_gmtime64(GuestCtx& c) {  // MSVC range: 1970..3000, else nullptr
  int64_t t = 0;
  if (!c.gpr[RCX] || !guest_read(c, c.gpr[RCX], t) || t < 0) {
    set_guest_errno(c, EINVAL); c.gpr[RAX] = 0; return;
  }
  std::time_t tt = (std::time_t)t;
  std::tm tm{};
#ifdef _WIN32
  if (gmtime_s(&tm, &tt) != 0) { set_guest_errno(c, EINVAL); c.gpr[RAX] = 0; return; }
#else
  if (!gmtime_r(&tt, &tm)) { set_guest_errno(c, EINVAL); c.gpr[RAX] = 0; return; }
#endif
  if (tm.tm_year + 1900 > 3000) { set_guest_errno(c, EINVAL); c.gpr[RAX] = 0; return; }
  uint64_t at = alloc_guest(c, 64);
  if (!at) { set_guest_errno(c, ENOMEM); c.gpr[RAX] = 0; return; }
  int32_t fields[9] = {tm.tm_sec, tm.tm_min, tm.tm_hour, tm.tm_mday, tm.tm_mon,
                       tm.tm_year, tm.tm_wday, tm.tm_yday, tm.tm_isdst};
  for (int i = 0; i < 9; i++) guest_write(c, at + i * 4, fields[i]);
  c.gpr[RAX] = at;
}
static void s_filetime_to_systime(GuestCtx& c) {
  uint64_t ft = 0;
  if (!c.gpr[RCX] || !c.gpr[RDX] || !guest_read(c, c.gpr[RCX], ft) ||
      !guest_range(c, c.gpr[RDX], 16)) {
    set_last_error(kErrInvalidParameter); c.gpr[RAX] = 0; return;
  }
  uint64_t days = ft / 864000000000ull, rem = ft % 864000000000ull;
  int64_t year; unsigned month, day;
  civil_from_days((int64_t)days - 134774, year, month, day);  // 1601 -> 1970 epoch
  uint16_t st[8] = {(uint16_t)year, (uint16_t)month,
                    (uint16_t)((days + 1) % 7),  // 1601-01-01 was a Monday
                    (uint16_t)day, (uint16_t)(rem / 36000000000ull),
                    (uint16_t)((rem / 600000000ull) % 60),
                    (uint16_t)((rem / 10000000ull) % 60),
                    (uint16_t)((rem % 10000000ull) / 10000)};
  for (int i = 0; i < 8; i++) guest_write(c, c.gpr[RDX] + i * 2, st[i]);
  c.gpr[RAX] = 1;
}
static bool local_offset_seconds(int64_t unix_sec, int64_t& offset) {
  std::time_t tt = (std::time_t)unix_sec;
  std::tm tm{};
#ifdef _WIN32
  if (localtime_s(&tm, &tt) != 0) return false;
#else
  if (!localtime_r(&tt, &tm)) return false;
#endif
  int64_t local = days_from_civil(tm.tm_year + 1900, (unsigned)tm.tm_mon + 1,
                                  (unsigned)tm.tm_mday) * 86400 +
                  tm.tm_hour * 3600 + tm.tm_min * 60 + tm.tm_sec;
  offset = local - unix_sec;
  return true;
}
static bool ft_add_seconds(uint64_t ft, int64_t delta_sec, uint64_t& out) {
  int64_t ticks = delta_sec * 10000000ll;
  if (ticks < 0 && ft < (uint64_t)(-ticks)) return false;
  if (ticks > 0 && ft > ~0ull - (uint64_t)ticks) return false;
  out = ft + (uint64_t)ticks;
  return true;
}
static void ft_convert_local(GuestCtx& c, bool to_local) {
  uint64_t ft = 0, out = 0;
  int64_t offset = 0;
  bool ok = c.gpr[RCX] && c.gpr[RDX] && guest_read(c, c.gpr[RCX], ft) &&
            guest_range(c, c.gpr[RDX], 8);
  if (ok) {
    int64_t unix_sec = (int64_t)(ft / 10000000ull) - 11644473600ll;
    ok = local_offset_seconds(unix_sec, offset);
    if (ok && !to_local) {  // refine: offset at the UTC instant, not local
      uint64_t guess = 0;
      if (ft_add_seconds(ft, -offset, guess)) {
        int64_t unix2 = (int64_t)(guess / 10000000ull) - 11644473600ll;
        int64_t offset2 = offset;
        if (local_offset_seconds(unix2, offset2)) offset = offset2;
      }
    }
    if (ok) ok = ft_add_seconds(ft, to_local ? offset : -offset, out);
  }
  if (!ok) { set_last_error(kErrInvalidParameter); c.gpr[RAX] = 0; return; }
  guest_write(c, c.gpr[RDX], out);
  c.gpr[RAX] = 1;
}
static void s_ft_to_local(GuestCtx& c) { ft_convert_local(c, true); }
static void s_local_to_ft(GuestCtx& c) { ft_convert_local(c, false); }
// ---- KERNEL32 error / thread / handle / module ----
static void s_get_last_error(GuestCtx& c) { c.gpr[RAX] = last_error(); }
static void s_set_last_error(GuestCtx& c) {
  set_last_error((uint32_t)c.gpr[RCX]); c.gpr[RAX] = 0;
}
static void s_current_process(GuestCtx& c) { c.gpr[RAX] = ~0ull; }   // pseudo-handle -1
static void s_current_thread(GuestCtx& c) { c.gpr[RAX] = ~1ull; }    // pseudo-handle -2
static void s_close_handle(GuestCtx& c) {
  {
    std::lock_guard<std::mutex> g(syncs_m());
    if (live_handles().erase(c.gpr[RCX])) {
      syncs().erase(c.gpr[RCX]);  // waiters keep the object via shared_ptr
      c.gpr[RAX] = 1;
      return;
    }
  }
  // Outside syncs_m: batch3 close unregisters the waitable file
  // handle, which takes syncs_m itself (holding it here deadlocked).
  if (batch3_close_handle(c.gpr[RCX])) {
    c.gpr[RAX] = 1;
  } else {
    set_last_error(kErrInvalidHandle); c.gpr[RAX] = 0;
  }
}
static void s_sleep_ex(GuestCtx& c) {  // (ms, alertable)
  uint32_t ms = (uint32_t)c.gpr[RCX];
  bool alertable = c.gpr[RDX] != 0;
  // Full duration (the old 100ms cap turned timed sleeps into polling);
  // alertable slices run queued APCs -> WAIT_IO_COMPLETION.
  uint64_t tok = diag_wait_begin("SleepEx", 0, ms);
  auto deadline = std::chrono::steady_clock::now() +
      std::chrono::milliseconds(ms == 0xffffffffu ? 0 : ms);
  uint32_t result = 0;
  for (;;) {
    if (alertable && run_pending_apcs(c)) { result = 0xc0; break; }
    auto now = std::chrono::steady_clock::now();
    if (ms != 0xffffffffu && now >= deadline) break;
    auto slice = std::chrono::milliseconds(alertable ? 5 : 1000);
    if (ms != 0xffffffffu && deadline - now < slice) slice =
        std::chrono::duration_cast<std::chrono::milliseconds>(deadline - now);
    if (slice.count() > 0) std::this_thread::sleep_for(slice);
    else if (!alertable) break;
  }
  diag_wait_end(tok, result ? "apc" : "slept");
  c.gpr[RAX] = result;
}
template <typename Unit>
static void module_handle(GuestCtx& c) {
  if (!c.gpr[RCX]) {  // main module
    c.gpr[RAX] = c.image_base ? c.image_base : 0x140000000ull;
    return;
  }
  std::string name;
  for (uint64_t i = 0; i < 512; i++) {
    Unit v = 0;
    if (!get_unit(c, c.gpr[RCX], i, v)) { name.clear(); break; }
    if (!v) break;
    name.push_back(v < 128 ? (char)std::tolower((int)v) : '?');
  }
  size_t slash = name.find_last_of("\\/");
  if (slash != std::string::npos) name = name.substr(slash + 1);
  if (name.find('.') == std::string::npos && !name.empty()) name += ".dll";
  static const char* known[] = {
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
      "directml.dll", "d3d12core.dll", "dxcompiler.dll"};  // ntdll at 5341
  bool known_mod = name.rfind("api-ms-win-", 0) == 0 ||
                   name.rfind("ext-ms-win-", 0) == 0;
  for (const char* k : known) known_mod = known_mod || name == k;
  // Real GetModuleHandle: NULL for a module that is not loaded yet,
  // however well-known. The old known-list success for xaudio2_9.dll
  // before any LoadLibrary is a probe-then-load / probe-or-disable
  // trap: caller skips the load (no wwise_gate load line on device,
  // xaudio2=0, Term on the never-created sink). Loaded = statically
  // imported/system, or marked by LoadLibrary.
  bool ok = known_mod && gate_module_loaded(name.c_str());
  if (!ok) {
    audio_attempt("GetModuleHandle", name.c_str(), 0);
    wwise_gate("get_module_handle",
               (name + (known_mod ? " known_not_loaded=1" : " unknown=1"))
                   .c_str(), 0);
    set_last_error(kErrModNotFound); c.gpr[RAX] = 0; return;
  }
  uint64_t hash = 1469598103934665603ull;  // stable pseudo-base per module
  for (char ch : name) { hash ^= (uint8_t)ch; hash *= 1099511628211ull; }
  c.gpr[RAX] = 0x7FF000000000ull | (hash & 0xFFFFF000ull);
  audio_attempt("GetModuleHandle", name.c_str(), c.gpr[RAX]);
  wwise_gate("get_module_handle", name.c_str(), c.gpr[RAX]);
}
static void s_module_handle_w(GuestCtx& c) { module_handle<uint16_t>(c); }
static void s_module_handle_a(GuestCtx& c) { module_handle<uint8_t>(c); }
// ---- Condition variables (paired with CriticalSection) ----
static void s_condvar_init(GuestCtx& c) {
  auto o = sync_at(c.gpr[RCX]);
  { std::lock_guard<std::mutex> g(o->m);
    // Never reset cv_waiters: sleepers parked on the old incarnation
    // decrement it later, it went negative, and the wake cap then
    // never granted a token again (condvar permanently dead).
    // Live re-init also kept tokens (scan 2027-01-01): zeroing
    // tokens under parked sleepers loses their pending wake.
    if (!o->cv_waiters) o->cv_tokens = 0; }
  o->cv.notify_all();
  c.gpr[RAX] = 0;
}
static void s_condvar_wake(GuestCtx& c) {
  auto o = sync_at(c.gpr[RCX]);
  int tokens, waiters;
  {
    std::lock_guard<std::mutex> g(o->m);
    // Pending tokens accumulate even with no waiter yet
    // (lost-wakeup guard, same presents=3 stall reasoning as
    // PulseEvent above). The old cap -- tokens < max(waiters,1) --
    // collapsed N job-enqueue wakes landing before the workers
    // slept into a single token: one worker woke, took one job,
    // the rest stayed parked with jobs queued (device 2026-12-28
    // waiter26: 10 SleepConditionVariableCS workers parked, every
    // producer parked, presents=3). Each wake is one job, so each
    // wake is one token, capped only against a wake storm.
    // Cap pending tokens at the waiter count (min 1 for
    // wake-before-sleep): unbounded accumulation left a token
    // after a double Wake with one waiter, so the NEXT sleep
    // returned immediately instead of timing out (host test
    // shim_batch:395, reproduced locally 2026-12-28; device stall
    // was unchanged by accumulation, so it was not the root).
    // A guest checking its queue under the CS before sleeping
    // needs only the one pending token to recheck.
    // Win32: wake with no waiter is LOST. Pending token here was
    // pure spurious: SleepConditionVariableCS releases the CS and
    // registers the waiter under cv->m, wake takes cv->m, so there
    // is no check->sleep gap for a pending token to cover. Leftover
    // token made the next sleep return at once (host flake :395)
    // and accumulation never changed the device stall.
    if (o->cv_tokens < o->cv_waiters) o->cv_tokens++;
    tokens = o->cv_tokens; waiters = o->cv_waiters;
  }
  o->cv.notify_one();
  diag_wait_event("WakeConditionVariable", c.gpr[RCX], "wake");
  static std::atomic<int> wake_logs{0};
  int n = wake_logs.fetch_add(1) + 1;
  if (n <= 64 || n % 1000 == 0)
    std::fprintf(stderr,
        "checkpoint condvar_wake cv=0x%llx tokens=%d waiters=%d count=%d "
        "tid=%u ret=0x%llx\n",
        (unsigned long long)c.gpr[RCX], tokens, waiters, n,
        guest_current_tid(), (unsigned long long)guest_ret(c));
  c.gpr[RAX] = 0;
}
static void s_condvar_wake_all(GuestCtx& c) {
  auto o = sync_at(c.gpr[RCX]);
  int tokens, waiters;
  {
    std::lock_guard<std::mutex> g(o->m);
    // Accumulate, never overwrite: WakeAll used to reset tokens to
    // the current waiter count, discarding pending job wakes.
    if (o->cv_tokens < o->cv_waiters) o->cv_tokens = o->cv_waiters;
    tokens = o->cv_tokens; waiters = o->cv_waiters;
  }
  o->cv.notify_all();
  diag_wait_event("WakeAllConditionVariable", c.gpr[RCX], "wake_all");
  static std::atomic<int> wake_all_logs{0};
  int n = wake_all_logs.fetch_add(1) + 1;
  if (n <= 64 || n % 1000 == 0)
    std::fprintf(stderr,
        "checkpoint condvar_wake_all cv=0x%llx tokens=%d waiters=%d count=%d\n",
        (unsigned long long)c.gpr[RCX], tokens, waiters, n);
  c.gpr[RAX] = 0;
}
static void s_condvar_sleep_cs(GuestCtx& c) {  // (condvar, critsec, timeout_ms)
  auto cv = sync_at(c.gpr[RCX]);
  auto cs = sync_at(c.gpr[RDX]);
  uint32_t ms = (uint32_t)c.gpr[8];
  int saved_recursion = 0;
  bool signaled;
  uint64_t tok = diag_wait_begin("SleepConditionVariableCS", c.gpr[RCX], ms, guest_ret(c));
  {
    std::unique_lock<std::mutex> lk(cv->m);
    {
      std::lock_guard<std::mutex> g(cs->cs_m);
      if (!cs->cs_owned || cs->cs_owner != std::this_thread::get_id()) {
        set_last_error(kErrInvalidParameter); c.gpr[RAX] = 0;
        diag_wait_end(tok, "invalid"); return;
      }
      saved_recursion = cs->cs_recursion;
      lock_event(c.gpr[RDX], kLockCs, -saved_recursion);
      cs->cs_owned = false; cs->cs_recursion = 0;  // atomically release CS
      cs->cs_cv.notify_all();
    }
    cv->cv_waiters++;
    auto ready = [&] { return cv->cv_tokens > 0; };
    if (ms == 0xffffffffu) { cv->cv.wait(lk, ready); signaled = true; }
    else signaled = cv->cv.wait_for(lk, std::chrono::milliseconds(ms), ready);
    if (signaled) cv->cv_tokens--;
    cv->cv_waiters--;
  }
  diag_wait_end(tok, signaled ? "signaled" : "timeout");
  cs_acquire(cs.get(), saved_recursion, c.gpr[RDX], guest_ret(c));  // reacquired both paths
  lock_event(c.gpr[RDX], kLockCs, saved_recursion);
  if (!signaled) set_last_error(kErrTimeout);
  c.gpr[RAX] = signaled ? 1 : 0;
}

static void s_condvar_sleep_srw(GuestCtx& c) {  // (condvar, srw, ms, flags)
  auto cv = sync_at(c.gpr[RCX]);
  auto srw = sync_at(c.gpr[RDX]);
  uint32_t ms = (uint32_t)c.gpr[8];
  bool shared = (c.gpr[9] & 1) != 0;  // CONDITION_VARIABLE_LOCKMODE_SHARED
  uint64_t tok = diag_wait_begin("SleepConditionVariableSRW", c.gpr[RCX], ms, guest_ret(c));
  bool signaled;
  {
    std::unique_lock<std::mutex> lk(cv->m);
    srw_release(srw.get(), shared, c.gpr[RDX]);  // atomically release SRW
    cv->cv_waiters++;
    auto ready = [&] { return cv->cv_tokens > 0; };
    if (ms == 0xffffffffu) { cv->cv.wait(lk, ready); signaled = true; }
    else signaled = cv->cv.wait_for(lk, std::chrono::milliseconds(ms), ready);
    if (signaled) cv->cv_tokens--;
    cv->cv_waiters--;
  }
  diag_wait_end(tok, signaled ? "signaled" : "timeout");
  srw_acquire(srw.get(), shared, false, c.gpr[RDX]);  // reacquired both paths
  if (!signaled) set_last_error(kErrTimeout);
  c.gpr[RAX] = signaled ? 1 : 0;
}

// ---- Batch 3: threads / wait-multiple / duplicate / exit ----
struct ThreadInfo {
  uint32_t exit_code = 259;  // STILL_ACTIVE
  int priority = 0; uint64_t affinity = 0; bool boost_disabled = false;
  uint32_t tid = 0;
  int host_tid = 0;  // gettid() of the host thread, for real sched calls
  bool suspended = false, started = false; uint32_t suspend_count = 0;
  uint64_t start = 0, param = 0;
  GuestFn fn = nullptr;
  GuestCtx ctx{};
};
// Lifted start routines (guest VA 0x14...) run through the adapter
// bridge; weak so host tests without the adapter link still build.
extern "C" __attribute__((weak)) uint32_t recomp_run_guest_thread(
    uint64_t start, uint64_t param);
static std::unordered_map<uint64_t, ThreadInfo>& thread_infos() {
  static std::unordered_map<uint64_t, ThreadInfo> m; return m;
}
// DuplicateHandle aliases: dup handle -> original thread handle, so
// exit code / started / suspend state is one record (copying
// ThreadInfo let ResumeThread on both handles launch two copies).
static std::unordered_map<uint64_t, uint64_t>& thread_alias() {
  static std::unordered_map<uint64_t, uint64_t> m; return m;
}
static uint64_t canon_thread(uint64_t h) {  // syncs_m held
  auto it = thread_alias().find(h);
  return it == thread_alias().end() ? h : it->second;
}
static uint64_t cpu_mask() {
  unsigned n = std::thread::hardware_concurrency();
  if (!n) n = 8;
  return n >= 64 ? ~0ull : ((1ull << n) - 1);
}
// Real host scheduling: guest affinity/priority must reach the kernel,
// not just a stored field. Stored-only affinity let every scheduler
// worker run on any core at equal priority, so a Term task could race
// ahead of the init task it depends on (Wwise init vs Term on device).
static int win_priority_to_nice(int32_t prio) {
  // THREAD_PRIORITY_IDLE=-15 .. TIME_CRITICAL=15 -> nice 19..-20.
  if (prio <= -15) return 19;
  if (prio >= 15) return -20;
  // Clamp above-normal: prio 1/2 guest pollers at nice -5/-10
  // starved normal-priority workers in the 2026-12-28 dead stall.
  // Ordering kept, starvation removed.
  int nice = -prio * 5;  // -2->10 -1->5 0->0 1->-5 2->-10
  return nice < -2 ? -2 : nice;
}
static int apply_affinity(int host_tid, uint64_t mask) {
#if defined(__linux__) || defined(__ANDROID__)
  if (!host_tid || !mask) return -1;
  cpu_set_t set; CPU_ZERO(&set);
  for (int i = 0; i < 64; i++) if (mask & (1ull << i)) CPU_SET(i, &set);
  return sched_setaffinity((pid_t)host_tid, sizeof(set), &set);
#else
  (void)host_tid; (void)mask; return -1;
#endif
}
static int apply_priority(int host_tid, int32_t prio) {
#if defined(__linux__) || defined(__ANDROID__)
  if (!host_tid) return -1;
  return setpriority(PRIO_PROCESS, (id_t)host_tid,
                     win_priority_to_nice(prio));
#else
  (void)host_tid; (void)prio; return -1;
#endif
}
static int self_host_tid() {
#if defined(__linux__) || defined(__ANDROID__)
  return (int)syscall(SYS_gettid);
#else
  return 0;
#endif
}
static void launch_thread(uint64_t h) {
  ThreadInfo info;
  {
    std::lock_guard<std::mutex> g(syncs_m());
    auto it = thread_infos().find(h);
    if (it == thread_infos().end() || it->second.started) return;
    it->second.started = true;
    it->second.suspended = false;
    info = it->second;
  }
  auto obj = sync_at(h);
  diag_thread_delta(1);
  // Host stack: lifted guest calls recurse as host calls, and the
  // cleanup loop at rip=0x1424cf394 faulted 3x at fault_addr exactly
  // cpu-0xf8288 (ends 1fb0) with r13 readable -- bionic's default
  // 1MB pthread stack exhausted, guard page below it. Windows
  // threads get 1MB guest stack but host frames here are far larger
  // per guest frame, so guest threads run on a 64MB host stack.
  std::function<void()> body = [h, info, obj]() mutable {
    tls_guest_tid = info.tid;
    diag_thread_begin(info.tid, info.start);
#if defined(__unix__) || defined(__ANDROID__)
    // Per-thread alt signal stack (sigaltstack does not inherit):
    // without it a stack-overflow fault on a guest thread cannot
    // run the harness SA_ONSTACK handler and the process dies
    // SIGSEGV with no fault_summary (harness_rc=139, 2026-12-26).
    static thread_local unsigned char alt_stack[65536];
    stack_t ss{}; ss.ss_sp = alt_stack; ss.ss_size = sizeof alt_stack;
    sigaltstack(&ss, nullptr);
#endif
    {
      int ht = self_host_tid();
      uint64_t aff = 0; int32_t prio = 0;
      { std::lock_guard<std::mutex> g(syncs_m());
        ThreadInfo& t = thread_infos()[h];
        t.host_tid = ht; aff = t.affinity; prio = t.priority; }
      // Apply affinity/priority set before launch (CREATE_SUSPENDED
      // pattern: guest configures the worker, then resumes it).
      int ar = aff ? apply_affinity(ht, aff) : 0;
      int pr = prio ? apply_priority(ht, prio) : 0;
      if (aff || prio)
        std::fprintf(stderr,
          "checkpoint sched apply_at_launch handle=0x%llx host_tid=%d "
          "affinity=0x%llx aff_rc=%d priority=%d prio_rc=%d errno=%d\n",
          (unsigned long long)h, ht, (unsigned long long)aff, ar,
          prio, pr, errno);
    }
    uint32_t code = 0;
    try {
      if (info.fn) {
        GuestCtx tc = info.ctx;
        tc.gpr[RCX] = info.param;
        info.fn(tc);
        code = (uint32_t)tc.gpr[RAX];
      } else if (recomp_run_guest_thread) {
        code = recomp_run_guest_thread(info.start, info.param);
      }
    } catch (const GuestExit& e) { code = (uint32_t)e.code; }
      catch (const GuestException& e) {
        // Unhandled guest RaiseException ends only this thread
        // (exit code = exception code), never the process.
        std::fprintf(stderr, "checkpoint thread_exception tid=%d "
            "start=0x%llx code=0x%x flags=0x%x\n", info.tid,
            (unsigned long long)info.start, e.code, e.flags);
        std::fflush(stderr); code = e.code;
      }
      catch (const std::exception& e) {
        std::fprintf(stderr, "checkpoint abort_summary "
            "source=guest_thread_exception type=%s what=%s\n",
            typeid(e).name(), e.what());
        std::fflush(stderr); code = 134;
      } catch (...) {
        std::fprintf(stderr, "checkpoint abort_summary "
            "source=guest_thread_exception type=unknown\n");
        std::fflush(stderr); code = 134;
      }
    { GuestCtx tc = info.ctx; run_thread_local_atexit(tc); }
    // Purge this thread's windows/queue/timers before signaling exit:
    // teardown posters (timers, PostThreadMessage to a dead tid) must
    // not dispatch into dead windows while the process winds down
    // (host_fault sig11 during thread-exit teardown, 2026-12-26).
    {  // Producer cleanup: a thread exiting while owning a mutex
       // abandons it (WAIT_ABANDONED), CS/SRW ownership must not
       // park every waiter forever (mutex_abandoned was dead code).
      std::vector<std::shared_ptr<SyncObj>> objs;
      { std::lock_guard<std::mutex> g(syncs_m());
        for (auto& kv : syncs()) objs.push_back(kv.second); }
      auto me = std::this_thread::get_id();
      for (auto& o : objs) {
        bool wake = false, wake_cs = false;
        { std::lock_guard<std::mutex> g(o->m);
          if (o->kind == kMutex && o->mutex_recursion > 0 &&
              o->mutex_owner == me) {
            o->mutex_recursion = 0; o->mutex_abandoned = true; wake = true;
          }
          if (o->srw_writer && o->srw_writer_owner == me) {
            o->srw_writer = false; o->srw_writer_owner = {}; wake = true;
          }
          auto rit = o->srw_reader_owners.find(me);
          if (rit != o->srw_reader_owners.end()) {
            o->srw_readers -= rit->second;
            if (o->srw_readers < 0) o->srw_readers = 0;
            o->srw_reader_owners.erase(rit); wake = true;
          }
        }
        { std::lock_guard<std::mutex> g(o->cs_m);
          if (o->cs_owned && o->cs_owner == me) {
            o->cs_owned = false; o->cs_recursion = 0; wake_cs = true;
          } }
        if (wake) o->cv.notify_all();
        if (wake_cs) o->cs_cv.notify_all();
      }
    }
    window_thread_exit(info.tid);
    {
      std::lock_guard<std::mutex> g(syncs_m());
      thread_infos()[h].exit_code = code;
    }
    { std::lock_guard<std::mutex> g(obj->m); obj->signaled = true; }
    diag_wait_event("ThreadExitSignal", h, "signaled");
    obj->cv.notify_all();
    diag_thread_end();
    diag_thread_delta(-1);
    { char d[64]; std::snprintf(d, sizeof d, "handle=0x%llx start=0x%llx",
        (unsigned long long)h, (unsigned long long)info.start);
      shutdown_trace("thread_exit", d, (int32_t)code); }
  };
#if defined(__unix__) || defined(__ANDROID__)
  {
    auto *fn = new std::function<void()>(std::move(body));
    pthread_attr_t attr; pthread_attr_init(&attr);
    pthread_attr_setstacksize(&attr, 64u << 20);
    pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED);
    pthread_t th;
    int rc = pthread_create(&th, &attr,
        [](void *a) -> void * {
          auto *f = (std::function<void()> *)a; (*f)(); delete f;
          return nullptr;
        }, fn);
    pthread_attr_destroy(&attr);
    if (rc == 0) {
      std::fprintf(stderr, "checkpoint thread host_stack=64MB handle=0x%llx\n",
                   (unsigned long long)h);
      return;
    }
    std::fprintf(stderr, "checkpoint thread host_stack=fallback rc=%d\n", rc);
    body = std::move(*fn); delete fn;
  }
#endif
  std::thread(std::move(body)).detach();
}
static void s_create_thread(GuestCtx& c) {
  // (attr, stackSize, startAddress, parameter, flags, threadIdOut)
  uint64_t start = c.gpr[8], param = c.gpr[9];
  uint32_t flags = (uint32_t)0;
  guest_read(c, c.gpr[RSP] + 0x28, flags);
  uint64_t id_out = 0; guest_read(c, c.gpr[RSP] + 0x30, id_out);
  GuestFn fn = find_guest_fn(start);
  if (!fn && c.image_base && start >= c.image_base)
    fn = find_guest_fn(start - c.image_base);
  bool guest_va = start >= 0x140001000ull && start < 0x144600000ull;
  if (!fn && !(guest_va && recomp_run_guest_thread)) {
    set_last_error(kErrInvalidParameter); c.gpr[RAX] = 0; return;
  }
  uint64_t h = next_handle();
  { auto o = sync_at(h); std::lock_guard<std::mutex> g(o->m);
    o->kind = kThread; o->manual_reset = true; o->signaled = false; }
  static std::atomic<uint32_t> next_tid{0x2000};
  ThreadInfo info;
  info.tid = next_tid.fetch_add(4);
  info.start = start; info.param = param; info.fn = fn; info.ctx = c;
  info.suspended = (flags & 4) != 0;  // CREATE_SUSPENDED
  info.suspend_count = info.suspended ? 1 : 0;
  { std::lock_guard<std::mutex> g(syncs_m()); thread_infos()[h] = info; }
  if (id_out) guest_write(c, id_out, info.tid);
  std::fprintf(stderr,
               "checkpoint thread create start=0x%llx param=0x%llx "
               "handle=0x%llx tid=%u suspended=%d\n",
               (unsigned long long)start, (unsigned long long)param,
               (unsigned long long)h, info.tid, (int)info.suspended);
  { char d[96];
    std::snprintf(d, sizeof d, "CreateThread start=0x%llx tid=%u suspended=%d",
                  (unsigned long long)start, info.tid,
                  (int)info.suspended);
    wwise_gate("scheduler", d, h); }
  if (!info.suspended) launch_thread(h);
  c.gpr[RAX] = h;
}
static void s_resume_thread(GuestCtx& c) {
  uint64_t h = c.gpr[RCX]; uint32_t prev = 0xffffffffu; bool launch = false;
  {
    std::lock_guard<std::mutex> g(syncs_m());
    h = canon_thread(h);
    auto it = thread_infos().find(h);
    if (it != thread_infos().end()) {
      prev = it->second.suspend_count;
      if (prev) it->second.suspend_count = prev - 1;
      it->second.suspended = it->second.suspend_count != 0;
      launch = !it->second.suspended && !it->second.started;
    }
  }
  std::fprintf(stderr,"checkpoint sched ResumeThread handle=0x%llx prev_count=%u launch=%d\n",
      (unsigned long long)h, prev, (int)launch);
  if (prev == 0xffffffffu) { set_last_error(kErrInvalidHandle); c.gpr[RAX] = 0xffffffffull; return; }
  if (launch) launch_thread(h);
  c.gpr[RAX] = prev;
}
static void s_suspend_thread(GuestCtx& c) {
  uint64_t h = c.gpr[RCX]; uint32_t prev = 0xffffffffu;
  {
    std::lock_guard<std::mutex> g(syncs_m());
    h = canon_thread(h);
    auto it = thread_infos().find(h);
    if (it != thread_infos().end()) {
      prev = it->second.suspend_count++;
      it->second.suspended = true;
    }
  }
  // Host thread cannot be frozen safely mid-guest-code; count is
  // tracked honestly and a not-yet-started thread stays unlaunched
  // until ResumeThread drops the count to zero.
  std::fprintf(stderr,"checkpoint sched SuspendThread handle=0x%llx prev_count=%u\n",
      (unsigned long long)h, prev);
  if (prev == 0xffffffffu) { set_last_error(kErrInvalidHandle); c.gpr[RAX] = 0xffffffffull; return; }
  c.gpr[RAX] = prev;
}
static void s_exit_thread(GuestCtx& c) {
  shutdown_trace("ExitThread", "", (int32_t)c.gpr[RCX]);
  throw GuestExit{(int)(uint32_t)c.gpr[RCX]};
}
static void s_exit_code_thread(GuestCtx& c) {
  if (c.gpr[RCX] == ~1ull) {  // current thread: STILL_ACTIVE
    if (!c.gpr[RDX]) { set_last_error(kErrInvalidHandle); c.gpr[RAX]=0; return; }
    guest_write(c, c.gpr[RDX], (uint32_t)259); c.gpr[RAX] = 1; return;
  }
  std::lock_guard<std::mutex> g(syncs_m());
  auto it = thread_infos().find(canon_thread(c.gpr[RCX]));
  if (it == thread_infos().end() || !c.gpr[RDX]) {
    set_last_error(kErrInvalidHandle); c.gpr[RAX] = 0; return;
  }
  guest_write(c, c.gpr[RDX], it->second.exit_code);
  c.gpr[RAX] = 1;
}
static void s_exit_code_process(GuestCtx& c) {
  if (!c.gpr[RDX]) { set_last_error(kErrInvalidParameter); c.gpr[RAX] = 0; return; }
  guest_write(c, c.gpr[RDX], (uint32_t)259);  // current process: STILL_ACTIVE
  c.gpr[RAX] = 1;
}
static void wait_multiple_impl(GuestCtx& c, bool ex) {
  // (count, handles, waitAll, timeoutMs[, alertable])
  uint32_t count = (uint32_t)c.gpr[RCX];
  // (count, handles, waitAll, timeoutMs[, alertable]): timeout is the
  // 4th arg in R9, alertable the 5th on the stack. Reading timeout
  // from the stack took the alertable/garbage slot, so a finite
  // job-system wait could park INFINITE (presents=3 stall).
  uint32_t timeout = (uint32_t)c.gpr[9];
  uint32_t alertable = 0;
  if (ex) guest_read(c, c.gpr[RSP] + 0x28, alertable);
  if (!count || count > 64 || !c.gpr[RDX]) {
    set_last_error(kErrInvalidParameter); c.gpr[RAX] = 0xffffffffull; return;
  }
  std::vector<uint64_t> handles;
  std::vector<std::shared_ptr<SyncObj>> objs;
  for (uint32_t i = 0; i < count; i++) {
    uint64_t h = 0;
    if (!guest_read(c, c.gpr[RDX] + i * 8, h)) {
      set_last_error(kErrInvalidParameter); c.gpr[RAX] = 0xffffffffull; return;
    }
    auto o = sync_at(h, false);
    if (!o) { set_last_error(kErrInvalidHandle); c.gpr[RAX] = 0xffffffffull; return; }
    handles.push_back(h); objs.push_back(o);
  }
  bool wait_all = c.gpr[8] != 0;
  if (alertable && run_pending_apcs(c)) { c.gpr[RAX] = 0xc0; return; }
  for (auto& o : objs) { std::lock_guard<std::mutex> g(o->m); o->waiters++; }
  uint64_t tok = diag_wait_begin_multi(
      wait_all ? "WaitMultipleAll" : "WaitMultipleAny",
      handles.data(), handles.size(), timeout, guest_ret(c));
  auto deadline = std::chrono::steady_clock::now() +
      std::chrono::milliseconds(timeout == 0xffffffffu ? 0 : timeout);
  uint32_t result = 0x102;
  for (;;) {
    {
      // Lock every distinct object (pointer order) so check+consume is
      // atomic: the old poll-then-consume let another thread steal an
      // auto-reset/semaphore between check and consume.
      std::vector<SyncObj*> uniq;
      for (auto& o : objs) uniq.push_back(o.get());
      std::sort(uniq.begin(), uniq.end());
      uniq.erase(std::unique(uniq.begin(), uniq.end()), uniq.end());
      std::vector<std::unique_lock<std::mutex>> locks;
      for (auto* o : uniq) locks.emplace_back(o->m);
      int ready = -1; bool all = true;
      for (size_t i = 0; i < objs.size(); i++) {
        bool r = sync_ready(*objs[i]);
        if (r && ready < 0) ready = (int)i;
        if (!r) all = false;
      }
      if (wait_all ? all : ready >= 0) {
        uint32_t r = 0;
        std::vector<SyncObj*> done;
        for (size_t i = 0; i < objs.size(); i++) {
          if (!wait_all && (int)i != ready) continue;
          if (std::find(done.begin(), done.end(), objs[i].get()) != done.end())
            continue;  // duplicate handle consumes once
          done.push_back(objs[i].get());
          uint32_t cr = sync_consume(*objs[i]);
          if (cr) r = cr;
        }
        result = wait_all ? r : (r ? r : (uint32_t)ready);
        // WAIT_ABANDONED+n for wait-any index n.
        if (!wait_all && r == 0x80) result = 0x80 + (uint32_t)ready;
      }
    }
    if (result != 0x102) break;
    if (alertable && run_pending_apcs(c)) { result = 0xc0; break; }
    if (timeout != 0xffffffffu &&
        std::chrono::steady_clock::now() >= deadline) break;
    std::this_thread::sleep_for(std::chrono::milliseconds(1));
  }
  for (auto& o : objs) { std::lock_guard<std::mutex> g(o->m); o->waiters--; }
  diag_wait_end(tok, result == 0x102 ? "timeout" : result == 0xc0 ? "apc"
                     : "signaled");
  c.gpr[RAX] = result;
}
static void s_wait_multiple(GuestCtx& c) { wait_multiple_impl(c, true); }
static void s_wait_multiple_noex(GuestCtx& c) { wait_multiple_impl(c, false); }
// ---- APC queue (alertable waits / SleepEx run these) ----
struct Apc { uint64_t fn, data; };
static std::mutex& apc_m() { static std::mutex m; return m; }
static std::unordered_map<uint32_t, std::deque<Apc>>& apc_queues() {
  static std::unordered_map<uint32_t, std::deque<Apc>> q; return q;
}
static bool run_pending_apcs(GuestCtx& c) {
  uint32_t tid = tls_guest_tid ? tls_guest_tid : 0x1000;
  std::deque<Apc> mine;
  { std::lock_guard<std::mutex> g(apc_m());
    auto it = apc_queues().find(tid);
    if (it == apc_queues().end() || it->second.empty()) return false;
    mine.swap(it->second); }
  for (auto& a : mine) {
    diag_wait_event("APCRun", a.fn, "run");
    GuestFn fn = find_guest_fn(a.fn);
    if (!fn && c.image_base && a.fn >= c.image_base)
      fn = find_guest_fn(a.fn - c.image_base);
    if (fn) { GuestCtx ac = c; ac.gpr[RCX] = a.data; fn(ac); }
    else if (recomp_run_guest_thread &&
             a.fn >= 0x140001000ull && a.fn < 0x144600000ull)
      recomp_run_guest_thread(a.fn, a.data);
    else diag_wait_event("APCRun", a.fn, "unresolved");
  }
  return true;
}
static void s_queue_user_apc(GuestCtx& c) {  // (fn, threadHandle, data)
  uint32_t tid = 0;
  if (c.gpr[RDX] == ~1ull) tid = tls_guest_tid ? tls_guest_tid : 0x1000;
  else {
    std::lock_guard<std::mutex> g(syncs_m());
    auto it = thread_infos().find(canon_thread(c.gpr[RDX]));
    if (it != thread_infos().end()) tid = it->second.tid;
  }
  if (!tid || !c.gpr[RCX]) {
    set_last_error(kErrInvalidHandle); c.gpr[RAX] = 0; return;
  }
  { std::lock_guard<std::mutex> g(apc_m());
    apc_queues()[tid].push_back({c.gpr[RCX], c.gpr[8]}); }
  diag_wait_event("QueueUserAPC", c.gpr[RCX], "queued");
  c.gpr[RAX] = 1;
}
static void s_duplicate_handle(GuestCtx& c) {
  // (srcProc, srcHandle, tgtProc, outHandle, access, inherit, options)
  uint64_t out = c.gpr[9];  // 4th arg; stack holds access/inherit/options
  uint32_t options = 0; guest_read(c, c.gpr[RSP] + 0x38, options);
  uint64_t src = c.gpr[RDX];
  // Pseudo-handles: DuplicateHandle(GetCurrentProcess(),
  // GetCurrentThread(),...) is THE standard real-handle pattern and
  // failed silently (sync_at(~1) null), diverting any registration
  // built on the dup. Materialize a ThreadInfo alias for current.
  if (src == ~1ull || src == ~0ull) {
    if (!out) { set_last_error(kErrInvalidHandle); c.gpr[RAX] = 0; return; }
    uint64_t h = next_handle();
    auto o = sync_at(h);
    { std::lock_guard<std::mutex> g(o->m);
      o->kind = kThread; o->manual_reset = true; o->signaled = false; }
    if (src == ~1ull) {
      ThreadInfo info;
      info.tid = tls_guest_tid ? tls_guest_tid : 0x1000;
      info.host_tid = self_host_tid();
      info.started = true;
      std::lock_guard<std::mutex> g(syncs_m());
      thread_infos()[h] = info;
    }
    guest_write(c, out, h);
    std::fprintf(stderr,
        "checkpoint duplicate_handle src=0x%llx pseudo=1 out=0x%llx "
        "tid=%u ret=0x%llx\n",
        (unsigned long long)src, (unsigned long long)h,
        guest_current_tid(), (unsigned long long)guest_ret(c));
    c.gpr[RAX] = 1; return;
  }
  auto o = sync_at(src, false);
  if (!o || !out) {
    std::fprintf(stderr,
        "checkpoint duplicate_handle src=0x%llx FAIL tid=%u ret=0x%llx\n",
        (unsigned long long)src, guest_current_tid(),
        (unsigned long long)guest_ret(c));
    set_last_error(kErrInvalidHandle); c.gpr[RAX] = 0; return; }
  uint64_t h = next_handle();
  {
    std::lock_guard<std::mutex> g(syncs_m());
    syncs()[h] = o;
    if (thread_infos().count(canon_thread(c.gpr[RDX])))
      thread_alias()[h] = canon_thread(c.gpr[RDX]);
  }
  guest_write(c, out, h);
  { static std::atomic<int> logs{0};
    if (logs.fetch_add(1) < 256)
      std::fprintf(stderr,
          "checkpoint duplicate_handle src=0x%llx out=0x%llx tid=%u\n",
          (unsigned long long)src, (unsigned long long)h,
          guest_current_tid()); }
  if (options & 1) {  // DUPLICATE_CLOSE_SOURCE
    std::lock_guard<std::mutex> g(syncs_m());
    live_handles().erase(c.gpr[RDX]); syncs().erase(c.gpr[RDX]);
  }
  c.gpr[RAX] = 1;
}
// Resolve a guest thread handle to its ThreadInfo. Pseudo-handle
// (HANDLE)-2 = current thread; unknown handles fail honestly instead
// of silently creating a phantom entry (old bug: any garbage handle
// "succeeded" and the real worker never got its affinity/priority).
static bool resolve_thread(uint64_t h, ThreadInfo& out, uint64_t& key) {
  std::lock_guard<std::mutex> g(syncs_m());
  if (h == ~1ull) {  // GetCurrentThread pseudo-handle
    out.host_tid = self_host_tid();
    out.tid = tls_guest_tid ? tls_guest_tid : 0x1000;
    key = 0; return true;
  }
  h = canon_thread(h);
  auto it = thread_infos().find(h);
  if (it == thread_infos().end()) return false;
  out = it->second; key = h; return true;
}
static void store_thread_field(uint64_t key, int32_t* prio,
                               uint64_t* aff, bool* boost) {
  if (!key) return;
  std::lock_guard<std::mutex> g(syncs_m());
  auto it = thread_infos().find(key);
  if (it == thread_infos().end()) return;
  if (prio) it->second.priority = *prio;
  if (aff) it->second.affinity = *aff;
  if (boost) it->second.boost_disabled = *boost;
}
static void s_set_thread_priority(GuestCtx& c) {
  ThreadInfo t; uint64_t key = 0;
  if (!resolve_thread(c.gpr[RCX], t, key)) {
    set_last_error(kErrInvalidHandle); c.gpr[RAX] = 0; return;
  }
  int32_t prio = (int32_t)c.gpr[RDX];
  store_thread_field(key, &prio, nullptr, nullptr);
  int rc = t.host_tid ? apply_priority(t.host_tid, prio) : -2;
  std::fprintf(stderr,
    "checkpoint sched SetThreadPriority handle=0x%llx priority=%d "
    "host_tid=%d nice=%d applied_rc=%d errno=%d\n",
    (unsigned long long)c.gpr[RCX], prio, t.host_tid,
    win_priority_to_nice(prio), rc, rc ? errno : 0);
  { char d[96];
    std::snprintf(d, sizeof d, "SetThreadPriority handle=0x%llx priority=%d",
                  (unsigned long long)c.gpr[RCX], prio);
    wwise_gate("scheduler", d, 1); }
  c.gpr[RAX] = 1;  // stored; applied live or at launch, logged above
}
static void s_get_thread_priority(GuestCtx& c) {
  ThreadInfo t; uint64_t key = 0;
  if (!resolve_thread(c.gpr[RCX], t, key)) {
    set_last_error(kErrInvalidHandle);
    c.gpr[RAX] = 0x7fffffffull; return;  // THREAD_PRIORITY_ERROR_RETURN
  }
  c.gpr[RAX] = (uint64_t)(int64_t)t.priority;
}
static void s_set_thread_boost(GuestCtx& c) {
  ThreadInfo t; uint64_t key = 0;
  if (!resolve_thread(c.gpr[RCX], t, key)) {
    set_last_error(kErrInvalidHandle); c.gpr[RAX] = 0; return;
  }
  bool b = c.gpr[RDX] != 0;
  store_thread_field(key, nullptr, nullptr, &b);
  c.gpr[RAX] = 1;
}
static void s_set_thread_affinity(GuestCtx& c) {
  ThreadInfo t; uint64_t key = 0;
  if (!resolve_thread(c.gpr[RCX], t, key)) {
    set_last_error(kErrInvalidHandle); c.gpr[RAX] = 0; return;
  }
  uint64_t prev = t.affinity ? t.affinity : cpu_mask();
  uint64_t mask = c.gpr[RDX] & cpu_mask();
  if (!mask) { set_last_error(kErrInvalidParameter); c.gpr[RAX] = 0; return; }
  store_thread_field(key, nullptr, &mask, nullptr);
  int rc = t.host_tid ? apply_affinity(t.host_tid, mask) : -2;
  std::fprintf(stderr,
    "checkpoint sched SetThreadAffinityMask handle=0x%llx mask=0x%llx "
    "prev=0x%llx cpu_mask=0x%llx host_tid=%d applied_rc=%d errno=%d\n",
    (unsigned long long)c.gpr[RCX], (unsigned long long)c.gpr[RDX],
    (unsigned long long)prev, (unsigned long long)cpu_mask(),
    t.host_tid, rc, rc ? errno : 0);
  c.gpr[RAX] = prev;
}
static void s_switch_to_thread(GuestCtx& c) {
  // Real yield: task systems spin/yield waiting on a dependency flag;
  // a no-op return burns the core the init task needs.
  c.gpr[RAX] = sched_yield() == 0 ? 1 : 0;
}
static uint64_t g_process_affinity = 0;
static void s_get_process_affinity(GuestCtx& c) {
  if (!c.gpr[RDX] || !c.gpr[8]) {
    set_last_error(kErrInvalidParameter); c.gpr[RAX] = 0; return;
  }
  guest_write(c, c.gpr[RDX], g_process_affinity ? g_process_affinity : cpu_mask());
  guest_write(c, c.gpr[8], cpu_mask());
  c.gpr[RAX] = 1;
}
static void s_set_process_affinity(GuestCtx& c) {
  uint64_t m = c.gpr[RDX] & cpu_mask();
  if (!m) { set_last_error(kErrInvalidParameter); c.gpr[RAX] = 0; return; }
  g_process_affinity = m;
  int rc = apply_affinity(self_host_tid(), m);
  std::fprintf(stderr,
    "checkpoint sched SetProcessAffinityMask mask=0x%llx applied_rc=%d errno=%d\n",
    (unsigned long long)m, rc, rc ? errno : 0);
  c.gpr[RAX] = 1;
}
static void s_exit_process(GuestCtx& c) { shutdown_trace("ExitProcess","",(int32_t)c.gpr[RCX]); milestone_note("exit_process"); throw GuestExit{(int)(uint32_t)c.gpr[RCX]}; }


bool signal_event_handle(uint64_t handle) { return signal_event_impl(handle); }
bool reset_event_handle(uint64_t handle) {
  auto o = sync_at(handle, false);
  if (!o) return false;
  std::lock_guard<std::mutex> g(o->m);
  if (o->kind != kEvent && o->kind != kGeneric) return false;
  o->signaled = false; o->pulse_tokens = 0;
  return true;
}
uint64_t create_event_handle(bool manual_reset, bool initial_signaled) {
  uint64_t h = next_handle(); auto o = sync_at(h);
  { std::lock_guard<std::mutex> g(o->m);
    o->kind = kEvent; o->manual_reset = manual_reset;
    o->signaled = initial_signaled; }
  diag_wait_event(manual_reset ? "CreateEventManual" : "CreateEventAuto",
                  h, initial_signaled ? "signaled" : "nonsignaled");
  return h;
}
uint64_t create_semaphore_handle(long initial, long maximum) {
  uint64_t h = next_handle(); auto o = sync_at(h);
  { std::lock_guard<std::mutex> g(o->m);
    o->kind = kSemaphore; o->count = initial; o->sem_max = maximum; }
  diag_wait_event("CreateSemaphoreHost", h, "created");
  return h;
}
bool release_semaphore_handle(uint64_t handle) {
  auto o = sync_at(handle, false);
  if (!o) return false;
  { std::lock_guard<std::mutex> g(o->m);
    if (o->kind != kSemaphore) return false;
    if (o->count < o->sem_max) o->count++; }
  o->cv.notify_all();
  return true;
}
bool sync_handle_live(uint64_t handle) {
  return handle && sync_at(handle, false) != nullptr;
}
bool guest_tid_known(uint32_t tid) {
  if (tid == 4096) return true;  // main
  std::lock_guard<std::mutex> g(syncs_m());
  for (auto& kv : thread_infos()) if (kv.second.tid == tid) return true;
  return false;
}
int run_pending_apcs_now(GuestCtx& c) { return run_pending_apcs(c); }
void register_waitable_handle(uint64_t handle, bool manual_reset,
                              bool initial_signaled) {
  auto o = sync_at(handle);
  std::lock_guard<std::mutex> g(o->m);
  // Handle namespaces eventually collide (sync 0x10010+, file
  // 0x30010+): never overwrite a live event/semaphore's kind or
  // signaled state when a file handle lands on the same value.
  if (o->kind == kEvent || o->kind == kSemaphore ||
      o->kind == kMutex || o->kind == kThread) return;
  o->kind = kEvent; o->manual_reset = manual_reset;
  o->signaled = initial_signaled;
}
void unregister_waitable_handle(uint64_t handle) {
  std::lock_guard<std::mutex> g(syncs_m());
  if (!live_handles().count(handle)) syncs().erase(handle);
}
int poll_wait_handles(const uint64_t* handles, uint32_t count,
                      bool wait_all) {
  std::vector<std::shared_ptr<SyncObj>> objs;
  for (uint32_t i = 0; i < count; i++) {
    auto o = sync_at(handles[i], false);
    if (!o) return -2;
    objs.push_back(o);
  }
  std::vector<SyncObj*> uniq;
  for (auto& o : objs) uniq.push_back(o.get());
  std::sort(uniq.begin(), uniq.end());
  uniq.erase(std::unique(uniq.begin(), uniq.end()), uniq.end());
  std::vector<std::unique_lock<std::mutex>> locks;
  for (auto* o : uniq) locks.emplace_back(o->m);
  int ready = -1; bool all = true;
  for (size_t i = 0; i < objs.size(); i++) {
    bool r = sync_ready(*objs[i]);
    if (r && ready < 0) ready = (int)i;
    if (!r) all = false;
  }
  if (wait_all ? !all : ready < 0) return -1;
  std::vector<SyncObj*> done;
  for (size_t i = 0; i < objs.size(); i++) {
    if (!wait_all && (int)i != ready) continue;
    if (std::find(done.begin(), done.end(), objs[i].get()) != done.end())
      continue;
    done.push_back(objs[i].get());
    sync_consume(*objs[i]);
  }
  return wait_all ? 0 : ready;
}
void register_win32_shims() {
  diag_start_heartbeat();
  register_shim("kernel32.dll", "GetTickCount64", s_tick);
  register_shim("kernel32.dll", "GetTickCount", s_tick32);
  register_shim("kernel32.dll", "QueryPerformanceCounter", s_qpc);
  register_shim("kernel32.dll", "QueryPerformanceFrequency", s_qpf);
  register_shim("kernel32.dll", "GetCurrentThreadId", s_tid);
  register_shim("kernel32.dll", "GetCurrentProcessId", s_pid);
  register_shim("kernel32.dll", "Sleep", s_sleep);
  register_shim("kernel32.dll", "VirtualAlloc", s_valloc);
  register_shim("kernel32.dll", "VirtualFree", s_vfree);
  register_shim("kernel32.dll", "VirtualProtect", s_vprotect);
  register_shim("kernel32.dll", "VirtualQuery", s_vquery);

  for (const char* dll : {"vcruntime140.dll", "api-ms-win-crt-string-l1-1-0.dll"}) {
    register_shim(dll, "memcpy", s_memcpy); register_shim(dll, "memmove", s_memcpy);
    register_shim(dll, "memset", s_memset); register_shim(dll, "strlen", s_strlen);
    register_shim(dll, "strcmp", s_strcmp);
  }
  register_shim("kernel32.dll", "CreateEventW", s_create_event);
  register_shim("kernel32.dll", "CreateEventA", s_create_event_a);
  register_shim("kernel32.dll", "CreateEventExW", s_create_event_ex);
  register_shim("kernel32.dll", "OpenEventW", s_open_event);
  register_shim("kernel32.dll", "OpenEventA", s_open_event_a);
  register_shim("kernel32.dll", "SetEvent", s_set_event);
  register_shim("kernel32.dll", "ResetEvent", s_reset_event);
  register_shim("kernel32.dll", "PulseEvent", s_pulse_event);
  register_shim("kernel32.dll", "WaitForSingleObject", s_wait_single);
  register_shim("kernel32.dll", "WaitForSingleObjectEx", s_wait_single_ex);
  register_shim("kernel32.dll", "CreateSemaphoreW", s_create_sem);
  register_shim("kernel32.dll", "CreateSemaphoreA", s_create_sem_a);
  register_shim("kernel32.dll", "CreateSemaphoreExW", s_create_sem_ex);
  register_shim("kernel32.dll", "OpenSemaphoreW", s_open_sem);
  register_shim("kernel32.dll", "OpenSemaphoreA", s_open_sem_a);
  register_shim("kernel32.dll", "ReleaseSemaphore", s_release_sem);
  register_shim("kernel32.dll", "CreateMutexW", s_create_mutex);
  register_shim("kernel32.dll", "CreateMutexA", s_create_mutex_a);
  register_shim("kernel32.dll", "CreateMutexExW", s_create_mutex_ex);
  register_shim("kernel32.dll", "OpenMutexW", s_open_mutex);
  register_shim("kernel32.dll", "OpenMutexA", s_open_mutex_a);
  register_shim("kernel32.dll", "ReleaseMutex", s_release_mutex);
  register_shim("kernel32.dll", "InitializeSRWLock", s_srw_init);
  register_shim("kernel32.dll", "AcquireSRWLockExclusive", s_srw_acq_ex);
  register_shim("kernel32.dll", "AcquireSRWLockShared", s_srw_acq_sh);
  register_shim("kernel32.dll", "TryAcquireSRWLockExclusive", s_srw_try_ex);
  register_shim("kernel32.dll", "TryAcquireSRWLockShared", s_srw_try_sh);
  register_shim("kernel32.dll", "ReleaseSRWLockExclusive", s_srw_rel_ex);
  register_shim("kernel32.dll", "ReleaseSRWLockShared", s_srw_rel_sh);
  register_shim("kernel32.dll", "InitializeCriticalSection", s_cs_init);
  register_shim("kernel32.dll", "InitializeCriticalSectionAndSpinCount", s_cs_init);
  register_shim("kernel32.dll", "EnterCriticalSection", s_cs_enter);
  register_shim("kernel32.dll", "LeaveCriticalSection", s_cs_leave);
  register_shim("kernel32.dll", "DeleteCriticalSection", s_cs_delete);
  register_shim("kernel32.dll", "GetSystemTimeAsFileTime", s_filetime);
  register_shim("kernel32.dll", "IsDebuggerPresent", s_zero);
  register_shim("kernel32.dll", "GetProcessHeap", s_heap);
  register_shim("kernel32.dll", "HeapAlloc", s_heap_alloc);
  register_shim("kernel32.dll", "HeapFree", s_heap_free);
  // Phase F batch (docs/import-matrix.json missing imports). Literal
  // dll/name pairs so tools/import_matrix.py counts them exactly.
  register_shim("api-ms-win-crt-string-l1-1-0.dll", "wcsncpy_s", s_wcsncpy_s);
  register_shim("api-ms-win-crt-string-l1-1-0.dll", "strncpy_s", s_strncpy_s);
  register_shim("api-ms-win-crt-string-l1-1-0.dll", "strncmp", s_strncmp);
  register_shim("api-ms-win-crt-string-l1-1-0.dll", "towupper", s_towupper);
  register_shim("api-ms-win-crt-string-l1-1-0.dll", "wcscpy_s", s_wcscpy_s);
  register_shim("api-ms-win-crt-string-l1-1-0.dll", "wcsncat", s_wcsncat);
  register_shim("api-ms-win-crt-string-l1-1-0.dll", "wcsncmp", s_wcsncmp);
  register_shim("api-ms-win-crt-string-l1-1-0.dll", "wcscat_s", s_wcscat_s);
  register_shim("api-ms-win-crt-string-l1-1-0.dll", "towlower", s_towlower);
  register_shim("api-ms-win-crt-string-l1-1-0.dll", "_wcsnicmp", s_wcsnicmp);
  register_shim("api-ms-win-crt-string-l1-1-0.dll", "toupper", s_toupper);
  register_shim("api-ms-win-crt-string-l1-1-0.dll", "iswspace", s_iswspace);
  register_shim("api-ms-win-crt-string-l1-1-0.dll", "wcsncpy", s_wcsncpy);
  register_shim("api-ms-win-crt-string-l1-1-0.dll", "_wcsicmp", s_wcsicmp);
  register_shim("api-ms-win-crt-string-l1-1-0.dll", "_wcsupr", s_wcsupr);
  register_shim("api-ms-win-crt-string-l1-1-0.dll", "_stricmp", s_stricmp);
  register_shim("api-ms-win-crt-string-l1-1-0.dll", "_wcslwr", s_wcslwr);
  register_shim("api-ms-win-crt-string-l1-1-0.dll", "strcpy_s", s_strcpy_s);
  register_shim("api-ms-win-crt-string-l1-1-0.dll", "strncpy", s_strncpy);
  register_shim("api-ms-win-crt-string-l1-1-0.dll", "strcat_s", s_strcat_s);
  register_shim("api-ms-win-crt-string-l1-1-0.dll", "strnlen", s_strnlen);
  register_shim("api-ms-win-crt-string-l1-1-0.dll", "wcsncat_s", s_wcsncat_s);
  register_shim("api-ms-win-crt-string-l1-1-0.dll", "_strnicmp", s_strnicmp);
  register_shim("api-ms-win-crt-string-l1-1-0.dll", "isalpha", s_isalpha);
  register_shim("api-ms-win-crt-string-l1-1-0.dll", "isdigit", s_isdigit);
  register_shim("api-ms-win-crt-string-l1-1-0.dll", "wcsnlen", s_wcsnlen);
  register_shim("api-ms-win-crt-convert-l1-1-0.dll", "atof", s_atof);
  register_shim("api-ms-win-crt-convert-l1-1-0.dll", "wcstoul", s_wcstoul);
  register_shim("api-ms-win-crt-convert-l1-1-0.dll", "wcstol", s_wcstol);
  register_shim("api-ms-win-crt-convert-l1-1-0.dll", "strtoul", s_strtoul);
  register_shim("api-ms-win-crt-convert-l1-1-0.dll", "atoi", s_atoi);
  register_shim("api-ms-win-crt-convert-l1-1-0.dll", "_wtof", s_wtof);
  register_shim("api-ms-win-crt-convert-l1-1-0.dll", "_strtoui64", s_strtoui64);
  register_shim("api-ms-win-crt-convert-l1-1-0.dll", "_itow_s", s_itow_s);
  register_shim("api-ms-win-crt-convert-l1-1-0.dll", "_wcstoui64", s_wcstoui64);
  register_shim("api-ms-win-crt-convert-l1-1-0.dll", "atol", s_atol);
  register_shim("api-ms-win-crt-convert-l1-1-0.dll", "strtol", s_strtol);
  register_shim("api-ms-win-crt-convert-l1-1-0.dll", "_wcstoi64", s_wcstoi64);
  register_shim("api-ms-win-crt-math-l1-1-0.dll", "_fpclass", s_fpclass);
  register_shim("api-ms-win-crt-math-l1-1-0.dll", "_finite", s_finite);
  register_shim("api-ms-win-crt-utility-l1-1-0.dll", "ldiv", s_ldiv);
  register_shim("api-ms-win-crt-utility-l1-1-0.dll", "bsearch", s_bsearch);
  register_shim("api-ms-win-crt-utility-l1-1-0.dll", "qsort", s_qsort);
  register_shim("api-ms-win-crt-utility-l1-1-0.dll", "rand", s_rand);
  register_shim("api-ms-win-crt-runtime-l1-1-0.dll", "_errno", s_errno);
  register_shim("api-ms-win-crt-time-l1-1-0.dll", "_time64", s_time64);
  register_shim("api-ms-win-crt-time-l1-1-0.dll", "_gmtime64", s_gmtime64);
  register_shim("kernel32.dll", "CloseHandle", s_close_handle);
  register_shim("kernel32.dll", "GetLastError", s_get_last_error);
  register_shim("kernel32.dll", "SetLastError", s_set_last_error);
  register_shim("kernel32.dll", "GetCurrentProcess", s_current_process);
  register_shim("kernel32.dll", "GetCurrentThread", s_current_thread);
  register_shim("kernel32.dll", "TryEnterCriticalSection", s_cs_try);
  register_shim("kernel32.dll", "SleepEx", s_sleep_ex);
  register_shim("kernel32.dll", "GetModuleHandleW", s_module_handle_w);
  register_shim("kernel32.dll", "GetModuleHandleA", s_module_handle_a);
  register_shim("kernel32.dll", "FileTimeToSystemTime", s_filetime_to_systime);
  register_shim("kernel32.dll", "FileTimeToLocalFileTime", s_ft_to_local);
  register_shim("kernel32.dll", "LocalFileTimeToFileTime", s_local_to_ft);
  register_shim("kernel32.dll", "InitializeConditionVariable", s_condvar_init);
  register_shim("kernel32.dll", "WakeConditionVariable", s_condvar_wake);
  register_shim("kernel32.dll", "WakeAllConditionVariable", s_condvar_wake_all);
  register_shim("kernel32.dll", "SleepConditionVariableCS", s_condvar_sleep_cs);
  register_shim("kernel32.dll", "SleepConditionVariableSRW", s_condvar_sleep_srw);
  register_shim("kernel32.dll", "QueueUserAPC", s_queue_user_apc);
  register_shim("kernel32.dll", "CreateThread", s_create_thread);
  register_shim("kernel32.dll", "ResumeThread", s_resume_thread);
  register_shim("kernel32.dll", "SuspendThread", s_suspend_thread);
  register_shim("kernel32.dll", "ExitThread", s_exit_thread);
  register_shim("kernel32.dll", "GetExitCodeThread", s_exit_code_thread);
  register_shim("kernel32.dll", "GetExitCodeProcess", s_exit_code_process);
  register_shim("kernel32.dll", "WaitForMultipleObjectsEx", s_wait_multiple);
  register_shim("kernel32.dll", "WaitForMultipleObjects", s_wait_multiple_noex);
  register_shim("kernel32.dll", "DuplicateHandle", s_duplicate_handle);
  register_shim("kernel32.dll", "SetThreadPriority", s_set_thread_priority);
  register_shim("kernel32.dll", "GetThreadPriority", s_get_thread_priority);
  register_shim("kernel32.dll", "SwitchToThread", s_switch_to_thread);
  register_shim("kernel32.dll", "SetThreadPriorityBoost", s_set_thread_boost);
  register_shim("kernel32.dll", "SetThreadAffinityMask", s_set_thread_affinity);
  register_shim("kernel32.dll", "GetProcessAffinityMask", s_get_process_affinity);
  register_shim("kernel32.dll", "SetProcessAffinityMask", s_set_process_affinity);
  register_shim("kernel32.dll", "ExitProcess", s_exit_process);
  register_batch3_shims();
  register_batch4_shims();
  register_msvcp_shims();
  register_user32_window_shims();
  register_user32_raw_input_shims();
  DMC5RT_LOG("dmc5rt", "[win32-shim-v6] crt+sync+user32+phaseF batch3 shims bound");

}
}  // namespace dmc5rt
