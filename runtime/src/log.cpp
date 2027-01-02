#include "dmc5rt/log.h"
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <mutex>
#include <string>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <cstring>
#include <cctype>
#include "dmc5rt/guest.h"
#include "dmc5rt/dx11_vulkan.h"
#include "dmc5rt/win32_shim.h"
#include <csignal>
#include <unistd.h>
#include <sys/syscall.h>
#include <fstream>
#include <sstream>
#ifdef __ANDROID__
#include <android/log.h>
#endif
extern "C" __attribute__((weak)) unsigned long recomp_last_dispatch_no(void);
extern "C" __attribute__((weak)) uint64_t recomp_last_dispatch(void);
extern "C" __attribute__((weak)) const char* recomp_last_import(void);
extern "C" __attribute__((weak)) void recomp_dump_import_hist(void);
namespace dmc5rt {
// Weak fallbacks: mock link without dx11_vulkan.cpp (CI link mock)
__attribute__((weak)) uint64_t dx11_shader_count(){return 0;}
__attribute__((weak)) uint64_t dx11_draw_count(){return 0;}
__attribute__((weak)) const char* dx11_last_com_name(){return "none";}
void log_line(const char* tag, const char* msg) {
#ifdef __ANDROID__
  __android_log_print(ANDROID_LOG_INFO, tag, "%s", msg);
#else
  std::fprintf(stderr, "[%s] %s\n", tag, msg);
#endif
}
namespace {
std::atomic<uint64_t> g_read_ops{0}, g_read_bytes{0}, g_write_ops{0},
    g_write_bytes{0}, g_msgq{0};
std::atomic<int> g_threads{0};
struct Waiter { const char* what; uint64_t handle; uint32_t timeout_ms;
                uint64_t dispatch; uint64_t tid; uint64_t tok; bool used;
                uint32_t guest_tid;
                uint64_t ret;  // guest return address of the wait call
                char handles[192];  // WaitMultiple full set, else empty
                std::chrono::steady_clock::time_point since;
                uint32_t owner_tid = 0; uint64_t owner_ret = 0; };
std::mutex g_wait_m;
// Fixed slots, no per-wait unordered_map node/string alloc: SRW
// acquire/release pairs call diag_wait_begin/end every time and
// the guest does them in spin loops (device 2026-12-27 slow run).
Waiter g_waiters[512]{};
uint64_t g_waiters_dropped = 0;  // guarded by g_wait_m
std::atomic<uint64_t> g_wait_seq{0};
struct WaitTrace { uint64_t seq, dispatch, handle, tid, waited_ms, ret;
                   uint32_t timeout_ms; char what[40]; char result[24]; };
WaitTrace g_wait_ring[256];
uint64_t g_wait_ring_n = 0;  // guarded by g_wait_m
uint64_t host_tid() {
  return (uint64_t)std::hash<std::thread::id>{}(std::this_thread::get_id());
}
void wait_trace(const char* what, uint64_t handle, uint32_t timeout_ms,
                const char* result, uint64_t waited_ms, uint64_t ret = 0) {
  std::lock_guard<std::mutex> g(g_wait_m);
  WaitTrace& e = g_wait_ring[g_wait_ring_n % 256];
  e.seq = g_wait_ring_n++; e.handle = handle; e.timeout_ms = timeout_ms;
  e.waited_ms = waited_ms; e.tid = host_tid(); e.ret = ret;
  e.dispatch = recomp_last_dispatch_no ? recomp_last_dispatch_no() : 0;
  std::snprintf(e.what, sizeof e.what, "%s", what ? what : "?");
  std::snprintf(e.result, sizeof e.result, "%s", result ? result : "");
}
}  // namespace
void diag_file_read(uint64_t b) { g_read_ops++; g_read_bytes += b; }
void diag_file_write(uint64_t b) { g_write_ops++; g_write_bytes += b; }
void diag_thread_delta(int d) { g_threads += d; }
int diag_thread_count() { return g_threads.load(); }
void diag_msgq(uint64_t n) { g_msgq = n; }
uint64_t diag_wait_begin(const char* what, uint64_t handle, uint32_t ms,
                         uint64_t ret_addr) {
  uint64_t tok = ++g_wait_seq;
  wait_trace(what, handle, ms, "begin", 0, ret_addr);
  std::lock_guard<std::mutex> g(g_wait_m);
  // Evidence bug (2026-12-28 presents stall): tok%128 overwrote a
  // still-blocked waiter whenever 128 newer waits began (SRW churn),
  // so heartbeat showed 3 waiters out of 28 threads and the rest
  // looked idle. Allocate a free slot; never evict a live waiter.
  for (auto& w : g_waiters) {
    if (w.used) continue;
    w = {what, handle, ms,
         recomp_last_dispatch_no ? recomp_last_dispatch_no() : 0,
         host_tid(), tok, true, guest_current_tid(), ret_addr, {0},
         std::chrono::steady_clock::now(), 0, 0};
    return tok;
  }
  g_waiters_dropped++;
  return tok;
}
uint64_t diag_wait_begin_multi(const char* what, const uint64_t* handles,
                               size_t count, uint32_t ms, uint64_t ret_addr) {
  uint64_t tok = diag_wait_begin(what, count ? handles[0] : 0, ms, ret_addr);
  std::lock_guard<std::mutex> g(g_wait_m);
  for (auto& w : g_waiters) {
    if (!w.used || w.tok != tok) continue;
    size_t off = 0;
    for (size_t i = 0; i < count && off + 20 < sizeof w.handles; i++)
      off += (size_t)std::snprintf(w.handles + off,
              sizeof w.handles - off, "%s0x%llx", i ? "," : "",
              (unsigned long long)handles[i]);
    break;
  }
  return tok;
}
void diag_wait_set_owner(uint64_t token, uint32_t owner_tid,
                         uint64_t owner_ret) {
  std::lock_guard<std::mutex> g(g_wait_m);
  for (auto& w : g_waiters)
    if (w.used && w.tok == token) {
      w.owner_tid = owner_tid; w.owner_ret = owner_ret; return;
    }
}
bool diag_guest_waiting_infinite(uint32_t guest_tid, uint64_t min_age_ms) {
  if (!guest_tid) return false;
  auto now = std::chrono::steady_clock::now();
  std::lock_guard<std::mutex> g(g_wait_m);
  for (auto& w : g_waiters) {
    if (!w.used || w.guest_tid != guest_tid ||
        w.timeout_ms != 0xffffffffu) continue;
    if (!std::strcmp(w.what, "GetMessageW") ||
        !std::strcmp(w.what, "WaitMessage") ||
        !std::strcmp(w.what, "SleepINFINITE")) continue;
    auto age = std::chrono::duration_cast<std::chrono::milliseconds>(
        now - w.since).count();
    if (age >= (long long)min_age_ms) return true;
  }
  return false;
}
size_t diag_waiter_count() {
  std::lock_guard<std::mutex> g(g_wait_m);
  size_t n = 0; for (auto& w : g_waiters) if (w.used) n++;
  return n;
}
void diag_wait_event(const char* what, uint64_t handle, const char* result) {
  wait_trace(what, handle, 0, result, 0);
}
void diag_wait_end(uint64_t tok, const char* result) {
  Waiter w; bool found = false;
  { std::lock_guard<std::mutex> g(g_wait_m);
    for (auto& slot : g_waiters)
      if (slot.used && slot.tok == tok) {
        w = slot; slot.used = false; found = true; break;
      } }
  if (!found) return;
  auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(
      std::chrono::steady_clock::now() - w.since).count();
  wait_trace(w.what, w.handle, w.timeout_ms, result, (uint64_t)ms, w.ret);
  // Only long waits are news; short polls would flood the log.
  if (ms >= 1000)
    std::fprintf(stderr,
        "checkpoint wait_end what=%s handle=0x%llx timeout=%u waited_ms=%lld result=%s\n",
        w.what, (unsigned long long)w.handle, w.timeout_ms,
        (long long)ms, result);
}
struct Inflight { const char* what; uint64_t tok; bool used;
                  std::chrono::steady_clock::time_point since; };
Inflight g_inflight[256]{};
uint64_t g_inflight_dropped = 0;  // guarded by g_wait_m
std::atomic<uint64_t> g_inflight_seq{0};
uint64_t diag_inflight_begin(const char* what) {
  uint64_t tok = ++g_inflight_seq;
  std::lock_guard<std::mutex> g(g_wait_m);
  // Same overwrite bug as waiters: tok%64 let frequent bridge calls
  // evict a genuinely stuck host call before heartbeat saw it.
  for (auto& e : g_inflight) {
    if (e.used) continue;
    e = {what, tok, true, std::chrono::steady_clock::now()};
    return tok;
  }
  g_inflight_dropped++;
  return tok;
}
void diag_inflight_end(uint64_t tok) {
  std::lock_guard<std::mutex> g(g_wait_m);
  for (auto& e : g_inflight)
    if (e.used && e.tok == tok) { e.used = false; break; }
}
size_t diag_inflight_count() {
  std::lock_guard<std::mutex> g(g_wait_m);
  size_t n = 0; for (auto& e : g_inflight) if (e.used) n++;
  return n;
}
// Per-guest-thread registry for heartbeat: which host thread is
// running (R), sleeping in kernel (S/D), and how much CPU it burned
// since the last heartbeat. A producer stuck in guest atomic spin
// shows R + CPU delta; one parked in a host mutex shows S + ~0.
struct ThreadReg { bool used; uint32_t guest_tid; int host_tid;
                   uint64_t start; uint64_t last_cpu_ticks;
                   std::chrono::steady_clock::time_point since; };
ThreadReg g_thread_regs[128]{};
uint64_t thread_cpu_ticks(int host_tid, char* state_out) {
  std::ifstream f("/proc/self/task/" + std::to_string(host_tid) + "/stat");
  std::string line; if (!std::getline(f, line)) return 0;
  auto rp = line.rfind(')'); if (rp == std::string::npos) return 0;
  std::istringstream ss(line.substr(rp + 2));
  char state = '?'; ss >> state;
  if (state_out) *state_out = state;
  uint64_t v = 0, utime = 0, stime = 0;
  for (int i = 0; i < 10; i++) ss >> v;  // fields 4..13
  ss >> utime >> stime;                  // fields 14,15
  return utime + stime;
}
void diag_thread_begin(uint32_t guest_tid, uint64_t start) {
  int ht = (int)syscall(SYS_gettid);
  std::lock_guard<std::mutex> g(g_wait_m);
  for (auto& t : g_thread_regs) {
    if (t.used) continue;
    char st = '?';
    t = {true, guest_tid, ht, start, thread_cpu_ticks(ht, &st),
         std::chrono::steady_clock::now()};
    return;
  }
}
void diag_thread_end() {
  int ht = (int)syscall(SYS_gettid);
  std::lock_guard<std::mutex> g(g_wait_m);
  for (auto& t : g_thread_regs)
    if (t.used && t.host_tid == ht) { t.used = false; break; }
}
void diag_fail(const char* kind, const char* name) {
  static std::mutex m; static std::unordered_set<std::string> seen;
  std::string key = std::string(kind) + ":" + name;
  { std::lock_guard<std::mutex> g(m);
    if (!seen.insert(key).second) return; }
  std::fprintf(stderr, "checkpoint fail kind=%s name=%s dispatch=%lu\n",
      kind, name, recomp_last_dispatch_no ? recomp_last_dispatch_no() : 0ul);
  std::fflush(stderr);
}
struct AudioAttempt { uint64_t seq, dispatch, result; char what[32]; char detail[128]; };
AudioAttempt g_audio_attempts[128];
std::atomic<uint64_t> g_audio_attempt_n{0};
bool audio_relevant(const char* what, const char* detail, uint64_t result) {
  std::string d = detail ? detail : "";
  for (char& ch : d) ch = (char)std::tolower((uint8_t)ch);
  static const char* keys[] = {"audio","xaudio","mmdevice","mmdevices",
    "dsound","directsound","avrt","wasapi","endpoint","render","capture",
    "bcde0395","5a508685","3901cc3f","coinitialize","cocreate","clsid"};
  for (const char* k : keys) if (d.find(k) != std::string::npos) return true;
  std::string w = what ? what : "";
  if (w.find("CoCreate") != std::string::npos ||
      w.find("CoInitialize") != std::string::npos ||
      w.find("XAudio") != std::string::npos ||
      w.find("DirectSound") != std::string::npos) return true;
  return result == 0 && (w.find("LoadLibrary") != std::string::npos ||
                         w.find("GetProc") != std::string::npos ||
                         w.find("GetModuleHandle") != std::string::npos);
}
void audio_attempt(const char* what, const char* detail, uint64_t result) {
  uint64_t n = g_audio_attempt_n++;
  AudioAttempt& e = g_audio_attempts[n % 128];
  e.seq = n; e.result = result;
  e.dispatch = recomp_last_dispatch_no ? recomp_last_dispatch_no() : 0;
  std::snprintf(e.what, sizeof e.what, "%s", what ? what : "?");
  std::snprintf(e.detail, sizeof e.detail, "%s", detail ? detail : "");
  if (audio_relevant(what, detail, result)) {
    std::fprintf(stderr,
        "checkpoint audio_attempt seq=%llu dispatch=%llu what=%s detail=%s result=0x%llx\n",
        (unsigned long long)n, (unsigned long long)e.dispatch, e.what,
        e.detail, (unsigned long long)result);
    std::fflush(stderr);
  }
}
struct OpenTrace { uint64_t seq, dispatch, result, size;
                   char op[24]; char path[192]; };
OpenTrace g_opens[256];
std::atomic<uint64_t> g_open_n{0};
bool open_relevant(const char* path, uint64_t result) {
  if (result == 0 || result == ~0ull) return true;
  std::string d = path ? path : "";
  for (char& ch : d) ch = (char)std::tolower((uint8_t)ch);
  static const char* keys[] = {".bnk",".wem",".pck","sound","audio",
    "wwise","bank","music","voice",".ini",".pak",".mp3",".ogg",".wav"};
  for (const char* k : keys) if (d.find(k) != std::string::npos) return true;
  return false;
}
void open_trace(const char* op, const char* path, uint64_t result,
                uint64_t size) {
  uint64_t n = g_open_n++;
  OpenTrace& e = g_opens[n % 256];
  e.seq = n; e.result = result; e.size = size;
  e.dispatch = recomp_last_dispatch_no ? recomp_last_dispatch_no() : 0;
  std::snprintf(e.op, sizeof e.op, "%s", op ? op : "?");
  std::snprintf(e.path, sizeof e.path, "%s", path ? path : "");
  if (open_relevant(path, result)) {
    std::fprintf(stderr,
        "checkpoint open_trace seq=%llu dispatch=%llu op=%s path=%s "
        "result=0x%llx size=%llu\n",
        (unsigned long long)n, (unsigned long long)e.dispatch, e.op,
        e.path, (unsigned long long)result, (unsigned long long)size);
    std::fflush(stderr);
  }
}
struct ShutdownTrace { uint64_t seq, dispatch, tid; int64_t code;
                       char what[32]; char detail[128]; };
ShutdownTrace g_shutdown[64];
std::atomic<uint64_t> g_shutdown_n{0};
void shutdown_trace(const char* what, const char* detail, int64_t code) {
  uint64_t n = g_shutdown_n++;
  ShutdownTrace& e = g_shutdown[n % 64];
  e.seq = n; e.code = code; e.tid = host_tid();
  e.dispatch = recomp_last_dispatch_no ? recomp_last_dispatch_no() : 0;
  std::snprintf(e.what, sizeof e.what, "%s", what ? what : "?");
  std::snprintf(e.detail, sizeof e.detail, "%s", detail ? detail : "");
  std::fprintf(stderr,
      "checkpoint shutdown seq=%llu dispatch=%llu tid=%llu what=%s "
      "detail=%s code=%lld\n",
      (unsigned long long)n, (unsigned long long)e.dispatch,
      (unsigned long long)e.tid, e.what, e.detail, (long long)code);
  std::fflush(stderr);
  // Term-caller in the same ordered grep as the init steps: a
  // shutdown gate line with no preceding verify/load/co_create
  // lines proves teardown ran without sink init ever starting.
  char d[160];
  std::snprintf(d, sizeof d, "%s %s", what ? what : "?", detail ? detail : "");
  wwise_gate("shutdown", d, (uint64_t)code);
}
std::atomic<uint64_t> g_wwise_gate_n{0};
// First-512 gate ring, dumped at fault (recomp_dump_wwise_gate).
// Device 2026-12-27 (f39069b): the rerun grep tail -60 showed only
// seq52-105 -- WMI CoCreate + scheduler CreateThread spam -- so the
// verify_version/load_library/get_proc_address steps at seq<52 were
// cut off and the run could not name where sink init stopped.
// Scheduler stage is capped hard (first 6 prints total) and the
// fault dump replays the ordered non-scheduler sequence from seq0,
// so one terminal tail always contains the whole gate story.
struct GateEntry { uint64_t seq, dispatch, result; char stage[24];
                   char detail[160]; };
GateEntry g_gate_ring[512];
std::mutex g_gate_m;
void wwise_gate(const char* stage, const char* detail, uint64_t result) {
  static std::unordered_map<std::string, uint32_t> seen;
  static uint32_t scheduler_prints = 0;
  std::string key = std::string(stage ? stage : "?") + "|" +
                    (detail ? detail : "");
  uint64_t dispatch = recomp_last_dispatch_no
                          ? recomp_last_dispatch_no() : 0;
  uint64_t n;
  {
    std::lock_guard<std::mutex> g(g_gate_m);
    n = g_wwise_gate_n++;
    if (n < 512) {
      GateEntry& e = g_gate_ring[n];
      e.seq = n; e.dispatch = dispatch; e.result = result;
      std::snprintf(e.stage, sizeof e.stage, "%s", stage ? stage : "?");
      std::snprintf(e.detail, sizeof e.detail, "%s", detail ? detail : "");
    }
    if (stage && std::strcmp(stage, "scheduler") == 0 &&
        ++scheduler_prints > 6)
      return;  // scheduler thread spam must not bury the gate steps
    if (++seen[key] > 8) return;  // first 8 per stage+detail only
  }
  std::fprintf(stderr,
      "checkpoint wwise_gate seq=%llu dispatch=%llu stage=%s detail=%s "
      "result=0x%llx\n",
      (unsigned long long)n, (unsigned long long)dispatch,
      stage ? stage : "?", detail ? detail : "",
      (unsigned long long)result);
  std::fflush(stderr);
}
namespace {
std::mutex g_loaded_m;
std::unordered_set<std::string>& loaded_modules() {
  static std::unordered_set<std::string> s = {
      // Statically imported by the exe (census) + always-loaded
      // system modules. Dynamic audio / delay-import modules are
      // deliberately absent until LoadLibrary marks them.
      "kernel32.dll", "kernelbase.dll", "ntdll.dll", "user32.dll",
      "gdi32.dll", "advapi32.dll", "ole32.dll", "oleaut32.dll",
      "shell32.dll", "winmm.dll", "ws2_32.dll", "winhttp.dll",
      "d3d11.dll", "dxgi.dll", "vcruntime140.dll", "msvcp140.dll",
      "concrt140.dll", "ucrtbase.dll", "dbghelp.dll", "setupapi.dll",
      "hid.dll", "mfplat.dll", "mfreadwrite.dll", "xinput1_3.dll",
      "dinput8.dll", "imm32.dll", "iphlpapi.dll", "amd_ags_x64.dll",
      "bcrypt.dll", "cfgmgr32.dll", "combase.dll", "rpcrt4.dll",
      "sechost.dll", "shcore.dll", "propsys.dll", "powrprof.dll"};
  return s;
}
}  // namespace
bool gate_module_loaded(const char* leaf_lower) {
  if (!leaf_lower) return false;
  std::string leaf = leaf_lower;
  if (leaf.rfind("api-ms-win-", 0) == 0 ||
      leaf.rfind("ext-ms-win-", 0) == 0) return true;
  std::lock_guard<std::mutex> g(g_loaded_m);
  return loaded_modules().count(leaf) != 0;
}
void gate_module_mark_loaded(const char* leaf_lower) {
  if (!leaf_lower || !*leaf_lower) return;
  std::lock_guard<std::mutex> g(g_loaded_m);
  loaded_modules().insert(leaf_lower);
}
}  // namespace dmc5rt
extern "C" int recomp_guest_thread_count() {
  return dmc5rt::diag_thread_count();
}
extern "C" void recomp_dump_shutdown() {
  uint64_t n = dmc5rt::g_shutdown_n.load();
  std::fprintf(stderr, "checkpoint shutdown_total=%llu\n",
               (unsigned long long)n);
  uint64_t from = n > 64 ? n - 64 : 0;
  for (uint64_t i = from; i < n; i++) {
    const auto& e = dmc5rt::g_shutdown[i % 64];
    std::fprintf(stderr,
        "checkpoint shutdown_dump seq=%llu dispatch=%llu tid=%llu "
        "what=%s detail=%s code=%lld\n",
        (unsigned long long)e.seq, (unsigned long long)e.dispatch,
        (unsigned long long)e.tid, e.what, e.detail,
        (long long)e.code);
  }
  std::fflush(stderr);
}
extern "C" void recomp_dump_opens() {
  uint64_t n = dmc5rt::g_open_n.load(); if (!n) return;
  // Last 48: gate_dump must fit one terminal tail with the
  // histogram + post_rtv dump, not push them out of it.
  uint64_t from = n > 48 ? n - 48 : 0;
  for (uint64_t i = from; i < n; i++) {
    const auto& e = dmc5rt::g_opens[i % 256];
    std::fprintf(stderr,
        "checkpoint open_dump seq=%llu dispatch=%llu op=%s path=%s "
        "result=0x%llx size=%llu\n",
        (unsigned long long)e.seq, (unsigned long long)e.dispatch, e.op,
        e.path, (unsigned long long)e.result,
        (unsigned long long)e.size);
  }
  std::fflush(stderr);
}
extern "C" void recomp_dump_audio_attempts() {
  uint64_t n = dmc5rt::g_audio_attempt_n.load(); if (!n) return;
  uint64_t from = n > 48 ? n - 48 : 0;
  for (uint64_t i = from; i < n; i++) {
    const auto& e = dmc5rt::g_audio_attempts[i % 128];
    std::fprintf(stderr,
        "checkpoint audio_attempt_dump seq=%llu dispatch=%llu what=%s detail=%s result=0x%llx\n",
        (unsigned long long)e.seq, (unsigned long long)e.dispatch, e.what,
        e.detail, (unsigned long long)e.result);
  }
}
extern "C" void recomp_dump_wwise_gate() {
  using namespace dmc5rt;
  uint64_t n = g_wwise_gate_n.load();
  std::fprintf(stderr, "checkpoint wwise_gate_total=%llu\n",
               (unsigned long long)n);
  // Replay from seq0, scheduler filtered: verify/load/proc/co steps
  // precede the WMI/scheduler noise and must survive the tail cut.
  uint64_t shown = 0;
  for (uint64_t i = 0; i < n && i < 512 && shown < 110; i++) {
    const GateEntry& e = g_gate_ring[i];
    if (std::strcmp(e.stage, "scheduler") == 0 && shown > 0) continue;
    std::fprintf(stderr,
        "checkpoint wwise_gate_dump seq=%llu dispatch=%llu stage=%s "
        "detail=%s result=0x%llx\n",
        (unsigned long long)e.seq, (unsigned long long)e.dispatch,
        e.stage, e.detail, (unsigned long long)e.result);
    shown++;
  }
  std::fflush(stderr);
}
extern "C" void recomp_dump_waits() {
  using namespace dmc5rt;
  auto now = std::chrono::steady_clock::now();
  std::lock_guard<std::mutex> g(g_wait_m);
  for (auto& w : g_waiters) { if (!w.used) continue;
    auto age = std::chrono::duration_cast<std::chrono::milliseconds>(
        now - w.since).count();
    std::fprintf(stderr,
        "checkpoint wait_current what=%s handle=0x%llx timeout=%u "
        "dispatch=%llu tid=%llu ret=0x%llx age_ms=%lld\n",
        w.what, (unsigned long long)w.handle,
        w.timeout_ms, (unsigned long long)w.dispatch,
        (unsigned long long)w.tid, (unsigned long long)w.ret,
        (long long)age);
  }
  uint64_t n = g_wait_ring_n;
  uint64_t from = n > 64 ? n - 64 : 0;  // tail-readable
  for (uint64_t i = from; i < n; i++) {
    const auto& e = g_wait_ring[i % 256];
    std::fprintf(stderr,
        "checkpoint wait_dump seq=%llu dispatch=%llu what=%s handle=0x%llx "
        "timeout=%u result=%s waited_ms=%llu tid=%llu ret=0x%llx\n",
        (unsigned long long)e.seq, (unsigned long long)e.dispatch, e.what,
        (unsigned long long)e.handle, e.timeout_ms, e.result,
        (unsigned long long)e.waited_ms, (unsigned long long)e.tid,
        (unsigned long long)e.ret);
  }
  std::fflush(stderr);
}
namespace dmc5rt {
// Wwise init watchpoint: objdump 0x1427f8380 checks byte
// [*(0x147d7c8c0)+0x3cd]; 0 -> Term 0x1427f8500 -> null [rdi+0x68]
// fault. Poll flag + Term object field, log every transition with
// dispatch so the run names when/if init ever sets it.
static void wwise_watch() {
  static uint64_t last_ptr = ~0ull; static int last_flag = -1;
  static uint64_t last_field = ~0ull;
  uint64_t ptr = 0; int flag = -1; uint64_t field = 0;
  if (guest_page_mapped(0x147d7c8c0ull)) {
    std::memcpy(&ptr, (void*)(uintptr_t)0x147d7c8c0ull, 8);
    if (ptr >= 0x10000 && guest_page_mapped(ptr + 0x3cd))
      flag = *(volatile uint8_t*)(uintptr_t)(ptr + 0x3cd);
  }
  if (guest_page_mapped(0x147e67860ull + 0x68))
    std::memcpy(&field, (void*)(uintptr_t)(0x147e67860ull + 0x68), 8);
  if (ptr != last_ptr || flag != last_flag || field != last_field) {
    std::fprintf(stderr,
        "checkpoint wwise_watch ptr=0x%llx flag=%d term_field68=0x%llx dispatch=%lu\n",
        (unsigned long long)ptr, flag, (unsigned long long)field,
        recomp_last_dispatch_no ? recomp_last_dispatch_no() : 0ul);
    std::fflush(stderr);
    last_ptr = ptr; last_flag = flag; last_field = field;
  }
}
void diag_start_heartbeat() {
  static std::once_flag once;
  std::call_once(once, [] {
    const char* e = std::getenv("DMC5RT_HEARTBEAT_SEC");
    int sec = e ? std::atoi(e) : 10;
    if (sec <= 0) return;
    std::thread([sec] {
      auto t0 = std::chrono::steady_clock::now();
      // Stall watchdog: device 2026-12-27 burned the full 300s
      // entry timeout (450s total) with dispatch frozen at
      // 11.35M. Frozen dispatch + no Present yet for
      // DMC5RT_STALL_SEC (default 40, 0=off) = spin/deadlock:
      // SIGTERM into the harness stall dump, exit 124 in ~40s
      // instead of 300s. Presents>0 disarms (title idle is legit).
      const char* se = std::getenv("DMC5RT_STALL_SEC");
      const long stall_sec = se ? std::atol(se) : 40;
      // Post-Present stall: progress = presents + file reads. Both
      // frozen while dispatch climbs (spin) or waiters park INFINITE
      // is a loading deadlock, not title idle (title keeps
      // presenting). Default 180s so a long shader-compile burst
      // (presents frozen, reads frozen, CPU busy) is not killed
      // early; DMC5RT_STALL_SEC2=0 disables.
      const char* se2 = std::getenv("DMC5RT_STALL_SEC2");
      const long stall_sec2 = se2 ? std::atol(se2) : 180;
      unsigned long last_disp = 0;
      uint64_t last_prog = 0;
      auto last_progress = t0;
      auto last_prog_at = t0;
      for (;;) {
        for (int i = 0; i < sec * 4; i++) {
          wwise_watch();
          std::this_thread::sleep_for(std::chrono::milliseconds(250));
        }
        auto up = std::chrono::duration_cast<std::chrono::seconds>(
            std::chrono::steady_clock::now() - t0).count();
        // Crash 2027-01-01 (lib 95de8be, presents=5220, then app
        // gone with NO app_fault/app_crash line): a fault would
        // have logged through the handler chain, so SIGKILL
        // (lmkd/OOM) is the suspect -- but no memory line existed
        // to prove it. Log RSS + MemAvailable every heartbeat.
        long rss_kb = -1, avail_kb = -1;
        { std::ifstream f("/proc/self/status"); std::string l;
          while (std::getline(f, l))
            if (l.rfind("VmRSS:", 0) == 0) { rss_kb = std::atol(l.c_str() + 6); break; } }
        { std::ifstream f("/proc/meminfo"); std::string l;
          while (std::getline(f, l))
            if (l.rfind("MemAvailable:", 0) == 0) { avail_kb = std::atol(l.c_str() + 13); break; } }
        std::fprintf(stderr,
            "checkpoint heartbeat up=%llds dispatch=%lu last=0x%llx "
            "last_import=%s rss_kb=%ld mem_avail_kb=%ld "
            "reads=%llu/%lluB writes=%llu/%lluB threads=%d msgq=%llu waiters=%ld presents=%llu shader=%llu draw=%llu last_com=%s\n",
            (long long)up,
            recomp_last_dispatch_no ? recomp_last_dispatch_no() : 0ul,
            (unsigned long long)(recomp_last_dispatch ? recomp_last_dispatch() : 0),
            recomp_last_import ? recomp_last_import() : "-",
            rss_kb, avail_kb,
            (unsigned long long)g_read_ops.load(),
            (unsigned long long)g_read_bytes.load(),
            (unsigned long long)g_write_ops.load(),
            (unsigned long long)g_write_bytes.load(),
            g_threads.load(), (unsigned long long)g_msgq.load(),
            [] { std::unique_lock<std::mutex> g(g_wait_m, std::try_to_lock);
                 if (!g.owns_lock()) return -1L;  // unknown, not 0
                 long n=0; for (auto& w : g_waiters) if (w.used) n++;
                 return n; }(),
            (unsigned long long)dx11_present_count(),
            (unsigned long long)dx11_shader_count(),
            (unsigned long long)dx11_draw_count(), dx11_last_com_name());
        // Every 30s: what the guest has been calling.
        { static unsigned beats = 0;
          if (++beats % 3 == 0 && recomp_dump_import_hist)
            recomp_dump_import_hist(); }
        // Log garbage (2027-01-01): waiter+thread dump every 10s
        // was ~1200 of 8388 log lines; summary stays 10s, full
        // dump 60s (stall watchdog below unchanged).
        static unsigned dump_beats = 0;
        bool full_dump = (++dump_beats % 6 == 1);
        std::unique_lock<std::mutex> g(g_wait_m, std::try_to_lock);
        if (!g.owns_lock()) { std::fflush(stderr); continue; }
        if (!full_dump) { std::fflush(stderr); } else {
        int shown = 0;
        for (auto& w : g_waiters) {
          if (!w.used) continue;
          if (shown++ >= 40) break;
          auto age = std::chrono::duration_cast<std::chrono::seconds>(
              std::chrono::steady_clock::now() - w.since).count();
          std::fprintf(stderr,
              "checkpoint heartbeat waiter what=%s handle=0x%llx handles=%s timeout=%u "
              "age=%llds dispatch_at_wait=%llu ret=0x%llx guest_tid=%u "
              "owner_tid=%u owner_ret=0x%llx\n",
              w.what,
              (unsigned long long)w.handle,
              w.handles[0] ? w.handles : "-", w.timeout_ms,
              (long long)age, (unsigned long long)w.dispatch,
              (unsigned long long)w.ret, w.guest_tid, w.owner_tid,
              (unsigned long long)w.owner_ret);
        }
        for (auto& e : g_inflight) {
          if (!e.used) continue;
          auto age = std::chrono::duration_cast<std::chrono::seconds>(
              std::chrono::steady_clock::now() - e.since).count();
          if (age >= 1)
            std::fprintf(stderr,
                "checkpoint heartbeat inflight what=%s age=%llds\n",
                e.what, (long long)age);
        }
        if (g_waiters_dropped || g_inflight_dropped)
          std::fprintf(stderr,
              "checkpoint heartbeat registry_dropped waiters=%llu inflight=%llu\n",
              (unsigned long long)g_waiters_dropped,
              (unsigned long long)g_inflight_dropped);
        for (auto& t : g_thread_regs) {
          if (!t.used) continue;
          char state = '?';
          uint64_t cpu = thread_cpu_ticks(t.host_tid, &state);
          uint64_t delta = cpu >= t.last_cpu_ticks
                               ? cpu - t.last_cpu_ticks : 0;
          t.last_cpu_ticks = cpu;
          auto age = std::chrono::duration_cast<std::chrono::seconds>(
              std::chrono::steady_clock::now() - t.since).count();
          std::fprintf(stderr,
              "checkpoint heartbeat thread guest_tid=%u host_tid=%d "
              "start=0x%llx state=%c cpu_ticks_delta=%llu age=%llds\n",
              t.guest_tid, t.host_tid, (unsigned long long)t.start,
              state, (unsigned long long)delta, (long long)age);
        }
        std::fflush(stderr);
        }  // full_dump
        unsigned long disp = recomp_last_dispatch_no
            ? recomp_last_dispatch_no() : 0;
        auto now = std::chrono::steady_clock::now();
        if (disp != last_disp) { last_disp = disp; last_progress = now; }
        uint64_t prog = dx11_present_count() + g_read_ops.load() +
                        g_write_ops.load();
        if (prog != last_prog) { last_prog = prog; last_prog_at = now; }
        long frozen = (long)std::chrono::duration_cast<std::chrono::seconds>(
            now - last_prog_at).count();
        // Freeze 2027-01-01 (lib 86b6f01 presents=4740, prev
        // 320bcf3 presents=4800): presents stop, dispatch climbs
        // ~2.6M/s, reads frozen, no crash -- guest spin, root
        // thread/function unknown. Log it at 10s, not 180s kill.
        if (disp > 0 && frozen >= 10)  // logo/pre-present spin-o: presents=0 holeo
          std::fprintf(stderr,
              "checkpoint present_stall frozen_secs=%ld presents=%llu shader=%llu draw=%llu "
              "dispatch=%lu last=0x%llx last_import=%s last_com=%s reads=%llu rss_kb=%ld\n",
              frozen, (unsigned long long)dx11_present_count(),
              (unsigned long long)dx11_shader_count(),
              (unsigned long long)dx11_draw_count(), disp,
              (unsigned long long)(recomp_last_dispatch ? recomp_last_dispatch() : 0),
              recomp_last_import ? recomp_last_import() : "-", dx11_last_com_name(),
              (unsigned long long)g_read_ops.load(), rss_kb);
        bool pre_present_stall = stall_sec > 0 && disp > 0 &&
            dx11_present_count() == 0 &&
            std::chrono::duration_cast<std::chrono::seconds>(
                now - last_progress).count() >= stall_sec;
        bool post_present_stall = stall_sec2 > 0 && disp > 0 &&
            dx11_present_count() > 0 && frozen >= stall_sec2;
        if (pre_present_stall || post_present_stall) {
          std::fprintf(stderr,
              "checkpoint stall_summary watchdog=1 frozen_secs=%ld "
              "dispatch=%lu presents=%llu reads=%llu "
              "(DMC5RT_STALL_SEC/SEC2=0 disables)\n",
              post_present_stall ? frozen : stall_sec, disp,
              (unsigned long long)dx11_present_count(),
              (unsigned long long)g_read_ops.load());
          std::fflush(stderr);
          std::raise(SIGTERM);
          _exit(124);
        }
      }
    }).detach();
  });
}
}  // namespace dmc5rt
