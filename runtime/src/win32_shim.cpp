#include "dmc5rt/win32_shim.h"
#include "dmc5rt/window.h"
#include "dmc5rt/raw_input.h"
#include "dmc5rt/log.h"
#include <chrono>
#include <thread>
#include <mutex>
#include <condition_variable>
#include <unordered_map>
#include <memory>
// M2 real shims for the census-pinned surface core. Args rcx,rdx,r8,r9
// (+ stack), return rax. Unbound imports stay nullptr: caller logs+stops.
namespace dmc5rt {
static uint64_t now_ns() {
  return (uint64_t)std::chrono::duration_cast<std::chrono::nanoseconds>(
      std::chrono::steady_clock::now().time_since_epoch()).count();
}
static void s_tick(GuestCtx& c) { c.gpr[RAX] = now_ns() / 1000000; }
static void s_qpc(GuestCtx& c) {
  uint64_t v = now_ns() / 100;  // 10 MHz ticks
  c.gpr[RAX] = guest_write(c, c.gpr[RCX], v) ? 1 : 0;
}
static void s_qpf(GuestCtx& c) {
  uint64_t v = 10000000;
  c.gpr[RAX] = guest_write(c, c.gpr[RCX], v) ? 1 : 0;
}
static void s_tid(GuestCtx& c) {
  c.gpr[RAX] = (uint64_t)std::hash<std::thread::id>{}(
      std::this_thread::get_id()) & 0x7fffffff;
  if (!c.gpr[RAX]) c.gpr[RAX] = 1;
}
static void s_pid(GuestCtx& c) { c.gpr[RAX] = 601150; }
static void s_sleep(GuestCtx& c) {
  uint32_t ms = (uint32_t)c.gpr[RCX];
  if (ms && ms != 0xffffffffu)
    std::this_thread::sleep_for(std::chrono::milliseconds(ms > 100 ? 100 : ms));
  c.gpr[RAX] = 0;
}
static void s_valloc(GuestCtx& c) {  // (addr,size,type,protect) bump heap
  uint64_t size = (c.gpr[RDX] + 0xfff) & ~0xfffull;
  if (!size || c.bump + size > c.mem_size) { c.gpr[RAX] = 0; return; }
  if (!c.bump) c.bump = 0x100000;  // keep low guest addrs null-ish
  if (c.bump + size > c.mem_size) { c.gpr[RAX] = 0; return; }
  c.gpr[RAX] = c.bump; c.bump += size;
}
static void s_vfree(GuestCtx& c) { c.gpr[RAX] = 1; }

// --- M2 batch 2: CRT memory/string + sync + misc (census surface) ---
static bool gcopy(GuestCtx& c, uint64_t d, uint64_t src, uint64_t n) {
  if (!guest_range(c, d, (size_t)n) || !guest_range(c, src, (size_t)n)) return false;
  std::memmove(c.mem + d, c.mem + src, (size_t)n); return true;
}
static void s_memcpy(GuestCtx& c) { c.gpr[RAX] = gcopy(c, c.gpr[RCX], c.gpr[RDX], c.gpr[8]) ? c.gpr[RCX] : 0; }
static void s_memset(GuestCtx& c) {
  if (!guest_range(c, c.gpr[RCX], (size_t)c.gpr[8])) { c.gpr[RAX] = 0; return; }
  std::memset(c.mem + c.gpr[RCX], (int)c.gpr[RDX], (size_t)c.gpr[8]);
  c.gpr[RAX] = c.gpr[RCX];
}
static void s_strlen(GuestCtx& c) {
  uint64_t n = 0; uint8_t b = 1;
  while (guest_read(c, c.gpr[RCX] + n, b) && b) n++;
  c.gpr[RAX] = n;
}
static void s_strcmp(GuestCtx& c) {
  for (uint64_t i = 0;; i++) { uint8_t a = 0, b = 0;
    guest_read(c, c.gpr[RCX] + i, a); guest_read(c, c.gpr[RDX] + i, b);
    if (a != b || !a) { c.gpr[RAX] = (uint64_t)(int64_t)((int)a - (int)b); return; } }
}
struct SyncObj { std::mutex m; std::condition_variable cv; bool signaled = false; bool manual_reset = false; long count = 0; };
static std::unordered_map<uint64_t, std::shared_ptr<SyncObj>>& syncs() {
  static std::unordered_map<uint64_t, std::shared_ptr<SyncObj>> m; return m;
}
static std::shared_ptr<SyncObj> sync_at(uint64_t key, bool create = true) {
  auto& m = syncs(); auto it = m.find(key);
  if (it != m.end()) return it->second;
  if (!create) return nullptr;
  auto o = std::make_shared<SyncObj>(); m[key] = o; return o;
}
static uint64_t next_handle() { static uint64_t h = 0x10000; return h += 0x10; }
static void s_create_event(GuestCtx& c) {  // (attr, manual, initial, name)
  uint64_t h = next_handle(); auto o = sync_at(h);
  {
    std::lock_guard<std::mutex> g(o->m);
    o->manual_reset = c.gpr[RDX] != 0;
    o->signaled = c.gpr[8] != 0;
  }
  c.gpr[RAX] = h;
}
static void s_set_event(GuestCtx& c) {
  auto o = sync_at(c.gpr[RCX], false);
  if (o) { { std::lock_guard<std::mutex> g(o->m); o->signaled = true; } o->cv.notify_all(); }
  c.gpr[RAX] = o ? 1 : 0;
}
static void s_reset_event(GuestCtx& c) {
  auto o = sync_at(c.gpr[RCX], false);
  if (o) { std::lock_guard<std::mutex> g(o->m); o->signaled = false; }
  c.gpr[RAX] = o ? 1 : 0;
}
static void s_wait_single(GuestCtx& c) {  // (handle, timeout_ms)
  auto o = sync_at(c.gpr[RCX], false);
  if (!o) { c.gpr[RAX] = 0xffffffffull; return; }
  uint32_t ms = (uint32_t)c.gpr[RDX];
  std::unique_lock<std::mutex> lk(o->m);
  bool ok = ms == 0xffffffffu ? (o->cv.wait(lk, [&] { return o->signaled || o->count > 0; }), true)
            : o->cv.wait_for(lk, std::chrono::milliseconds(ms),
                             [&] { return o->signaled || o->count > 0; });
  if (ok) {
    if (o->count > 0) o->count--;
    else if (o->signaled && !o->manual_reset) o->signaled = false;
  }
  c.gpr[RAX] = ok ? 0 : 0x102;  // WAIT_OBJECT_0 / WAIT_TIMEOUT
}
static void s_create_sem(GuestCtx& c) {  // (attr, initial, max, name)
  uint64_t h = next_handle(); sync_at(h)->count = (long)c.gpr[RDX];
  c.gpr[RAX] = h;
}
static void s_release_sem(GuestCtx& c) {
  auto o = sync_at(c.gpr[RCX], false);
  if (o) { { std::lock_guard<std::mutex> g(o->m); o->count += (long)c.gpr[RDX]; } o->cv.notify_all(); }
  c.gpr[RAX] = o ? 1 : 0;
}
// SRWLock / CriticalSection / ConditionVariable keyed by guest address.
static void s_srw_init(GuestCtx& c) { sync_at(c.gpr[RCX]); c.gpr[RAX] = 0; }
static void s_srw_acq(GuestCtx& c) { sync_at(c.gpr[RCX])->m.lock(); c.gpr[RAX] = 0; }
static void s_srw_rel(GuestCtx& c) { auto o = sync_at(c.gpr[RCX], false); if (o) o->m.unlock(); c.gpr[RAX] = 0; }
static void s_cs_init(GuestCtx& c) { sync_at(c.gpr[RCX]); c.gpr[RAX] = 1; }
static void s_filetime(GuestCtx& c) {  // 100ns since 1601 approx from steady clock offset
  uint64_t v = now_ns() / 100 + 116444736000000000ull;
  c.gpr[RAX] = guest_write(c, c.gpr[RCX], v) ? 0 : 0;
}
static void s_zero(GuestCtx& c) { c.gpr[RAX] = 0; }
static void s_heap(GuestCtx& c) { c.gpr[RAX] = 0x60000; }
static void s_heap_alloc(GuestCtx& c) {  // (heap, flags, size) -> bump
  GuestCtx& g = c; uint64_t save = g.gpr[RDX]; g.gpr[RDX] = g.gpr[8];
  s_valloc(g); g.gpr[RDX] = save;
}

void register_win32_shims() {
  register_shim("kernel32.dll", "GetTickCount64", s_tick);
  register_shim("kernel32.dll", "GetTickCount", s_tick);
  register_shim("kernel32.dll", "QueryPerformanceCounter", s_qpc);
  register_shim("kernel32.dll", "QueryPerformanceFrequency", s_qpf);
  register_shim("kernel32.dll", "GetCurrentThreadId", s_tid);
  register_shim("kernel32.dll", "GetCurrentProcessId", s_pid);
  register_shim("kernel32.dll", "Sleep", s_sleep);
  register_shim("kernel32.dll", "VirtualAlloc", s_valloc);
  register_shim("kernel32.dll", "VirtualFree", s_vfree);

  for (const char* dll : {"vcruntime140.dll", "api-ms-win-crt-string-l1-1-0.dll"}) {
    register_shim(dll, "memcpy", s_memcpy); register_shim(dll, "memmove", s_memcpy);
    register_shim(dll, "memset", s_memset); register_shim(dll, "strlen", s_strlen);
    register_shim(dll, "strcmp", s_strcmp);
  }
  register_shim("kernel32.dll", "CreateEventW", s_create_event);
  register_shim("kernel32.dll", "SetEvent", s_set_event);
  register_shim("kernel32.dll", "ResetEvent", s_reset_event);
  register_shim("kernel32.dll", "WaitForSingleObject", s_wait_single);
  register_shim("kernel32.dll", "WaitForSingleObjectEx", s_wait_single);
  register_shim("kernel32.dll", "CreateSemaphoreW", s_create_sem);
  register_shim("kernel32.dll", "ReleaseSemaphore", s_release_sem);
  register_shim("kernel32.dll", "InitializeSRWLock", s_srw_init);
  register_shim("kernel32.dll", "AcquireSRWLockExclusive", s_srw_acq);
  register_shim("kernel32.dll", "AcquireSRWLockShared", s_srw_acq);
  register_shim("kernel32.dll", "ReleaseSRWLockExclusive", s_srw_rel);
  register_shim("kernel32.dll", "ReleaseSRWLockShared", s_srw_rel);
  register_shim("kernel32.dll", "InitializeCriticalSection", s_cs_init);
  register_shim("kernel32.dll", "InitializeCriticalSectionAndSpinCount", s_cs_init);
  register_shim("kernel32.dll", "EnterCriticalSection", s_srw_acq);
  register_shim("kernel32.dll", "LeaveCriticalSection", s_srw_rel);
  register_shim("kernel32.dll", "DeleteCriticalSection", s_zero);
  register_shim("kernel32.dll", "GetSystemTimeAsFileTime", s_filetime);
  register_shim("kernel32.dll", "IsDebuggerPresent", s_zero);
  register_shim("kernel32.dll", "GetProcessHeap", s_heap);
  register_shim("kernel32.dll", "HeapAlloc", s_heap_alloc);
  register_shim("kernel32.dll", "HeapFree", s_vfree);
  register_user32_window_shims();
  register_user32_raw_input_shims();
  DMC5RT_LOG("dmc5rt", "[win32-shim-v4] crt+sync+user32 shims bound");

}
}  // namespace dmc5rt
