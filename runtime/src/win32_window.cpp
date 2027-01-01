#include "dmc5rt/input.h"
#include "dmc5rt/window.h"
#include "dmc5rt/log.h"
#include "dmc5rt/win32_shim.h"
#include "dmc5rt/dx11_vulkan.h"
#include <algorithm>
#include <cstdio>
#include <atomic>
#include <condition_variable>
#include <cctype>
#include <cstddef>
#include <cstdint>
#include <iterator>
#include <map>
#include <memory>
#include <deque>
#include <thread>
#include <chrono>
#include <mutex>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

namespace dmc5rt {
namespace {
uint64_t guest_ret_addr(GuestCtx& c) { uint64_t v=0; guest_read(c,c.gpr[RSP],v); return v; }
constexpr uint64_t kFirstWindowHandle = 0x70000000ull;
constexpr uint64_t kFirstClassAtom = 1;
constexpr int32_t kGwlStyle = -16;
constexpr int32_t kGwlExStyle = -20;
constexpr int32_t kGwlpWndProc = -4;
constexpr int32_t kGwlpUserData = -21;
constexpr int32_t kGwlpId = -12;
constexpr int32_t kGwlpInstance = -6;

struct WindowClass {
  uint16_t atom = 0;
  uint64_t wndproc = 0;  // guest VA; converted to RVA at dispatch
  uint64_t instance = 0;
};
struct VirtualWindow {
  uint64_t handle = 0;
  std::string class_name;
  std::string title;
  uint64_t wndproc = 0;
  uint64_t instance = 0;
  uint64_t parent = 0;
  uint64_t menu = 0;
  uint64_t user_data = 0;
  uint64_t id = 0;
  uint32_t style = 0;
  uint32_t ex_style = 0;
  int32_t x = 0, y = 0, width = 0, height = 0;
  bool visible = false;
  uint32_t owner_tid = 0;
  bool paint_dirty = false;
  uint64_t paint_gen = 0;  // bumps on every (re)invalidate
  std::unordered_map<std::string, uint64_t> props;
};
struct VirtualMessage {
  uint64_t hwnd = 0;
  uint32_t message = 0;
  uint64_t wparam = 0;
  uint64_t lparam = 0;
  uint32_t time = 0;
  int32_t x = 0, y = 0;
};

std::mutex g_mutex;
std::condition_variable g_message_cv;
std::unordered_map<std::string, WindowClass> g_classes;
std::unordered_map<uint64_t, VirtualWindow> g_windows;
// Per-thread queues (Win32 semantics): PostMessage routes to the window
// owner's queue, PostThreadMessage to that thread, PostQuitMessage to the
// caller. One global queue let any pumper steal another thread's messages
// and hid which thread main was actually waiting on.
std::unordered_map<uint32_t, std::deque<VirtualMessage>> g_queues;
struct TimerInfo { uint64_t hwnd=0,id=0,proc=0; uint32_t elapse=0,owner_tid=0; uint64_t gen=0; };
std::map<std::pair<uint64_t,uint64_t>, TimerInfo> g_timers;  // (hwnd,id)
// Cross-thread SendMessage: marshaled to the owner queue and the
// sender blocks until the owner pumps (real Win32). Inline-on-caller
// execution inverted the deadlock: WndProc ran on the worker and
// blocked on a producer only main could run, while main parked in
// GetMessage for a message that never entered any queue (msgq=0).
struct SentMessage { VirtualMessage m; uint64_t result = 0; bool done = false; bool failed = false; };
std::unordered_map<uint32_t, std::deque<std::shared_ptr<SentMessage>>> g_sent;
uint64_t g_timer_gen = 0, g_next_timer_id = 0x10000;
std::atomic<uint64_t> g_pump_post{0}, g_pump_get{0}, g_pump_dispatch{0},
    g_pump_paint{0}, g_pump_timer{0}, g_pump_post_fail{0}, g_pump_drop{0};
uint64_t queue_depth_locked() {
  uint64_t n=0; for (auto& kv: g_queues) n += kv.second.size(); return n;
}
std::atomic<uint64_t> g_next_window{kFirstWindowHandle};
std::atomic<uint16_t> g_next_atom{kFirstClassAtom};
// Phase F batch 2 USER32 state: cursor, keys, focus/capture, hooks.
int32_t g_cursor_x = 0, g_cursor_y = 0;
int32_t g_cursor_show = 0;
uint64_t g_capture = 0, g_active = 0, g_foreground = 0, g_last_active = 0;
bool g_clip = false; int32_t g_clip_rect[4] = {0,0,0,0};
uint8_t g_key_down[256] = {}; uint8_t g_key_toggled[256] = {};
struct Hook { uint64_t proc = 0; int32_t id = 0; uint32_t thread = 0; };
std::unordered_map<uint64_t, Hook> g_hooks;
uint64_t g_next_hook = 0x71000000ull;
constexpr uint64_t kDesktop = 0x7000ffffull;
// One virtual display, consistent everywhere the guest can ask:
// Win32 EnumDisplaySettings/workarea/monitor, DXGI output desc and
// mode list, and the swapchain are all 1920x1080@120. The physical
// panel is larger; scaling to it is the Android shell's job, and
// reporting panel size here while DXGI said 1920x1080 left the
// engine matching its config against two different displays
// (silent-shutdown candidate, device 2026-12-27 shader=0).
constexpr int32_t kDisplayW = 1280, kDisplayH = 720, kDisplayHz = 120;  // user 2026-12-28: 1920 too heavy, run 720p
constexpr uint64_t kMonitor = 0x72000000ull;
struct NonClient { int32_t frame, caption, menu; };
NonClient nonclient_for(uint32_t style, bool has_menu) {
  NonClient n;
  n.frame = (style & 0x00040000u) ? 8 : ((style & 0x00800000u) ? 1 : 0);
  n.caption = (style & 0x00c00000u) == 0x00c00000u ? 32 : 0;
  n.menu = has_menu && !(style & 0x40000000u) ? 20 : 0;  // not WS_CHILD id
  return n;
}
void client_size(const VirtualWindow& w, int32_t& cw, int32_t& ch) {
  NonClient n = nonclient_for(w.style, w.menu != 0);
  cw = w.width - 2 * n.frame;
  ch = w.height - 2 * n.frame - n.caption - n.menu;
  if (cw < 0) cw = 0;
  if (ch < 0) ch = 0;
}

std::string utf8_ascii(GuestCtx& c, uint64_t address) {
  std::string out;
  for (size_t i = 0; i < 512; ++i) {
    uint16_t ch = 0;
    if (!guest_read(c, address + i * 2, ch) || ch == 0) break;
    out.push_back(ch <= 0x7f ? static_cast<char>(ch) : '?');
  }
  return out;
}
std::string fold(std::string value) {
  std::transform(value.begin(), value.end(), value.begin(),
                 [](unsigned char ch) { return static_cast<char>(std::tolower(ch)); });
  return value;
}
bool stack_arg(GuestCtx& c, uint64_t offset, uint64_t& value) {
  return guest_read(c, c.gpr[RSP] + offset, value);
}
bool write_rect(GuestCtx& c, uint64_t address, int32_t left, int32_t top,
                int32_t right, int32_t bottom) {
  return guest_write(c, address, left) &&
         guest_write(c, address + 4, top) &&
         guest_write(c, address + 8, right) &&
         guest_write(c, address + 12, bottom);
}
bool write_message(GuestCtx& c, uint64_t address, const VirtualMessage& m) {
  const uint32_t reserved = 0;
  return guest_write(c, address, m.hwnd) &&
         guest_write(c, address + 8, m.message) &&
         guest_write(c, address + 16, m.wparam) &&
         guest_write(c, address + 24, m.lparam) &&
         guest_write(c, address + 32, m.time) &&
         guest_write(c, address + 36, m.x) &&
         guest_write(c, address + 40, m.y) &&
         guest_write(c, address + 44, reserved);
}
bool read_message(GuestCtx& c, uint64_t address, VirtualMessage& m) {
  return guest_read(c, address, m.hwnd) &&
         guest_read(c, address + 8, m.message) &&
         guest_read(c, address + 16, m.wparam) &&
         guest_read(c, address + 24, m.lparam) &&
         guest_read(c, address + 32, m.time) &&
         guest_read(c, address + 36, m.x) &&
         guest_read(c, address + 40, m.y);
}
bool matches(const VirtualMessage& m, uint64_t hwnd, uint32_t min_msg,
             uint32_t max_msg) {
  if (hwnd == ~0ull) { if (m.hwnd != 0) return false; }  // thread msgs only
  else if (hwnd && m.hwnd != hwnd) return false;
  if (min_msg || max_msg) {
    if (m.message < min_msg || m.message > max_msg) return false;
  }
  return true;
}
bool take_message(uint32_t tid, VirtualMessage& out, uint64_t hwnd,
                  uint32_t min_msg, uint32_t max_msg, bool remove) {
  auto& q = g_queues[tid];
  auto it = std::find_if(q.begin(), q.end(),
      [&](const VirtualMessage& m) { return matches(m, hwnd, min_msg, max_msg); });
  if (it == q.end()) return false;
  out = *it;
  if (remove) { q.erase(it); diag_msgq(queue_depth_locked()); }
  return true;
}
bool queue_has(uint32_t tid, uint64_t hwnd, uint32_t min_msg, uint32_t max_msg) {
  auto it = g_queues.find(tid);
  if (it == g_queues.end()) return false;
  return std::any_of(it->second.begin(), it->second.end(),
      [&](const VirtualMessage& m){ return matches(m,hwnd,min_msg,max_msg); });
}
// Device 2026-12-27 (Steam pass, Wwise Term fault dispatch 12.13M):
// pump_summary post=5 get=0 dispatch=0 depth=5 -- five messages sat
// queued while the GetMessage thread parked 40s+. Either the queue
// owner tid differs from the pumper tid or the GetMessage min/max
// filter excludes them; the summary alone cannot separate those.
// Dump per-queue tid/depth/first messages at fault and log the
// first GetMessage/PeekMessage filters so one tail settles it.
void pump_queue_dump_locked(const char* why) {
  for (auto& kv : g_queues) {
    if (kv.second.empty()) continue;
    std::fprintf(stderr,
        "checkpoint pump_queue why=%s tid=%u depth=%zu msgs=",
        why, kv.first, kv.second.size());
    int shown = 0;
    for (auto& m : kv.second) {
      if (shown++ >= 8) break;
      std::fprintf(stderr, "%s0x%x@0x%llx", shown > 1 ? "," : "",
                   m.message, (unsigned long long)m.hwnd);
    }
    std::fprintf(stderr, "\n");
  }
  for (auto& kv : g_windows)
    std::fprintf(stderr,
        "checkpoint pump_window hwnd=0x%llx owner_tid=%u visible=%d "
        "paint_dirty=%d class=%s\n",
        (unsigned long long)kv.first, kv.second.owner_tid,
        kv.second.visible ? 1 : 0, kv.second.paint_dirty ? 1 : 0,
        kv.second.class_name.c_str());
}
// Win32 synthesizes WM_PAINT from a non-empty update region when the
// queue has no higher-priority message; it is not only the queued
// copy. If the queued paint was consumed/purged while the region is
// still dirty (no BeginPaint/ValidateRect yet), GetMessage must
// still return WM_PAINT instead of parking forever.
bool synth_paint_locked(uint32_t tid, uint64_t hwnd, uint32_t min_msg,
                        uint32_t max_msg, VirtualMessage& out) {
  VirtualMessage paint{0, 0x000f, 0, 0};
  if (!matches(paint, hwnd, min_msg, max_msg) && hwnd) {
    paint.hwnd = hwnd;
    if (!matches(paint, hwnd, min_msg, max_msg)) return false;
  }
  for (auto& kv : g_windows) {
    // Windows generates no WM_PAINT for a hidden window; the dirty
    // region carries over and the next show re-enqueues paint.
    if (kv.second.owner_tid != tid || !kv.second.visible ||
        !kv.second.paint_dirty) continue;
    if (hwnd && kv.first != hwnd) continue;
    paint.hwnd = kv.first;
    if (!matches(paint, hwnd, min_msg, max_msg)) continue;
    out = paint;
    return true;
  }
  return false;
}
// Paint-loop root (device 2026-12-27: pump get=1248 dispatch=1248,
// Wwise Term fault): synth paint regenerated WM_PAINT forever because
// nothing validated the update region -- DefWindowProc(WM_PAINT) was
// a no-op and the guest WndProc never called BeginPaint/ValidateRect
// (a DX game paints via Present, not GDI). Real DefWindowProc
// validates. One paint per invalidation: validate after dispatch
// unless the guest re-invalidated during the dispatch (gen changed).
void mark_paint_dirty_locked(VirtualWindow& w) {
  w.paint_dirty = true; w.paint_gen++;
}
void validate_paint_locked(uint64_t hwnd) {
  auto it = g_windows.find(hwnd);
  if (it == g_windows.end()) return;
  it->second.paint_dirty = false;
  auto& q = g_queues[it->second.owner_tid];
  q.erase(std::remove_if(q.begin(), q.end(), [&](const VirtualMessage& m) {
    return m.message == 0x000f && m.hwnd == hwnd; }), q.end());
}
extern "C" __attribute__((weak)) uint64_t recomp_call_guest_proc(
    uint64_t va, uint64_t rcx, uint64_t rdx, uint64_t r8, uint64_t r9);
uint64_t call_window_proc(GuestCtx& c, uint64_t proc, const VirtualMessage& m) {
  if (!proc) return 0;
  const uint64_t rva = proc >= c.image_base && c.image_base
      ? proc - c.image_base : proc;
  GuestFn fn = find_guest_fn(rva);
  if (!fn) {
    // Real WndProc is a lifted guest VA, never registered: bridge it.
    if (recomp_call_guest_proc && proc >= 0x140001000ull &&
        proc < 0x144600000ull)
      return recomp_call_guest_proc(proc, m.hwnd, m.message, m.wparam,
                                    static_cast<uint64_t>(m.lparam));
    DMC5RT_LOG("dmc5rt", "[user32] WndProc RVA is not registered");
    return 0;
  }
  uint64_t saved[16];
  std::copy(std::begin(c.gpr), std::end(c.gpr), saved);
  c.gpr[RCX] = m.hwnd;
  c.gpr[RDX] = m.message;
  c.gpr[8] = m.wparam;
  c.gpr[9] = static_cast<uint64_t>(m.lparam);
  fn(c);
  const uint64_t result = c.gpr[RAX];
  std::copy(std::begin(saved), std::end(saved), std::begin(c.gpr));
  c.gpr[RAX] = result;
  return result;
}
// WH_GETMESSAGE (3) hooks are a producer: the guest installs one and
// its callback can post/signal the next stage. Stored-but-never-called
// hooks (audit 2026-12-28) silently removed that producer. Called on
// every Get/Peek retrieval, HC_ACTION, wParam=PM_REMOVE/NOREMOVE.
void dispatch_getmessage_hooks(GuestCtx& c, uint64_t msg_ptr, bool remove) {
  std::vector<uint64_t> procs;
  { std::lock_guard<std::mutex> lock(g_mutex);
    for (auto& kv : g_hooks)
      if (kv.second.id == 3 &&
          (!kv.second.thread || kv.second.thread == guest_current_tid()))
        procs.push_back(kv.second.proc); }
  for (uint64_t proc : procs) {
    static std::atomic<int> logs{0};
    if (logs.fetch_add(1) < 16)
      std::fprintf(stderr,
          "checkpoint hook_dispatch id=3 proc=0x%llx tid=%u remove=%d\n",
          (unsigned long long)proc, guest_current_tid(), remove ? 1 : 0);
    call_window_proc(c, proc,
                     VirtualMessage{0, 0, remove ? 1ull : 0ull, msg_ptr});
  }
}
bool enqueue_to(uint32_t tid, const VirtualMessage& m_in) {
  VirtualMessage m = m_in;
  if (!m.time)  // MSG.time was always 0: guest frame pacing reads it
    m.time = (uint32_t)std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::steady_clock::now().time_since_epoch()).count();
  {
    std::lock_guard<std::mutex> lock(g_mutex);
    auto& q = g_queues[tid];
    // WM_PAINT/WM_TIMER coalesce in Win32: one pending copy per window/id.
    if (m.message == 0x000f || m.message == 0x0113) {
      for (auto& e : q)
        if (e.message == m.message && e.hwnd == m.hwnd &&
            (m.message == 0x000f || e.wparam == m.wparam)) return true;
    }
    // Bounded queue: a poster whose owner never pumps (dead/exited
    // owner tid, teardown) must not grow memory for the whole run
    // (200s wait + thread exits + host segfault, 2026-12-26).
    // Win32 post queues are bounded too (default 10000).
    if (q.size() >= 8192) { g_pump_drop.fetch_add(1); return false; }
    q.push_back(m);
    diag_msgq(queue_depth_locked());
  }
  g_pump_post.fetch_add(1);
  if (m.message == 0x000f) g_pump_paint.fetch_add(1);
  if (m.message == 0x0113) g_pump_timer.fetch_add(1);
  g_message_cv.notify_all();
  return true;
}
bool enqueue(const VirtualMessage& m) {
  uint32_t tid = guest_current_tid();
  if (m.hwnd) {
    std::lock_guard<std::mutex> lock(g_mutex);
    auto it = g_windows.find(m.hwnd);
    if (it != g_windows.end() && it->second.owner_tid) tid = it->second.owner_tid;
  }
  return enqueue_to(tid, m);
}
// Execute marshaled sent messages for this thread (owner side).
// Called from Get/Peek/MsgWait/WaitMessage before waiting: Win32
// dispatches sent messages inside the pump, ahead of posted ones.
void process_sent_messages(GuestCtx& c) {
  const uint32_t tid = guest_current_tid();
  for (;;) {
    std::shared_ptr<SentMessage> sm;
    uint64_t proc = 0;
    { std::lock_guard<std::mutex> lock(g_mutex);
      auto it = g_sent.find(tid);
      if (it == g_sent.end() || it->second.empty()) return;
      sm = it->second.front(); it->second.pop_front();
      auto w = g_windows.find(sm->m.hwnd);
      if (w != g_windows.end()) proc = w->second.wndproc; }
    uint64_t r = call_window_proc(c, proc, sm->m);
    { std::lock_guard<std::mutex> lock(g_mutex);
      sm->result = r; sm->done = true; }
    g_message_cv.notify_all();
  }
}
bool sent_pending_locked(uint32_t tid) {
  auto it = g_sent.find(tid);
  return it != g_sent.end() && !it->second.empty();
}
// Foreground/activation: GetForegroundWindow returned 0 forever
// (only SetForegroundWindow set it) and no WM_ACTIVATEAPP /
// WM_ACTIVATE / WM_SETFOCUS was ever sent -- an engine checking
// foreground/focus before shader load sees a background window.
void activate_window(uint64_t hwnd) {
  { std::lock_guard<std::mutex> lock(g_mutex);
    if (!g_windows.count(hwnd)) return;
    g_active = g_foreground = g_last_active = hwnd; }
  enqueue(VirtualMessage{hwnd, 0x0018 /*WM_SHOWWINDOW*/, 1, 0});
  enqueue(VirtualMessage{hwnd, 0x001c /*WM_ACTIVATEAPP*/, 1, 0});
  enqueue(VirtualMessage{hwnd, 0x0006 /*WM_ACTIVATE*/, 1 /*WA_ACTIVE*/, 0});
  enqueue(VirtualMessage{hwnd, 0x0007 /*WM_SETFOCUS*/, 0, 0});
  start_pad_key_bridge(hwnd);
  uint32_t owner = 0;
  { std::lock_guard<std::mutex> lock(g_mutex);
    auto it = g_windows.find(hwnd);
    if (it != g_windows.end()) owner = it->second.owner_tid; }
  std::fprintf(stderr,
               "checkpoint window activate hwnd=0x%llx owner_tid=%u "
               "caller_tid=%u\n",
               (unsigned long long)hwnd, owner, guest_current_tid());
}
void pump_summary_log(const char* why) {
  // try_lock: this also runs from the harness fault dump; if the
  // faulting thread died holding g_mutex, blocking here would eat
  // the whole dump (harness_rc=139 with no fault_summary).
  long long depth = -1;
  bool locked = g_mutex.try_lock();
  if (locked) depth = (long long)queue_depth_locked();
  std::fprintf(stderr,
    "checkpoint pump_summary why=%s post=%llu get=%llu dispatch=%llu "
    "paint=%llu timer=%llu post_fail=%llu drop=%llu depth=%lld\n", why,
    (unsigned long long)g_pump_post.load(),
    (unsigned long long)g_pump_get.load(),
    (unsigned long long)g_pump_dispatch.load(),
    (unsigned long long)g_pump_paint.load(),
    (unsigned long long)g_pump_timer.load(),
    (unsigned long long)g_pump_post_fail.load(),
    (unsigned long long)g_pump_drop.load(), depth);
  if (locked) { pump_queue_dump_locked(why); g_mutex.unlock(); }
  std::fflush(stderr);
}
std::atomic<int> g_pump_log{0};
bool pump_log_on() { return g_pump_log.fetch_add(1) < 64; }

void s_register_class(GuestCtx& c) {
  uint32_t cb_size = 0;
  uint64_t proc = 0, instance = 0, name_ptr = 0;
  if (!guest_read(c, c.gpr[RCX], cb_size) || cb_size < 80 ||
      !guest_read(c, c.gpr[RCX] + 8, proc) ||
      !guest_read(c, c.gpr[RCX] + 24, instance) ||
      !guest_read(c, c.gpr[RCX] + 64, name_ptr) || !name_ptr) {
    c.gpr[RAX] = 0;
    return;
  }
  const std::string name = fold(utf8_ascii(c, name_ptr));
  if (name.empty()) { c.gpr[RAX] = 0; return; }
  std::lock_guard<std::mutex> lock(g_mutex);
  if (g_classes.count(name)) { c.gpr[RAX] = 0; return; }
  uint16_t atom = g_next_atom.fetch_add(1);
  if (!atom) atom = g_next_atom.fetch_add(1);
  g_classes.emplace(name, WindowClass{atom, proc, instance});
  c.gpr[RAX] = atom;
}
void s_unregister_class(GuestCtx& c) {
  const std::string name = fold(utf8_ascii(c, c.gpr[RCX]));
  uint64_t instance = c.gpr[RDX];
  std::lock_guard<std::mutex> lock(g_mutex);
  auto it = g_classes.find(name);
  c.gpr[RAX] = it != g_classes.end() && it->second.instance == instance
      ? (g_classes.erase(it), 1) : 0;
}
void s_create_window(GuestCtx& c) {
  uint64_t x = 0, y = 0, width = 0, height = 0, parent = 0, menu = 0, instance = 0;
  uint64_t create_params = 0;
  if (!stack_arg(c, 0x28, x) || !stack_arg(c, 0x30, y) ||
      !stack_arg(c, 0x38, width) || !stack_arg(c, 0x40, height) ||
      !stack_arg(c, 0x48, parent) || !stack_arg(c, 0x50, menu) ||
      !stack_arg(c, 0x58, instance) || !stack_arg(c, 0x60, create_params)) {
    c.gpr[RAX] = 0;
    return;
  }
  const std::string class_name = fold(utf8_ascii(c, c.gpr[RDX]));
  const std::string title = utf8_ascii(c, c.gpr[8]);
  std::unique_lock<std::mutex> lock(g_mutex);
  auto cls = g_classes.find(class_name);
  if (cls == g_classes.end()) { c.gpr[RAX] = 0; return; }
  const uint64_t handle = g_next_window.fetch_add(0x10);
  VirtualWindow w;
  w.handle = handle;
  w.class_name = class_name;
  w.title = title;
  w.wndproc = cls->second.wndproc;
  w.instance = instance ? instance : cls->second.instance;
  w.parent = parent;
  w.menu = menu;
  w.style = static_cast<uint32_t>(c.gpr[9]);
  w.ex_style = static_cast<uint32_t>(c.gpr[RCX]);
  w.x = static_cast<int32_t>(x);
  w.y = static_cast<int32_t>(y);
  w.width = static_cast<int32_t>(width);
  w.height = static_cast<int32_t>(height);
  w.id = menu;
  w.owner_tid = guest_current_tid();
  const uint64_t proc = w.wndproc;
  const int32_t win_w = w.width, win_h = w.height;
  const int32_t win_x = w.x, win_y = w.y;
  const uint32_t win_style = w.style, win_ex = w.ex_style;
  const uint64_t win_name = c.gpr[8], win_class = c.gpr[RDX];
  int32_t client_w = 0, client_h = 0;
  client_size(w, client_w, client_h);
  g_windows.emplace(handle, std::move(w));
  lock.unlock();
  // Win32 sends WM_CREATE synchronously; -1 from WndProc aborts creation.
  // CREATESTRUCTW (112 bytes) in guest scratch below rsp.
  uint64_t cs = c.gpr[RSP] >= 0x200 ? c.gpr[RSP] - 0x200 : 0;
  if (cs) {
    // CREATESTRUCTW x64: lpCreateParams@0 hInstance@8 hMenu@16
    // hwndParent@24 cy@32 cx@36 y@40 x@44 style@48 lpszName@56
    // lpszClass@64 dwExStyle@72. The old layout put height/width
    // in y/x and dropped lpCreateParams: a WndProc reading its
    // `this` from lpCreateParams got NULL.
    for (int i = 0; i < 112; i += 8) guest_write(c, cs + i, (uint64_t)0);
    guest_write(c, cs + 0, create_params);
    guest_write(c, cs + 8, instance);
    guest_write(c, cs + 16, menu);
    guest_write(c, cs + 24, parent);
    guest_write(c, cs + 32, (uint32_t)win_h);
    guest_write(c, cs + 36, (uint32_t)win_w);
    guest_write(c, cs + 40, (uint32_t)win_y);
    guest_write(c, cs + 44, (uint32_t)win_x);
    guest_write(c, cs + 48, (uint64_t)win_style);
    guest_write(c, cs + 56, win_name);
    guest_write(c, cs + 64, win_class);
    guest_write(c, cs + 72, (uint64_t)win_ex);
  }
  // WM_NCCREATE first, then WM_CREATE (-1 aborts). NCCREATE
  // 0-return does not abort here: a WndProc that never calls
  // DefWindowProc returns 0 for unhandled messages, and aborting
  // creation on that broke every such window (host test).
  call_window_proc(c, proc,
                   VirtualMessage{handle, 0x0081 /*WM_NCCREATE*/, 0, cs});
  uint64_t created = call_window_proc(
      c, proc, VirtualMessage{handle, 0x0001 /*WM_CREATE*/, 0,
                              cs});
  if (created == (uint64_t)-1) {
    std::lock_guard<std::mutex> g(g_mutex);
    g_windows.erase(handle);
    c.gpr[RAX] = 0;
    return;
  }
  // WM_SIZE lparam is the CLIENT size: a 1922x1114 captioned window
  // has a 1920x1080 client, matching the swapchain. Sending the
  // outer size told the engine its render area was 1922x1114.
  call_window_proc(c, proc,
                   VirtualMessage{handle, 0x0005 /*WM_SIZE*/, 0,
                                  (((uint64_t)(uint16_t)client_h << 16) |
                                            (uint16_t)client_w)});
  std::fprintf(stderr,
               "checkpoint window create hwnd=0x%llx class=%s %dx%d "
               "client=%dx%d style=0x%x owner_tid=%u\n",
               (unsigned long long)handle, class_name.c_str(), win_w, win_h,
               client_w, client_h, win_style, guest_current_tid());
  if (win_style & 0x10000000u) {  // WS_VISIBLE
    // A newly created visible window has its whole client area in
    // the update region: WM_PAINT must be generated (synth paint
    // and UpdateWindow both gate on paint_dirty). This was the
    // only show path that never marked dirty or enqueued paint
    // (ShowWindow/SetWindowPos-show/InvalidateRect all do), so a
    // WS_VISIBLE create + UpdateWindow produced no paint at all
    // and GetMessage parked with paint_dirty=0 (waiter26 stall
    // audit 2026-12-28). Dispatch auto-validates, and an
    // UpdateWindow first purges the queued copy: one paint total.
    { std::lock_guard<std::mutex> lock(g_mutex);
      auto it = g_windows.find(handle);
      if (it != g_windows.end()) {
        it->second.visible = true;
        mark_paint_dirty_locked(it->second);
      } }
    activate_window(handle);
    enqueue(VirtualMessage{handle, 0x000f /*WM_PAINT*/, 0, 0});
  }
  c.gpr[RAX] = handle;
}
void s_destroy_window(GuestCtx& c) {
  const uint64_t handle = c.gpr[RCX];
  uint64_t proc = 0; std::string cls, title; uint32_t owner = 0;
  size_t remaining = 0; bool known = false;
  {
    std::lock_guard<std::mutex> lock(g_mutex);
    auto it = g_windows.find(handle);
    if (it != g_windows.end()) {
      known = true; proc = it->second.wndproc;
      cls = it->second.class_name; title = it->second.title;
      owner = it->second.owner_tid;
    }
    remaining = g_windows.size() - (known ? 1 : 0);
  }
  // Named destroy (device 2026-12-27: destroy_window milestone then
  // bare sig6): class/title/owner/remaining settle main-window
  // shutdown vs temp-window teardown in one tail.
  std::fprintf(stderr,
      "checkpoint destroy_window hwnd=0x%llx known=%d class=%s "
      "title=%s owner_tid=%u windows_remaining=%zu\n",
      (unsigned long long)handle, known ? 1 : 0, cls.c_str(),
      title.c_str(), owner, remaining);
  // Caller chain: guest return addresses on the stack name who
  // ordered shutdown (objdump range for next batch, no guessing).
  {
    int shown = 0;
    for (uint64_t off = 0; off < 0x400 && shown < 12; off += 8) {
      uint64_t v = 0;
      if (!guest_read(c, c.gpr[RSP] + off, v)) break;
      if (v >= 0x140001000ull && v < 0x145200000ull) {
        std::fprintf(stderr,
          "checkpoint destroy_caller off=0x%llx ret=0x%llx\n",
          (unsigned long long)off, (unsigned long long)v);
        shown++;
      }
    }
    std::fflush(stderr);
  }
  // Gate dump FIRST: milestone_summary lines after it pushed the
  // histogram/open dump out of the terminal tail the owner sends.
  gate_dump("destroy_window");  // shader=0 gate: histogram+opens+last COM
  milestone_note("destroy_window");
  { char d[96]; std::snprintf(d, sizeof d, "hwnd=0x%llx class=%s remaining=%zu",
      (unsigned long long)handle, cls.c_str(), remaining);
    shutdown_trace("DestroyWindow", d, 0); }
  if (!known) { c.gpr[RAX] = 0; set_last_error(1400); return; }
  uint64_t r_destroy = call_window_proc(c, proc, VirtualMessage{handle, WM_DESTROY});
  uint64_t r_nc = call_window_proc(c, proc, VirtualMessage{handle, WM_NCDESTROY});
  std::fprintf(stderr,
      "checkpoint destroy_window done hwnd=0x%llx wm_destroy_ret=0x%llx "
      "wm_ncdestroy_ret=0x%llx\n",
      (unsigned long long)handle, (unsigned long long)r_destroy,
      (unsigned long long)r_nc);
  {
    std::lock_guard<std::mutex> lock(g_mutex);
    g_windows.erase(handle);
    for (auto it = g_timers.begin(); it != g_timers.end();)
      it = it->second.hwnd == handle ? g_timers.erase(it) : std::next(it);
    for (auto& kv : g_queues) {
      auto& q = kv.second;
      q.erase(std::remove_if(q.begin(), q.end(),
          [&](const VirtualMessage& m) { return m.hwnd == handle; }),
          q.end());
    }
  }
  c.gpr[RAX] = 1;
}
void s_show_window(GuestCtx& c) {
  bool show = false, activate = false;
  const int32_t command = static_cast<int32_t>(c.gpr[RDX]);
  {
    std::lock_guard<std::mutex> lock(g_mutex);
    auto it = g_windows.find(c.gpr[RCX]);
    if (it == g_windows.end()) { c.gpr[RAX] = 0; return; }
    const bool was_visible = it->second.visible;
    it->second.visible = command != 0;  // SW_HIDE=0
    show = it->second.visible;
    // SW_SHOWNOACTIVATE=4 / SW_SHOWNA=8 show without activation;
    // every other show command activates (foreground + focus).
    activate = show && command != 4 && command != 8;
    if (show) mark_paint_dirty_locked(it->second);
    c.gpr[RAX] = was_visible ? 1 : 0;
  }
  std::fprintf(stderr,
      "checkpoint window ShowWindow hwnd=0x%llx cmd=%d show=%d "
      "activate=%d caller_tid=%u\n",
      (unsigned long long)c.gpr[RCX], command, show ? 1 : 0,
      activate ? 1 : 0, guest_current_tid());
  if (!show) {
    enqueue(VirtualMessage{c.gpr[RCX], 0x0018 /*WM_SHOWWINDOW*/, 0, 0});
  } else if (activate) {
    activate_window(c.gpr[RCX]);
    enqueue(VirtualMessage{c.gpr[RCX], 0x000f /*WM_PAINT*/, 0, 0});
  } else {
    enqueue(VirtualMessage{c.gpr[RCX], 0x0018 /*WM_SHOWWINDOW*/, 1, 0});
    enqueue(VirtualMessage{c.gpr[RCX], 0x000f /*WM_PAINT*/, 0, 0});
  }
}
void s_update_window(GuestCtx& c) {
  // Real UpdateWindow sends WM_PAINT directly (not queued) when the
  // update region is non-empty; queueing it fed the synth-paint loop.
  uint64_t proc = 0, gen = 0; bool known = false, dirty = false;
  { std::lock_guard<std::mutex> lock(g_mutex);
    auto it = g_windows.find(c.gpr[RCX]);
    if (it != g_windows.end()) {
      known = true; dirty = it->second.paint_dirty;
      gen = it->second.paint_gen; proc = it->second.wndproc;
    } }
  if (known && dirty) {
    call_window_proc(c, proc, VirtualMessage{c.gpr[RCX], 0x000f, 0, 0});
    std::lock_guard<std::mutex> lock(g_mutex);
    auto it = g_windows.find(c.gpr[RCX]);
    if (it != g_windows.end() && it->second.paint_dirty &&
        it->second.paint_gen == gen)
      validate_paint_locked(c.gpr[RCX]);
  }
  c.gpr[RAX] = known ? 1 : 0;
}
void s_is_window(GuestCtx& c) {
  std::lock_guard<std::mutex> lock(g_mutex);
  c.gpr[RAX] = g_windows.count(c.gpr[RCX]) ? 1 : 0;
}
void s_is_visible(GuestCtx& c) {
  std::lock_guard<std::mutex> lock(g_mutex);
  auto it = g_windows.find(c.gpr[RCX]);
  c.gpr[RAX] = it != g_windows.end() && it->second.visible ? 1 : 0;
}
void s_post_message(GuestCtx& c) {
  const uint64_t hwnd = c.gpr[RCX];
  VirtualMessage m{hwnd, static_cast<uint32_t>(c.gpr[RDX]), c.gpr[8], c.gpr[9]};
  if (hwnd == 0xffff) {  // HWND_BROADCAST: every top-level window owner
    std::vector<std::pair<uint32_t,uint64_t>> targets;
    { std::lock_guard<std::mutex> lock(g_mutex);
      for (auto& kv : g_windows)
        if (!kv.second.parent) targets.emplace_back(kv.second.owner_tid, kv.first); }
    for (auto& t : targets) { VirtualMessage b=m; b.hwnd=t.second; enqueue_to(t.first,b); }
    c.gpr[RAX] = 1; return;
  }
  if (hwnd) {
    bool known;
    { std::lock_guard<std::mutex> lock(g_mutex);
      known = g_windows.count(hwnd) != 0; }
    if (!known) {
      g_pump_post_fail.fetch_add(1); set_last_error(1400);
      // Never fprintf under g_mutex: a fault in a logging thread
      // then wedges every pumper and the fault dump behind it.
      std::fprintf(stderr, "checkpoint pump post_fail hwnd=0x%llx msg=0x%x\n",
                   (unsigned long long)hwnd, m.message);
      c.gpr[RAX] = 0; return;
    }
  }
  if (!enqueue(m)) { set_last_error(1816); c.gpr[RAX] = 0; return; }
  c.gpr[RAX] = 1;
}
void s_post_thread_message(GuestCtx& c) {
  uint32_t tid = (uint32_t)c.gpr[RCX];
  if (!tid || !guest_tid_known(tid)) {
    std::fprintf(stderr,
        "checkpoint pump post_thread_fail tid=%u msg=0x%x caller=%u\n",
        tid, (uint32_t)c.gpr[RDX], guest_current_tid());
    set_last_error(1444); c.gpr[RAX] = 0; return; }
  if (!enqueue_to(tid, VirtualMessage{0, static_cast<uint32_t>(c.gpr[RDX]), c.gpr[8], c.gpr[9]})) {
    set_last_error(1816); c.gpr[RAX] = 0; return; }
  c.gpr[RAX] = 1;
}
void s_peek_message(GuestCtx& c) {
  process_sent_messages(c);
  uint64_t flags = 0;
  if (!stack_arg(c, 0x28, flags)) { c.gpr[RAX] = 0; return; }
  const uint64_t min_value = c.gpr[8];
  const uint64_t max_value = c.gpr[9];
  VirtualMessage message;
  {
    static std::atomic<int> peek_logs{0};
    if (peek_logs.fetch_add(1) < 16)
      std::fprintf(stderr,
          "checkpoint pump PeekMessageW tid=%u hwnd=0x%llx min=0x%llx "
          "max=0x%llx flags=0x%llx\n",
          guest_current_tid(), (unsigned long long)c.gpr[RDX],
          (unsigned long long)min_value, (unsigned long long)max_value,
          (unsigned long long)flags);
    std::lock_guard<std::mutex> lock(g_mutex);
    if (!take_message(guest_current_tid(), message, c.gpr[RDX], static_cast<uint32_t>(min_value),
                      static_cast<uint32_t>(max_value), (flags & PM_REMOVE) != 0)) {
      if (!synth_paint_locked(guest_current_tid(), c.gpr[RDX],
                              static_cast<uint32_t>(min_value),
                              static_cast<uint32_t>(max_value), message)) {
        c.gpr[RAX] = 0;
        return;
      }
      // PM_REMOVE on a synthesized paint consumes the update
      // region; returning it forever spun peek-loop guests.
      if (flags & PM_REMOVE) validate_paint_locked(message.hwnd);
    }
  }  // guest_write probes/maps + may log: never under g_mutex
  c.gpr[RAX] = write_message(c, c.gpr[RCX], message) ? 1 : 0;
  if (c.gpr[RAX]) { dispatch_getmessage_hooks(c, c.gpr[RCX], (flags & PM_REMOVE) != 0);
                    c.gpr[RAX] = 1; }  // hook result must not clobber BOOL
}
void s_get_message(GuestCtx& c) {
  const uint64_t min_value = c.gpr[8];
  const uint64_t max_value = c.gpr[9];
  VirtualMessage message;
  uint64_t tok = diag_wait_begin("GetMessageW", c.gpr[RDX], 0xffffffffu, guest_ret_addr(c));
  {
    const uint32_t tid = guest_current_tid();
    static std::atomic<int> get_logs{0};
    if (get_logs.fetch_add(1) < 16) {
      std::lock_guard<std::mutex> lock(g_mutex);
      std::fprintf(stderr,
          "checkpoint pump GetMessageW begin tid=%u hwnd=0x%llx "
          "min=0x%llx max=0x%llx\n",
          tid, (unsigned long long)c.gpr[RDX],
          (unsigned long long)min_value, (unsigned long long)max_value);
      pump_queue_dump_locked("getmessage_begin");
      std::fflush(stderr);
    }
    for (;;) {
      { std::unique_lock<std::mutex> lock(g_mutex);
        g_message_cv.wait(lock, [&] {
          VirtualMessage synth;
          return sent_pending_locked(tid) ||
                 queue_has(tid, c.gpr[RDX], static_cast<uint32_t>(min_value),
                           static_cast<uint32_t>(max_value)) ||
                 synth_paint_locked(tid, c.gpr[RDX],
                                    static_cast<uint32_t>(min_value),
                                    static_cast<uint32_t>(max_value), synth);
        }); }
      process_sent_messages(c);  // sent msgs dispatch inside pump
      std::lock_guard<std::mutex> lock(g_mutex);
      if (queue_has(tid, c.gpr[RDX], static_cast<uint32_t>(min_value),
                    static_cast<uint32_t>(max_value))) break;
      VirtualMessage synth;
      if (synth_paint_locked(tid, c.gpr[RDX],
                             static_cast<uint32_t>(min_value),
                             static_cast<uint32_t>(max_value), synth)) break;
    }
    std::lock_guard<std::mutex> lock(g_mutex);
    if (!take_message(tid, message, c.gpr[RDX], static_cast<uint32_t>(min_value),
                      static_cast<uint32_t>(max_value), true))
      synth_paint_locked(tid, c.gpr[RDX], static_cast<uint32_t>(min_value),
                         static_cast<uint32_t>(max_value), message);
  }
  diag_wait_end(tok, "message");
  if ((g_pump_get.fetch_add(1) & 1023) == 1023) pump_summary_log("get1024");
  if (pump_log_on())
    std::fprintf(stderr,
                 "checkpoint pump GetMessageW tid=%u hwnd=0x%llx msg=0x%x\n",
                 guest_current_tid(),
                 (unsigned long long)message.hwnd, message.message);
  if (!write_message(c, c.gpr[RCX], message)) {
    c.gpr[RAX] = static_cast<uint64_t>(-1);
  } else {
    c.gpr[RAX] = message.message == WM_QUIT ? 0 : 1;
    { uint64_t keep = c.gpr[RAX];
      dispatch_getmessage_hooks(c, c.gpr[RCX], true);
      c.gpr[RAX] = keep; }
  }
}
void s_post_quit_message(GuestCtx& c) { milestone_note("quit_post"); shutdown_trace("PostQuitMessage","",(int64_t)c.gpr[RCX]);
  enqueue_to(guest_current_tid(), VirtualMessage{0, WM_QUIT, c.gpr[RCX], 0});
  c.gpr[RAX] = 0;
}
void s_translate_message(GuestCtx& c) {
  // WM_KEYDOWN -> WM_CHAR for printable VKs (was: always 1, no char
  // ever produced; a text/console wait gated on WM_CHAR parked).
  VirtualMessage m;
  c.gpr[RAX] = 1;
  if (!read_message(c, c.gpr[RCX], m)) { c.gpr[RAX] = 0; return; }
  if (m.message == WM_KEYDOWN) {
    uint64_t vk = m.wparam;
    bool printable = (vk >= 'A' && vk <= 'Z') || (vk >= '0' && vk <= '9') ||
                     vk == 0x20 || vk == 0x0d || vk == 0x08 || vk == 0x09;
    if (printable) {
      bool shift = false;
      { std::lock_guard<std::mutex> lock(g_mutex);
        shift = g_key_down[0x10] != 0; }
      uint64_t ch = vk;
      if (vk >= 'A' && vk <= 'Z' && !shift) ch = vk + 32;
      enqueue(VirtualMessage{m.hwnd, 0x0102 /*WM_CHAR*/, ch, m.lparam});
    }
  }
}
void s_dispatch_message(GuestCtx& c) {
  VirtualMessage message;
  if (!read_message(c, c.gpr[RCX], message)) { c.gpr[RAX] = 0; return; }
  uint64_t proc = 0;
  {
    std::lock_guard<std::mutex> lock(g_mutex);
    auto it = g_windows.find(message.hwnd);
    if (it != g_windows.end()) proc = it->second.wndproc;
  }
  if (pump_log_on())
    std::fprintf(stderr,
                 "checkpoint pump DispatchMessageW hwnd=0x%llx msg=0x%x proc=0x%llx\n",
                 (unsigned long long)message.hwnd, message.message,
                 (unsigned long long)proc);
  g_pump_dispatch.fetch_add(1);
  uint64_t paint_gen = 0;
  if (message.message == 0x000f) {
    std::lock_guard<std::mutex> lock(g_mutex);
    auto it = g_windows.find(message.hwnd);
    if (it != g_windows.end()) paint_gen = it->second.paint_gen;
  }
  if (message.message == 0x0113 && message.lparam) {
    // WM_TIMER with a TIMERPROC in lparam: DispatchMessage calls
    // the proc (hwnd,msg,id,time), not the WndProc.
    VirtualMessage tm = message; tm.lparam = 0;
    c.gpr[RAX] = call_window_proc(c, message.lparam, tm);
  } else {
    c.gpr[RAX] = call_window_proc(c, proc, message);
  }
  if (message.message == 0x000f) {
    std::lock_guard<std::mutex> lock(g_mutex);
    auto it = g_windows.find(message.hwnd);
    if (it != g_windows.end() && it->second.paint_dirty &&
        it->second.paint_gen == paint_gen) {
      validate_paint_locked(message.hwnd);
      static std::atomic<int> auto_logs{0};
      if (auto_logs.fetch_add(1) < 8)
        std::fprintf(stderr,
            "checkpoint pump paint auto-validate hwnd=0x%llx gen=%llu\n",
            (unsigned long long)message.hwnd,
            (unsigned long long)paint_gen);
    }
  }
}
void s_def_window_proc(GuestCtx& c) {  // (hwnd,msg,wparam,lparam)
  // Real DefWindowProc validates the update region on WM_PAINT;
  // a no-op left paint_dirty set and synth paint looped forever.
  if (c.gpr[RDX] == 0x000f) {
    std::lock_guard<std::mutex> lock(g_mutex);
    validate_paint_locked(c.gpr[RCX]);
  }
  c.gpr[RAX] = 0;
}
void s_invalidate_rect(GuestCtx& c) {  // (hwnd, rect, erase)
  bool known;
  { std::lock_guard<std::mutex> lock(g_mutex);
    known = !c.gpr[RCX] || g_windows.count(c.gpr[RCX]) != 0; }
  if (known && c.gpr[RCX]) {
    { std::lock_guard<std::mutex> lock(g_mutex);
      auto it=g_windows.find(c.gpr[RCX]); if(it!=g_windows.end()) mark_paint_dirty_locked(it->second); }
    enqueue(VirtualMessage{c.gpr[RCX], 0x000f /*WM_PAINT*/, 0, 0});
  }
  c.gpr[RAX] = known ? 1 : 0;
}
void s_set_timer(GuestCtx& c) {  // (hwnd,id,elapse,proc): periodic WM_TIMER
  uint64_t hwnd = c.gpr[RCX];
  uint32_t elapse = (uint32_t)c.gpr[8];
  if (elapse < 10) elapse = 10;  // USER_TIMER_MINIMUM; 1ms periodic
  // detached thread + notify_all storm starves the pumper it feeds
  uint64_t proc = c.gpr[9];
  uint32_t owner = guest_current_tid();
  uint64_t id = c.gpr[RDX];
  uint64_t gen;
  {
    std::lock_guard<std::mutex> lock(g_mutex);
    if (hwnd) { auto it=g_windows.find(hwnd);
      if (it==g_windows.end()) { set_last_error(1400); c.gpr[RAX]=0; return; }
      if (it->second.owner_tid) owner = it->second.owner_tid; }
    if (!id) id = g_next_timer_id++;
    gen = ++g_timer_gen;
    g_timers[{hwnd,id}] = TimerInfo{hwnd,id,proc,elapse,owner,gen};
  }
  std::thread([hwnd,id,proc,elapse,owner,gen] {
    for (;;) {
      std::this_thread::sleep_for(std::chrono::milliseconds(elapse));
      { std::lock_guard<std::mutex> lock(g_mutex);
        auto it=g_timers.find({hwnd,id});
        if (it==g_timers.end() || it->second.gen!=gen) return; }
      enqueue_to(owner, VirtualMessage{hwnd,0x0113,id,proc});
    }
  }).detach();
  std::fprintf(stderr,"checkpoint pump SetTimer hwnd=0x%llx id=%llu elapse=%u owner=%u\n",
               (unsigned long long)hwnd,(unsigned long long)id,elapse,owner);
  c.gpr[RAX] = id;
}
void s_kill_timer(GuestCtx& c) {
  std::lock_guard<std::mutex> lock(g_mutex);
  bool erased = g_timers.erase({c.gpr[RCX], c.gpr[RDX]}) != 0;
  for (auto& kv : g_queues) {  // purge already-queued WM_TIMER
    auto& q = kv.second;
    q.erase(std::remove_if(q.begin(), q.end(), [&](const VirtualMessage& m) {
      return m.message == 0x0113 && m.hwnd == c.gpr[RCX] &&
             m.wparam == c.gpr[RDX]; }), q.end());
  }
  c.gpr[RAX] = erased ? 1 : 0;
}
void s_begin_paint(GuestCtx& c) {  // (hwnd, PAINTSTRUCT*): hdc, fErase, rcPaint
  int32_t w=0,h=0;
  { std::lock_guard<std::mutex> lock(g_mutex);
    auto it=g_windows.find(c.gpr[RCX]);
    if (it==g_windows.end()) { c.gpr[RAX]=0; return; }
    client_size(it->second, w, h); it->second.paint_dirty=false; }
  for (int i=0;i<64;i+=8) guest_write(c,c.gpr[RDX]+i,(uint64_t)0);
  uint64_t dc = 0x74000000ull | (c.gpr[RCX] & 0xffff);
  guest_write(c,c.gpr[RDX],dc);
  guest_write(c,c.gpr[RDX]+8,(uint32_t)1);  // fErase
  write_rect(c,c.gpr[RDX]+12,0,0,w,h);      // rcPaint @+12
  c.gpr[RAX]=dc;
}
void s_end_paint(GuestCtx& c) { (void)c; c.gpr[RAX]=1; }
void s_validate_rect(GuestCtx& c) {
  std::lock_guard<std::mutex> lock(g_mutex);
  auto it=g_windows.find(c.gpr[RCX]);
  if (it==g_windows.end()) { c.gpr[RAX]=0; return; }
  it->second.paint_dirty=false;
  auto& q=g_queues[it->second.owner_tid];
  q.erase(std::remove_if(q.begin(),q.end(),[&](const VirtualMessage& m){
    return m.message==0x000f && m.hwnd==c.gpr[RCX]; }), q.end());
  c.gpr[RAX]=1;
}
void s_get_update_rect(GuestCtx& c) {  // (hwnd,rect,erase)
  int32_t w=0,h=0; bool dirty=false;
  { std::lock_guard<std::mutex> lock(g_mutex);
    auto it=g_windows.find(c.gpr[RCX]);
    if (it==g_windows.end()) { c.gpr[RAX]=0; return; }
    client_size(it->second, w, h); dirty=it->second.paint_dirty; }
  if (c.gpr[RDX]) write_rect(c,c.gpr[RDX],0,0,dirty?w:0,dirty?h:0);
  c.gpr[RAX]=dirty?1:0;
}
void s_wait_message(GuestCtx& c) {
  const uint32_t tid=guest_current_tid();
  uint64_t tok = diag_wait_begin("WaitMessage", 0, 0xffffffffu,
                                 guest_ret_addr(c));
  { std::unique_lock<std::mutex> lock(g_mutex);
    g_message_cv.wait(lock,[&]{
      VirtualMessage synth;
      return sent_pending_locked(tid) || queue_has(tid,0,0,0) ||
             synth_paint_locked(tid,0,0,0,synth); }); }
  process_sent_messages(c);
  diag_wait_end(tok, "message");
  c.gpr[RAX]=1;
}
void s_msg_wait(GuestCtx& c) {  // (count,handles,waitAll,timeout,mask)
  // Real handle+message wait: the old message-only version parked
  // INFINITE even when a waited event was signaled -- a loading
  // thread MsgWaiting on an IO/job event never woke.
  uint32_t count=(uint32_t)c.gpr[RCX];
  // (count,handles,waitAll,timeout,mask): timeout in R9, mask stack.
  uint64_t timeout=(uint32_t)c.gpr[9],mask=0,msg_flags=0;
  stack_arg(c,0x28,mask);
  stack_arg(c,0x30,msg_flags);  // Ex only: MWMO_ALERTABLE=2
  const uint32_t tid=guest_current_tid();
  if (count > 63) { set_last_error(87); c.gpr[RAX]=0xffffffffull; return; }
  std::vector<uint64_t> handles;
  for (uint32_t i=0;i<count;i++) {
    uint64_t h=0;
    if (!guest_read(c, c.gpr[RDX]+i*8, h)) {
      set_last_error(87); c.gpr[RAX]=0xffffffffull; return;
    }
    handles.push_back(h);
  }
  bool wait_all = c.gpr[8] != 0;
  uint64_t ret=0; guest_read(c, c.gpr[RSP], ret);
  uint64_t tok = diag_wait_begin("MsgWaitForMultipleObjects",
                                 count?handles[0]:0,
                                 (uint32_t)timeout, ret);
  auto deadline = std::chrono::steady_clock::now() +
      std::chrono::milliseconds(timeout==0xffffffffull?0:(uint32_t)timeout);
  uint32_t result = 258;  // WAIT_TIMEOUT
  for (;;) {
    if (count) {
      int r = poll_wait_handles(handles.data(), count, wait_all);
      if (r == -2) { result = 0xffffffffu; set_last_error(6); break; }
      if (r >= 0) { result = (uint32_t)r; break; }
    }
    process_sent_messages(c);
    if ((msg_flags & 2) && run_pending_apcs_now(c)) { result = 0xc0; break; }
    {
      std::lock_guard<std::mutex> lock(g_mutex);
      // Honor the QS_* wake mask; synth paint counts as QS_PAINT.
      auto cat = [](uint32_t msg) -> uint64_t {
        if (msg == 0x0113) return 0x0010;              // QS_TIMER
        if (msg == 0x000f) return 0x0020;              // QS_PAINT
        if (msg >= 0x0100 && msg <= 0x0109) return 1;  // QS_KEY
        if (msg == 0x0200) return 2;                   // QS_MOUSEMOVE
        if (msg >= 0x0201 && msg <= 0x020e) return 4;  // QS_MOUSEBUTTON
        return 0x0008;                                 // QS_POSTMESSAGE
      };
      bool any = !mask || (mask & 0x04ff) == 0x04ff;
      bool hit = false;
      auto qit = g_queues.find(tid);
      if (qit != g_queues.end())
        for (auto& m : qit->second)
          if (any || (mask & cat(m.message))) { hit = true; break; }
      if (!hit && (any || (mask & 0x0020))) {
        VirtualMessage synth;
        hit = synth_paint_locked(tid,0,0,0,synth);
      }
      if (hit) { result = count; break; }
    }
    if (timeout != 0xffffffffull &&
        std::chrono::steady_clock::now() >= deadline) break;
    std::this_thread::sleep_for(std::chrono::milliseconds(1));
  }
  diag_wait_end(tok, result==258?"timeout":result==count?"message":
                     result==0xffffffffu?"invalid":"signaled");
  static std::atomic<int> logs{0};
  if (logs.fetch_add(1) < 16)
    std::fprintf(stderr,"checkpoint pump MsgWait count=%u timeout=%llu mask=0x%llx result=%u\n",
                 count,(unsigned long long)timeout,(unsigned long long)mask,result);
  c.gpr[RAX]=result;
}
void s_send_message(GuestCtx& c) {
  uint64_t proc = 0; uint32_t owner=0;
  {
    std::lock_guard<std::mutex> lock(g_mutex);
    auto it = g_windows.find(c.gpr[RCX]);
    if (it != g_windows.end()) { proc = it->second.wndproc; owner=it->second.owner_tid; }
  }
  VirtualMessage m{c.gpr[RCX], static_cast<uint32_t>(c.gpr[RDX]),
                   c.gpr[8], c.gpr[9]};
  if (owner && owner != guest_current_tid()) {
    std::fprintf(stderr,"checkpoint pump SendMessage cross owner=%u caller=%u msg=0x%x\n",owner,guest_current_tid(),(uint32_t)c.gpr[RDX]);
    auto sm = std::make_shared<SentMessage>();
    sm->m = m;
    { std::lock_guard<std::mutex> lock(g_mutex);
      g_sent[owner].push_back(sm); }
    g_message_cv.notify_all();
    // Sender must pump sent messages addressed to itself while
    // waiting (Win32 deadlock avoidance): two threads SendMessage-ing
    // each other parked forever, invisibly (no diag waiter).
    uint64_t tok = diag_wait_begin("SendMessage", c.gpr[RCX],
                                   0xffffffffu, guest_ret_addr(c));
    for (;;) {
      { std::unique_lock<std::mutex> lock(g_mutex);
        if (g_message_cv.wait_for(lock, std::chrono::milliseconds(5),
                                  [&] { return sm->done; }))
          break; }
      process_sent_messages(c);
    }
    diag_wait_end(tok, sm->failed ? "owner_exit" : "done");
    if (sm->failed) set_last_error(1400);
    c.gpr[RAX] = sm->result;
    return;
  }
  c.gpr[RAX] = call_window_proc(c, proc, m);
}
void s_get_window_long(GuestCtx& c) {
  std::lock_guard<std::mutex> lock(g_mutex);
  auto it = g_windows.find(c.gpr[RCX]);
  if (it == g_windows.end()) { c.gpr[RAX] = 0; return; }
  const int32_t index = static_cast<int32_t>(c.gpr[RDX]);
  const VirtualWindow& w = it->second;
  switch (index) {
    case kGwlStyle: c.gpr[RAX] = w.style; break;
    case kGwlExStyle: c.gpr[RAX] = w.ex_style; break;
    case kGwlpWndProc: c.gpr[RAX] = w.wndproc; break;
    case kGwlpUserData: c.gpr[RAX] = w.user_data; break;
    case kGwlpId: c.gpr[RAX] = w.id; break;
    case kGwlpInstance: c.gpr[RAX] = w.instance; break;
    default: c.gpr[RAX] = 0; break;
  }
}
void s_set_window_long(GuestCtx& c) {
  std::lock_guard<std::mutex> lock(g_mutex);
  auto it = g_windows.find(c.gpr[RCX]);
  if (it == g_windows.end()) { c.gpr[RAX] = 0; return; }
  const int32_t index = static_cast<int32_t>(c.gpr[RDX]);
  const uint64_t value = c.gpr[8];
  VirtualWindow& w = it->second;
  switch (index) {
    case kGwlStyle: c.gpr[RAX] = w.style; w.style = static_cast<uint32_t>(value); break;
    case kGwlExStyle: c.gpr[RAX] = w.ex_style; w.ex_style = static_cast<uint32_t>(value); break;
    case kGwlpWndProc: c.gpr[RAX] = w.wndproc; w.wndproc = value; break;
    case kGwlpUserData: c.gpr[RAX] = w.user_data; w.user_data = value; break;
    case kGwlpId: c.gpr[RAX] = w.id; w.id = value; break;
    default: c.gpr[RAX] = 0; break;
  }
}
void s_get_window_rect(GuestCtx& c) {
  std::lock_guard<std::mutex> lock(g_mutex);
  auto it = g_windows.find(c.gpr[RCX]);
  if (it == g_windows.end()) { c.gpr[RAX] = 0; return; }
  const auto& w = it->second;
  c.gpr[RAX] = write_rect(c, c.gpr[RDX], w.x, w.y,
      w.x + w.width, w.y + w.height) ? 1 : 0;
}
void s_get_client_rect(GuestCtx& c) {
  std::lock_guard<std::mutex> lock(g_mutex);
  auto it = g_windows.find(c.gpr[RCX]);
  if (it == g_windows.end()) { c.gpr[RAX] = 0; return; }
  const auto& w = it->second;
  int32_t cw = 0, ch = 0;
  client_size(w, cw, ch);  // client excludes frame/caption/menu
  c.gpr[RAX] = write_rect(c, c.gpr[RDX], 0, 0, cw, ch) ? 1 : 0;
}
void s_set_window_pos(GuestCtx& c) {
  uint64_t width = 0, height = 0, flags = 0;
  if (!stack_arg(c, 0x28, width) || !stack_arg(c, 0x30, height) ||
      !stack_arg(c, 0x38, flags)) {
    c.gpr[RAX] = 0; return;
  }
  const int32_t x = static_cast<int32_t>(c.gpr[8]);
  const int32_t y = static_cast<int32_t>(c.gpr[9]);
  int32_t cw = 0, ch = 0, ox = 0, oy = 0;
  bool moved = false, sized = false, show = false, hide = false, redraw = false;
  {
    std::lock_guard<std::mutex> lock(g_mutex);
    auto it = g_windows.find(c.gpr[RCX]);
    if (it == g_windows.end()) { c.gpr[RAX] = 0; return; }
    auto& w = it->second;
    if (!(flags & 0x0002u)) { w.x = x; w.y = y; moved = true; }
    if (!(flags & 0x0001u)) {  // SWP_NOSIZE
      w.width = static_cast<int32_t>(width);
      w.height = static_cast<int32_t>(height);
      sized = true;
    }
    // SWP_SHOWWINDOW/SWP_HIDEWINDOW: engines commonly show the main
    // window this way instead of ShowWindow; ignoring the flags left
    // it invisible/unactivated with no WM_SHOWWINDOW/ACTIVATE/PAINT.
    if (flags & 0x0040u) { show = !w.visible; w.visible = true;
                           mark_paint_dirty_locked(w); }
    if (flags & 0x0080u) { hide = w.visible; w.visible = false; }
    if (flags & 0x0020u) sized = true;  // SWP_FRAMECHANGED -> WM_SIZE
    // Resize/move invalidates the exposed area unless SWP_NOREDRAW
    // (0x0008); only the show transition marked dirty before, so a
    // visible resize produced WM_SIZE but no WM_PAINT.
    if ((sized || moved) && w.visible && !(flags & 0x0008u)) {
      mark_paint_dirty_locked(w); redraw = true;
    }
    client_size(w, cw, ch);
    NonClient n = nonclient_for(w.style, w.menu != 0);
    ox = w.x + n.frame;
    oy = w.y + n.frame + n.caption + n.menu;
  }
  std::fprintf(stderr,
      "checkpoint window SetWindowPos hwnd=0x%llx flags=0x%llx "
      "show=%d hide=%d caller_tid=%u\n",
      (unsigned long long)c.gpr[RCX], (unsigned long long)flags,
      show ? 1 : 0, hide ? 1 : 0, guest_current_tid());
  if (moved)
    enqueue(VirtualMessage{c.gpr[RCX], 0x0003 /*WM_MOVE*/, 0,
        (uint64_t)(uint32_t)ox | ((uint64_t)(uint32_t)oy << 16)});
  if (sized)
    enqueue(VirtualMessage{c.gpr[RCX], 0x0005 /*WM_SIZE*/, 0,
        (uint64_t)(uint16_t)cw | ((uint64_t)(uint16_t)ch << 16)});
  if (redraw && !show)
    enqueue(VirtualMessage{c.gpr[RCX], 0x000f /*WM_PAINT*/, 0, 0});
  if (hide)
    enqueue(VirtualMessage{c.gpr[RCX], 0x0018 /*WM_SHOWWINDOW*/, 0, 0});
  if (show) {
    if (!(flags & 0x0010u)) activate_window(c.gpr[RCX]);  // !SWP_NOACTIVATE
    else enqueue(VirtualMessage{c.gpr[RCX], 0x0018 /*WM_SHOWWINDOW*/, 1, 0});
    enqueue(VirtualMessage{c.gpr[RCX], 0x000f /*WM_PAINT*/, 0, 0});
  }
  c.gpr[RAX] = 1;
}
void s_call_window_proc_shim(GuestCtx& c) {  // (proc,hwnd,msg,wparam,lparam)
  uint64_t lparam = 0;
  if (!stack_arg(c, 0x28, lparam)) { c.gpr[RAX] = 0; return; }
  c.gpr[RAX] = call_window_proc(c, c.gpr[RCX],
      VirtualMessage{c.gpr[RDX], (uint32_t)c.gpr[8], c.gpr[9], lparam});
}
// --- Phase F batch 2: remaining USER32 imports, stateful semantics ---
bool read_point(GuestCtx& c, uint64_t at, int32_t& x, int32_t& y) {
  return guest_read(c, at, x) && guest_read(c, at + 4, y);
}
bool write_point(GuestCtx& c, uint64_t at, int32_t x, int32_t y) {
  return guest_write(c, at, x) && guest_write(c, at + 4, y);
}
void s_screen_to_client(GuestCtx& c) {
  int32_t x = 0, y = 0;
  std::lock_guard<std::mutex> lock(g_mutex);
  auto it = g_windows.find(c.gpr[RCX]);
  if (it == g_windows.end() || !read_point(c, c.gpr[RDX], x, y)) { c.gpr[RAX] = 0; return; }
  NonClient n = nonclient_for(it->second.style, it->second.menu != 0);
  c.gpr[RAX] = write_point(c, c.gpr[RDX],
      x - it->second.x - n.frame,
      y - it->second.y - n.frame - n.caption - n.menu) ? 1 : 0;
}
void s_client_to_screen(GuestCtx& c) {
  int32_t x = 0, y = 0;
  std::lock_guard<std::mutex> lock(g_mutex);
  auto it = g_windows.find(c.gpr[RCX]);
  if (it == g_windows.end() || !read_point(c, c.gpr[RDX], x, y)) { c.gpr[RAX] = 0; return; }
  NonClient n = nonclient_for(it->second.style, it->second.menu != 0);
  c.gpr[RAX] = write_point(c, c.gpr[RDX],
      x + it->second.x + n.frame,
      y + it->second.y + n.frame + n.caption + n.menu) ? 1 : 0;
}
void s_get_cursor_pos(GuestCtx& c) {
  std::lock_guard<std::mutex> lock(g_mutex);
  c.gpr[RAX] = write_point(c, c.gpr[RCX], g_cursor_x, g_cursor_y) ? 1 : 0;
}
void s_set_cursor_pos(GuestCtx& c) {
  std::lock_guard<std::mutex> lock(g_mutex);
  g_cursor_x = (int32_t)c.gpr[RCX]; g_cursor_y = (int32_t)c.gpr[RDX];
  if (g_clip) {
    g_cursor_x = std::max(g_clip_rect[0], std::min(g_cursor_x, g_clip_rect[2] - 1));
    g_cursor_y = std::max(g_clip_rect[1], std::min(g_cursor_y, g_clip_rect[3] - 1));
  }
  c.gpr[RAX] = 1;
}
void s_clip_cursor(GuestCtx& c) {
  std::lock_guard<std::mutex> lock(g_mutex);
  if (!c.gpr[RCX]) { g_clip = false; c.gpr[RAX] = 1; return; }
  int32_t r[4];
  for (int i = 0; i < 4; i++)
    if (!guest_read(c, c.gpr[RCX] + i * 4, r[i])) { c.gpr[RAX] = 0; return; }
  std::copy(std::begin(r), std::end(r), g_clip_rect);
  g_clip = true; c.gpr[RAX] = 1;
}
void s_show_cursor(GuestCtx& c) {
  std::lock_guard<std::mutex> lock(g_mutex);
  g_cursor_show += (int32_t)c.gpr[RCX] ? 1 : -1;
  c.gpr[RAX] = (uint64_t)(int64_t)g_cursor_show;
}
void s_async_key(GuestCtx& c) {
  std::lock_guard<std::mutex> lock(g_mutex);
  uint64_t vk = c.gpr[RCX] & 0xff;
  c.gpr[RAX] = g_key_down[vk] ? 0x8000 : 0;
  static std::atomic<uint64_t> n{0};
  const uint64_t k = ++n;
  if (k <= 8 || (c.gpr[RAX] && k % 500 == 0))
    std::fprintf(stderr, "checkpoint input_async_key vk=0x%llx down=%d n=%llu\n",
                 (unsigned long long)vk, c.gpr[RAX] ? 1 : 0,
                 (unsigned long long)k);
}
void s_key_state(GuestCtx& c) {
  std::lock_guard<std::mutex> lock(g_mutex);
  uint64_t vk = c.gpr[RCX] & 0xff;
  c.gpr[RAX] = (g_key_down[vk] ? 0x8000 : 0) | (g_key_toggled[vk] ? 1 : 0);
}
void s_system_params(GuestCtx& c) {  // (action,param,pvParam,winini)
  uint32_t action = (uint32_t)c.gpr[RCX];
  if (action == 0x0030) {  // SPI_GETWORKAREA
    c.gpr[RAX] = write_rect(c, c.gpr[8], 0, 0, kDisplayW, kDisplayH) ? 1 : 0;
  } else if (action == 0x0003) {  // SPI_GETBEEP
    c.gpr[RAX] = guest_write(c, c.gpr[8], (uint32_t)0) ? 1 : 0;
  } else if (action == 0x0068) {  // SPI_GETMOUSESPEED
    c.gpr[RAX] = guest_write(c, c.gpr[8], (uint32_t)10) ? 1 : 0;
  } else { set_last_error(87); c.gpr[RAX] = 0; }
}
// Display enumeration: same mode list as DXGI GetDisplayModeList
// (14 resolutions x 60/120Hz), current mode 1920x1080@120. The old
// shim reported a single 2620x1215 mode: an engine enumerating modes
// to match its 1920x1080 config found no match on the Win32 side
// while DXGI offered it -- exactly the kind of silent init abort
// with com_fails=0 seen on device.
constexpr uint32_t kDisplayModes[][2] = {
    {640,480},{800,600},{1024,768},{1280,720},{1280,800},
    {1366,768},{1600,900},{1680,1050},{1920,1080},{1920,1200},
    {2560,1080},{2560,1440},{3440,1440},{3840,2160}};
constexpr int32_t kDisplayModeCount =
    (int32_t)(sizeof(kDisplayModes) / sizeof(kDisplayModes[0])) * 2;
constexpr int32_t kCurrentMode = 3 * 2 + 1;  // 1280x720 @120
template <bool W> void s_enum_display(GuestCtx& c) {
  // (device, modeNum, DEVMODE*[, flags])  modeNum -1=current -2=registry
  int32_t mode = (int32_t)c.gpr[RDX];
  if (mode == -1 || mode == -2) mode = kCurrentMode;
  if (mode < 0 || mode >= kDisplayModeCount) {
    set_last_error(87); c.gpr[RAX] = 0; return;
  }
  uint64_t dm = c.gpr[8];
  // DEVMODEW: name@0[32] spec@64 size@68 fields@72 logpixels@166
  // bits@168 width@172 height@176 flags@180 freq@184 (size 220)
  // DEVMODEA: name@0[32] spec@32 size@36 fields@40 logpixels@134
  // bits@136 width@140 height@144 flags@148 freq@152 (size 156)
  const uint64_t name_at = dm;
  const uint64_t spec_at = dm + (W ? 64 : 32);
  const uint64_t size_at = dm + (W ? 68 : 36);
  const uint64_t fields_at = dm + (W ? 72 : 40);
  const uint64_t logpix_at = dm + (W ? 166 : 134);
  const uint64_t bits_at = dm + (W ? 168 : 136);
  const uint64_t width_at = dm + (W ? 172 : 140);
  const uint64_t height_at = dm + (W ? 176 : 144);
  const uint64_t dflags_at = dm + (W ? 180 : 148);
  const uint64_t freq_at = dm + (W ? 184 : 152);
  uint16_t size = 0;
  if (!dm || !guest_read(c, size_at, size) ||
      size < (W ? 188 : 156)) {
    set_last_error(87); c.gpr[RAX] = 0; return;
  }
  const char* dev = "\\\\.\\DISPLAY1";
  for (size_t i = 0; i < 32; i++) {
    uint16_t ch = dev[i] ? (uint8_t)dev[i] : 0;
    if (W) guest_write(c, name_at + i * 2, ch);
    else guest_write(c, name_at + i, (uint8_t)ch);
    if (!dev[i]) break;
  }
  uint32_t w = kDisplayModes[mode / 2][0];
  uint32_t h = kDisplayModes[mode / 2][1];
  uint32_t hz = (mode % 2) ? 120 : 60;
  bool ok = guest_write(c, spec_at, (uint16_t)0x0401) &&
      // DM_BITSPERPEL|DM_PELSWIDTH|DM_PELSHEIGHT|DM_DISPLAYFREQUENCY
      guest_write(c, fields_at, (uint32_t)0x004C0000u) &&
      guest_write(c, logpix_at, (uint16_t)96) &&
      guest_write(c, bits_at, (uint32_t)32) &&
      guest_write(c, width_at, w) && guest_write(c, height_at, h) &&
      guest_write(c, dflags_at, (uint32_t)0) &&
      guest_write(c, freq_at, hz);
  static int logs = 0;
  if (logs++ < 8)
    std::fprintf(stderr,
        "checkpoint display EnumDisplaySettings%s mode=%d %ux%u@%u ret=%d\n",
        W ? "W" : "A", mode, w, h, hz, ok ? 1 : 0);
  c.gpr[RAX] = ok ? 1 : 0;
}
template <bool W> void s_enum_display_devices(GuestCtx& c) {
  // (deviceName, iDevNum, DISPLAY_DEVICE*, flags): one primary
  // attached display, then ERROR_NO_MORE_ITEMS-style FALSE.
  uint32_t idx = (uint32_t)c.gpr[RDX];
  uint64_t dd = c.gpr[8];
  uint32_t cb = 0;
  if (!dd || !guest_read(c, dd, cb) || cb < (W ? 840u : 424u)) {
    set_last_error(87); c.gpr[RAX] = 0; return;
  }
  if (idx != 0) { set_last_error(259); c.gpr[RAX] = 0; return; }
  if (guest_range(c, dd, cb)) std::memset(guest_ptr(c, dd), 0, cb);
  guest_write(c, dd, cb);
  auto put = [&](uint64_t at, const char* t, size_t cap_chars) {
    for (size_t i = 0; i < cap_chars && t[i]; i++) {
      if (W) guest_write(c, at + i * 2, (uint16_t)(uint8_t)t[i]);
      else guest_write(c, at + i, (uint8_t)t[i]);
    }
  };
  // DISPLAY_DEVICEW: cb@0 name@4[32] string@68[128] flags@324
  // id@328[128] key@584[128]; A: name@4[32] string@36[128]
  // flags@164 id@168[128] key@296[128].
  put(dd + 4, "\\\\.\\DISPLAY1", 31);
  put(dd + (W ? 68 : 36), "Adreno 825", 127);
  guest_write(c, dd + (W ? 324 : 164),
              (uint32_t)(0x1 | 0x4));  // attached + primary
  put(dd + (W ? 328 : 168), "PCI\\VEN_5143&DEV_8250", 127);
  put(dd + (W ? 584 : 296),
      "\\Registry\\Machine\\System\\CurrentControlSet\\Control\\Video"
      "\\{00000000-0000-0000-0000-000000000000}\\0000", 127);
  std::fprintf(stderr,
      "checkpoint display EnumDisplayDevices%s idx=%u ret=1 "
      "name=\\\\.\\DISPLAY1\n", W ? "W" : "A", idx);
  c.gpr[RAX] = 1;
}
void s_monitor_from_window(GuestCtx& c) {
  bool known;
  { std::lock_guard<std::mutex> lock(g_mutex);
    known = g_windows.count(c.gpr[RCX]) != 0; }
  uint32_t flags = (uint32_t)c.gpr[RDX];
  c.gpr[RAX] = (known || flags != 0) ? kMonitor : 0;
}
void s_monitor_from_point(GuestCtx& c) {
  // POINT by value: x low32, y high32 of RCX; flags in RDX.
  int32_t x = (int32_t)(uint32_t)c.gpr[RCX];
  int32_t y = (int32_t)(uint32_t)(c.gpr[RCX] >> 32);
  uint32_t flags = (uint32_t)c.gpr[RDX];
  bool inside = x >= 0 && y >= 0 && x < kDisplayW && y < kDisplayH;
  c.gpr[RAX] = (inside || flags != 0) ? kMonitor : 0;
}
void s_monitor_from_rect(GuestCtx& c) {
  int32_t r[4] = {};
  bool ok = c.gpr[RCX] != 0;
  for (int i = 0; ok && i < 4; i++)
    ok = guest_read(c, c.gpr[RCX] + i * 4, r[i]);
  uint32_t flags = (uint32_t)c.gpr[RDX];
  bool overlap = ok && r[2] > 0 && r[3] > 0 && r[0] < kDisplayW &&
                 r[1] < kDisplayH;
  c.gpr[RAX] = (overlap || flags != 0) ? kMonitor : 0;
}
template <bool W> void s_get_monitor_info(GuestCtx& c) {
  // MONITORINFO: cb@0 rcMonitor@4 rcWork@20 dwFlags@36;
  // MONITORINFOEX adds szDevice[32]@40.
  uint64_t mi = c.gpr[RDX];
  uint32_t cb = 0;
  if (c.gpr[RCX] != kMonitor || !mi || !guest_read(c, mi, cb) ||
      cb < 40) {
    set_last_error(87); c.gpr[RAX] = 0; return;
  }
  bool ok = write_rect(c, mi + 4, 0, 0, kDisplayW, kDisplayH) &&
            write_rect(c, mi + 20, 0, 0, kDisplayW, kDisplayH) &&
            guest_write(c, mi + 36, (uint32_t)1);  // MONITORINFOF_PRIMARY
  if (ok && cb >= (W ? 104u : 72u)) {
    const char* dev = "\\\\.\\DISPLAY1";
    for (size_t i = 0; dev[i] && i < 31; i++) {
      if (W) guest_write(c, mi + 40 + i * 2, (uint16_t)(uint8_t)dev[i]);
      else guest_write(c, mi + 40 + i, (uint8_t)dev[i]);
    }
  }
  std::fprintf(stderr,
      "checkpoint display GetMonitorInfo%s %dx%d primary=1 ret=%d\n",
      W ? "W" : "A", kDisplayW, kDisplayH, ok ? 1 : 0);
  c.gpr[RAX] = ok ? 1 : 0;
}
void s_enum_display_monitors(GuestCtx& c) {
  // (hdc, clipRect, proc, data): one monitor, proc(monitor,hdc,rect,data)
  uint64_t proc = c.gpr[8];
  if (!proc) { c.gpr[RAX] = 0; return; }
  uint64_t rect_at = c.gpr[RSP] >= 0x100 ? c.gpr[RSP] - 0x100 : 0;
  if (rect_at) write_rect(c, rect_at, 0, 0, kDisplayW, kDisplayH);
  uint64_t result = 1;
  if (GuestFn fn = find_guest_fn(proc)) {
    uint64_t saved[16];
    std::copy(std::begin(c.gpr), std::end(c.gpr), saved);
    c.gpr[RCX] = kMonitor; c.gpr[RDX] = saved[RCX];  // hdc
    c.gpr[8] = rect_at; c.gpr[9] = saved[9];
    fn(c);
    result = c.gpr[RAX];
    std::copy(std::begin(saved), std::end(saved), std::begin(c.gpr));
  } else if (recomp_call_guest_proc) {
    result = recomp_call_guest_proc(proc, kMonitor, c.gpr[RCX], rect_at,
                                    c.gpr[9]);
  } else {
    std::fprintf(stderr,
        "checkpoint display EnumDisplayMonitors proc_unresolved=1\n");
    c.gpr[RAX] = 0; return;
  }
  c.gpr[RAX] = result ? 1 : 0;
}
void s_dwm_composition(GuestCtx& c) {
  // DwmIsCompositionEnabled(BOOL*): composition on, S_OK. Engines
  // branch on this for flip-model/tearing paths; failing it (or a
  // missing dwmapi) is a silent path change.
  if (c.gpr[RCX]) guest_write(c, c.gpr[RCX], (uint32_t)1);
  std::fprintf(stderr, "checkpoint display DwmIsCompositionEnabled=1\n");
  c.gpr[RAX] = c.gpr[RCX] ? 0 : 0x80070057ull;  // S_OK / E_INVALIDARG
}
void s_dwm_ok(GuestCtx& c) { (void)c; c.gpr[RAX] = 0; }  // DwmFlush etc
void s_get_system_metrics(GuestCtx& c) {
  int32_t n = (int32_t)c.gpr[RCX];
  int32_t v = 0;
  switch (n) {
    case 0: v = kDisplayW; break;          // SM_CXSCREEN
    case 1: v = kDisplayH; break;          // SM_CYSCREEN
    case 2: case 3: v = 17; break;         // scroll bars
    case 4: v = 32; break;                 // SM_CYCAPTION (matches Adjust)
    case 5: case 6: v = 1; break;          // SM_CXBORDER/CYBORDER
    case 7: case 8: v = 1; break;          // fixed frame
    case 15: v = 20; break;                // SM_CYMENU
    case 16: v = kDisplayW; break;         // SM_CXFULLSCREEN
    case 17: v = kDisplayH; break;         // SM_CYFULLSCREEN
    case 32: case 33: v = 8; break;        // SM_CXFRAME/CYFRAME (thick)
    case 61: v = kDisplayW; break;         // SM_CXMAXIMIZED
    case 62: v = kDisplayH; break;         // SM_CYMAXIMIZED
    case 80: v = 1; break;                 // SM_CMONITORS
    case 81: v = 1; break;                 // SM_SAMEDISPLAYFORMAT
    default: v = 0; break;
  }
  c.gpr[RAX] = (uint64_t)(int64_t)v;
}
void s_get_device_caps(GuestCtx& c) {
  int32_t idx = (int32_t)c.gpr[RDX];
  int32_t v = 0;
  switch (idx) {
    case 8: v = kDisplayW; break;          // HORZRES
    case 10: v = kDisplayH; break;         // VERTRES
    case 12: v = 32; break;                // BITSPIXEL
    case 14: v = 1; break;                 // PLANES
    case 88: case 90: v = 96; break;       // LOGPIXELSX/Y
    case 117: v = kDisplayH; break;        // DESKTOPVERTRES
    case 118: v = kDisplayW; break;        // DESKTOPHORZRES
    default: v = 0; break;
  }
  c.gpr[RAX] = (uint64_t)(int64_t)v;
}
template <bool W> void s_change_display_settings(GuestCtx& c) {
  // ChangeDisplaySettings[Ex](devmode, flags): accept only modes we
  // enumerate (or NULL = back to registry/current), else BADMODE.
  uint64_t dm = c.gpr[RCX];
  // Ex variant: (device, devmode, hwnd, flags, param) devmode in RDX;
  // distinguished by registration wrapper below via c.gpr[8] marker.
  if (c.gpr[8] == 0xE5E5E5E5ull) dm = c.gpr[RDX];
  if (!dm) { c.gpr[RAX] = 0; return; }     // DISP_CHANGE_SUCCESSFUL
  uint32_t w = 0, h = 0;
  guest_read(c, dm + 172, w);
  guest_read(c, dm + 176, h);
  bool known = false;
  for (auto& m : kDisplayModes)
    if (m[0] == w && m[1] == h) known = true;
  std::fprintf(stderr,
      "checkpoint display ChangeDisplaySettings %ux%u ret=%s\n", w, h,
      known ? "SUCCESSFUL" : "BADMODE");
  c.gpr[RAX] = known ? 0 : (uint64_t)(int64_t)-2;  // DISP_CHANGE_BADMODE
}
void s_change_display_settings_ex_w(GuestCtx& c) {
  uint64_t saved = c.gpr[8];
  c.gpr[8] = 0xE5E5E5E5ull;
  s_change_display_settings<true>(c);
  c.gpr[8] = saved;
}
void s_adjust_rect(GuestCtx& c) {  // (rect,style,menu) no caption metrics model:
  int32_t r[4];                    // border = WS_BORDER/THICKFRAME frame 8px
  for (int i = 0; i < 4; i++)
    if (!guest_read(c, c.gpr[RCX] + i * 4, r[i])) { c.gpr[RAX] = 0; return; }
  uint32_t style = (uint32_t)c.gpr[RDX];
  NonClient nc = nonclient_for(style, c.gpr[8] != 0);
  int32_t frame = nc.frame, caption = nc.caption, menu = nc.menu;
  c.gpr[RAX] = write_rect(c, c.gpr[RCX], r[0] - frame, r[1] - frame - caption - menu,
                          r[2] + frame, r[3] + frame) ? 1 : 0;
}
void s_set_rect(GuestCtx& c) {
  uint64_t bottom = 0;
  if (!stack_arg(c, 0x28, bottom)) { c.gpr[RAX] = 0; return; }
  c.gpr[RAX] = write_rect(c, c.gpr[RCX], (int32_t)c.gpr[RDX], (int32_t)c.gpr[8],
                          (int32_t)c.gpr[9], (int32_t)bottom) ? 1 : 0;
}
void s_set_prop(GuestCtx& c) {
  std::string name = fold(utf8_ascii(c, c.gpr[RDX]));
  std::lock_guard<std::mutex> lock(g_mutex);
  auto it = g_windows.find(c.gpr[RCX]);
  if (it == g_windows.end() || name.empty()) { c.gpr[RAX] = 0; return; }
  it->second.props[name] = c.gpr[8];
  c.gpr[RAX] = 1;
}
void s_get_prop(GuestCtx& c) {
  std::string name = fold(utf8_ascii(c, c.gpr[RDX]));
  std::lock_guard<std::mutex> lock(g_mutex);
  auto it = g_windows.find(c.gpr[RCX]);
  if (it == g_windows.end()) { c.gpr[RAX] = 0; return; }
  auto p = it->second.props.find(name);
  c.gpr[RAX] = p == it->second.props.end() ? 0 : p->second;
}
void s_set_dlg_text(GuestCtx& c) {  // (dlg,id,text): child title by id
  std::string text = utf8_ascii(c, c.gpr[8]);
  std::lock_guard<std::mutex> lock(g_mutex);
  for (auto& kv : g_windows)
    if (kv.second.parent == c.gpr[RCX] && kv.second.id == c.gpr[RDX]) {
      kv.second.title = text; c.gpr[RAX] = 1; return;
    }
  auto it = g_windows.find(c.gpr[RCX]);
  if (it != g_windows.end()) { it->second.title = text; c.gpr[RAX] = 1; return; }
  c.gpr[RAX] = 0;
}
void s_desktop(GuestCtx& c) { c.gpr[RAX] = kDesktop; }
void s_foreground(GuestCtx& c) {
  std::lock_guard<std::mutex> lock(g_mutex);
  c.gpr[RAX] = g_foreground ? g_foreground : g_active;
}
void s_active(GuestCtx& c) {
  std::lock_guard<std::mutex> lock(g_mutex); c.gpr[RAX] = g_active;
}
void s_set_active(GuestCtx& c) {
  uint64_t prev = 0; bool known = false, was_active = false;
  { std::lock_guard<std::mutex> lock(g_mutex);
    known = g_windows.count(c.gpr[RCX]) != 0;
    prev = g_active; was_active = g_active == c.gpr[RCX]; }
  std::fprintf(stderr,
      "checkpoint window SetActiveWindow hwnd=0x%llx prev=0x%llx "
      "caller_tid=%u ret=0x%llx\n",
      (unsigned long long)c.gpr[RCX], (unsigned long long)prev,
      guest_current_tid(), (unsigned long long)guest_ret_addr(c));
  if (!known) { c.gpr[RAX] = 0; return; }
  c.gpr[RAX] = prev;
  // Re-activation is a message producer (WM_ACTIVATEAPP/ACTIVATE/
  // SETFOCUS): state-only set left a resumed engine parked in
  // GetMessage for a message that never came.
  if (!was_active) activate_window(c.gpr[RCX]);
}
void s_parent(GuestCtx& c) {
  std::lock_guard<std::mutex> lock(g_mutex);
  auto it = g_windows.find(c.gpr[RCX]);
  c.gpr[RAX] = it == g_windows.end() ? 0 : it->second.parent;
}
void s_get_window(GuestCtx& c) {  // GW_HWNDNEXT=2 PREV=3 OWNER=4 CHILD=5
  std::lock_guard<std::mutex> lock(g_mutex);
  uint32_t cmd = (uint32_t)c.gpr[RDX];
  auto it = g_windows.find(c.gpr[RCX]);
  if (it == g_windows.end()) { c.gpr[RAX] = 0; return; }
  if (cmd == 4) { c.gpr[RAX] = it->second.parent; return; }
  if (cmd == 5) {
    for (auto& kv : g_windows)
      if (kv.second.parent == c.gpr[RCX]) { c.gpr[RAX] = kv.first; return; }
    c.gpr[RAX] = 0; return;
  }
  bool past = false;
  for (auto& kv : g_windows) {
    if (past && kv.second.parent == it->second.parent) { c.gpr[RAX] = kv.first; return; }
    if (kv.first == c.gpr[RCX]) past = true;
  }
  c.gpr[RAX] = 0;
}
void s_last_active_popup(GuestCtx& c) { c.gpr[RAX] = c.gpr[RCX]; }
void s_is_iconic(GuestCtx& c) {
  std::lock_guard<std::mutex> lock(g_mutex);
  auto it = g_windows.find(c.gpr[RCX]);
  c.gpr[RAX] = it != g_windows.end() && (it->second.style & 0x20000000u) ? 1 : 0;
}
void s_is_enabled(GuestCtx& c) {
  std::lock_guard<std::mutex> lock(g_mutex);
  auto it = g_windows.find(c.gpr[RCX]);
  c.gpr[RAX] = it != g_windows.end() && !(it->second.style & 0x08000000u) ? 1 : 0;
}
void s_set_capture(GuestCtx& c) {
  std::lock_guard<std::mutex> lock(g_mutex);
  if (!g_windows.count(c.gpr[RCX])) { c.gpr[RAX] = 0; return; }
  c.gpr[RAX] = g_capture; g_capture = c.gpr[RCX];
}
void s_release_capture(GuestCtx& c) {
  std::lock_guard<std::mutex> lock(g_mutex);
  c.gpr[RAX] = g_capture ? 1 : 0; g_capture = 0;
}
void s_load_cursor(GuestCtx& c) {  // pseudo handle by resource id/name hash
  c.gpr[RAX] = 0x72000000ull | (c.gpr[RDX] & 0xffff);
}
void s_load_icon(GuestCtx& c) { c.gpr[RAX] = 0x73000000ull | (c.gpr[RDX] & 0xffff); }
void s_message_box(GuestCtx& c) {  // no UI yet: honest failure, log text
  DMC5RT_LOG("dmc5rt", ("[user32] MessageBoxW (no UI): " +
             utf8_ascii(c, c.gpr[RDX])).c_str());
  set_last_error(87); c.gpr[RAX] = 0;
}
void s_set_hook(GuestCtx& c) {  // (id,proc,instance,thread)
  uint64_t h;
  { std::lock_guard<std::mutex> lock(g_mutex);
    h = g_next_hook += 0x10;
    g_hooks[h] = Hook{c.gpr[RDX], (int32_t)c.gpr[RCX],
                      (uint32_t)c.gpr[9]}; }
  std::fprintf(stderr,
      "checkpoint hook_set id=%d proc=0x%llx thread=%llu caller_tid=%u "
      "ret=0x%llx handle=0x%llx\n",
      (int32_t)c.gpr[RCX], (unsigned long long)c.gpr[RDX],
      (unsigned long long)c.gpr[9], guest_current_tid(),
      (unsigned long long)guest_ret_addr(c), (unsigned long long)h);
  c.gpr[RAX] = h;
}
void s_unhook(GuestCtx& c) {
  std::lock_guard<std::mutex> lock(g_mutex);
  c.gpr[RAX] = g_hooks.erase(c.gpr[RCX]) ? 1 : 0;
}
void s_call_next_hook(GuestCtx& c) {  // (hook,code,wparam,lparam): chain end
  c.gpr[RAX] = 0;
}
void s_map_vk(GuestCtx& c) {  // (code,mapType) VK<->scan for common keys
  uint32_t code = (uint32_t)c.gpr[RCX], type = (uint32_t)c.gpr[RDX];
  static const uint8_t vk2scan[256] = {};
  (void)vk2scan;
  // Letters/digits: VK = ASCII; scan codes differ, use identity for
  // MAPVK_VK_TO_CHAR(2)/CHAR_TO_VK(3) subset, 0 = unmapped otherwise.
  if (type == 2 || type == 3) {
    c.gpr[RAX] = (code >= 'A' && code <= 'Z') || (code >= '0' && code <= '9') ||
                 code == 0x20 ? code : 0;
  } else if (type == 0) {  // VK_TO_VSC: ESC=1, space=0x39, enter=0x1c
    c.gpr[RAX] = code == 0x1b ? 1 : code == 0x20 ? 0x39 : code == 0x0d ? 0x1c : 0;
  } else if (type == 1) {
    c.gpr[RAX] = code == 1 ? 0x1b : code == 0x39 ? 0x20 : code == 0x1c ? 0x0d : 0;
  } else c.gpr[RAX] = 0;
}
void s_send_input(GuestCtx& c) {  // (count, INPUT*, size) x64 INPUT=40 bytes
  uint32_t count = (uint32_t)c.gpr[RCX];
  uint32_t size = (uint32_t)c.gpr[8];
  if (size < 40) { set_last_error(87); c.gpr[RAX] = 0; return; }
  uint32_t done = 0;
  for (uint32_t i = 0; i < count; i++) {
    uint64_t at = c.gpr[RDX] + (uint64_t)i * size;
    uint32_t type = 0;
    if (!guest_read(c, at, type)) break;
    if (type == 1) {  // INPUT_KEYBOARD: wVk@8 wScan@10 dwFlags@12
      uint16_t vk = 0; uint32_t flags = 0;
      guest_read(c, at + 8, vk); guest_read(c, at + 12, flags);
      bool up = flags & 2;
      { std::lock_guard<std::mutex> lock(g_mutex);
        if (vk < 256) { g_key_down[vk] = up ? 0 : 1; if (!up) g_key_toggled[vk] ^= 1; } }
      enqueue(VirtualMessage{g_active, up ? WM_KEYUP : WM_KEYDOWN, vk, 0});
      done++;
    } else if (type == 0) {  // INPUT_MOUSE: dx@8 dy@12 mouseData@16 flags@20
      int32_t dx = 0, dy = 0; uint32_t flags = 0;
      guest_read(c, at + 8, dx); guest_read(c, at + 12, dy);
      guest_read(c, at + 20, flags);
      { std::lock_guard<std::mutex> lock(g_mutex);
        if (flags & 0x8000) { g_cursor_x = dx * kDisplayW / 65535;
                              g_cursor_y = dy * kDisplayH / 65535; }
        else { g_cursor_x += dx; g_cursor_y += dy; } }
      if (flags & 0x0002) enqueue(VirtualMessage{g_active, WM_LBUTTONDOWN, 1, 0});
      if (flags & 0x0004) enqueue(VirtualMessage{g_active, WM_LBUTTONUP, 0, 0});
      if (flags & 0x0008) enqueue(VirtualMessage{g_active, WM_RBUTTONDOWN, 2, 0});
      if (flags & 0x0010) enqueue(VirtualMessage{g_active, WM_RBUTTONUP, 0, 0});
      done++;
    } else break;
  }
  c.gpr[RAX] = done;
}
}  // namespace

bool window_host_visibility(bool visible) {
  uint64_t hwnd = 0;
  { std::lock_guard<std::mutex> lock(g_mutex);
    hwnd = g_last_active ? g_last_active : g_active;
    if (!hwnd || !g_windows.count(hwnd)) return false;
    if (visible) g_active = g_foreground = hwnd;
    else if (g_foreground == hwnd) g_foreground = 0; }
  if (visible) {
    enqueue(VirtualMessage{hwnd, 0x0018, 1, 0});        // SHOWWINDOW
    enqueue(VirtualMessage{hwnd, 0x001c, 1, 0});        // ACTIVATEAPP
    enqueue(VirtualMessage{hwnd, 0x0006, 1, 0});        // ACTIVATE
    enqueue(VirtualMessage{hwnd, 0x0007, 0, 0});        // SETFOCUS
    enqueue(VirtualMessage{hwnd, 0x000f, 0, 0});        // PAINT
  } else {
    enqueue(VirtualMessage{hwnd, 0x0008, 0, 0});        // KILLFOCUS
    enqueue(VirtualMessage{hwnd, 0x0006, 0, 0});        // ACTIVATE WA_INACTIVE
    enqueue(VirtualMessage{hwnd, 0x001c, 0, 0});        // ACTIVATEAPP off
  }
  std::fprintf(stderr, "checkpoint bg_visibility visible=%d hwnd=0x%llx\n",
               visible ? 1 : 0, (unsigned long long)hwnd);
  return true;
}
bool post_virtual_message(uint64_t hwnd, uint32_t message,
                          uint64_t wparam, uint64_t lparam) {
  if ((message == WM_KEYDOWN || message == WM_KEYUP) && wparam < 256) {
    std::lock_guard<std::mutex> lock(g_mutex);
    g_key_down[wparam] = message == WM_KEYDOWN ? 1 : 0;
    if (message == WM_KEYDOWN) g_key_toggled[wparam] ^= 1;
  }
  if (hwnd) {
    std::lock_guard<std::mutex> lock(g_mutex);
    if (!g_windows.count(hwnd)) return false;
  }
  return enqueue(VirtualMessage{hwnd, message, wparam, lparam});
}

bool post_resize_messages(uint64_t hwnd, uint32_t width, uint32_t height) {
  if (!hwnd) return false;
  { std::lock_guard<std::mutex> lock(g_mutex);
    auto it = g_windows.find(hwnd);
    if (it == g_windows.end()) return false;
    // Resize/fullscreen exposes new area: update region dirty so
    // WM_PAINT synthesizes after WM_SIZE (was: SIZE/DISPLAYCHANGE
    // only, paint_dirty stayed 0, main parked in GetMessage).
    if (it->second.visible) mark_paint_dirty_locked(it->second);
    if (width && height) {
      it->second.width = (int32_t)width;
      it->second.height = (int32_t)height;
    } }
  uint64_t lp = (uint64_t)(uint16_t)width |
                ((uint64_t)(uint16_t)height << 16);
  bool a = enqueue(VirtualMessage{hwnd, WM_SIZE, 0, lp});
  bool b = enqueue(VirtualMessage{hwnd, 0x007e, 32, lp});
  bool p = enqueue(VirtualMessage{hwnd, 0x000f, 0, 0});
  std::fprintf(stderr,
      "checkpoint window_message resize hwnd=0x%llx %ux%u posted=%d\n",
      (unsigned long long)hwnd, width, height, (a && b && p) ? 1 : 0);
  return a && b;
}

void window_thread_exit(uint32_t tid) {
  size_t windows = 0, timers = 0, queued = 0;
  {
    std::lock_guard<std::mutex> lock(g_mutex);
    // Windows owned by the dead thread die with it (Win32 semantics);
    // queued messages for them must not dispatch during teardown.
    std::vector<uint64_t> dead;
    for (auto& kv : g_windows)
      if (kv.second.owner_tid == tid) dead.push_back(kv.first);
    windows = dead.size();
    for (uint64_t h : dead) g_windows.erase(h);
    for (auto it = g_timers.begin(); it != g_timers.end();) {
      bool kill = it->second.owner_tid == tid ||
          std::find(dead.begin(), dead.end(), it->second.hwnd) != dead.end();
      if (kill) { it = g_timers.erase(it); timers++; }
      else ++it;
    }
    auto q = g_queues.find(tid);
    if (q != g_queues.end()) { queued = q->second.size(); g_queues.erase(q); }
    for (auto& kv : g_queues) {
      auto& qq = kv.second;
      qq.erase(std::remove_if(qq.begin(), qq.end(), [&](const VirtualMessage& m) {
        return std::find(dead.begin(), dead.end(), m.hwnd) != dead.end();
      }), qq.end());
    }
    diag_msgq(queue_depth_locked());
    // Fail sent messages waiting on this dead owner: sender parked
    // INFINITE on sm->done with no producer left.
    auto sit = g_sent.find(tid);
    if (sit != g_sent.end()) {
      for (auto& sm : sit->second) { sm->done = true; sm->failed = true; }
      g_sent.erase(sit);
    }
  }
  g_message_cv.notify_all();
  if (windows || timers || queued)
    std::fprintf(stderr,
      "checkpoint pump thread_exit tid=%u windows=%zu timers=%zu queued=%zu\n",
      tid, windows, timers, queued);
}
extern "C" void recomp_dump_pump_summary() { pump_summary_log("fault"); }
void reset_virtual_windows_for_test() {
  std::lock_guard<std::mutex> lock(g_mutex);
  g_classes.clear();
  g_windows.clear();
  g_queues.clear(); g_timers.clear(); ++g_timer_gen;
  g_pump_post=g_pump_get=g_pump_dispatch=g_pump_paint=g_pump_timer=g_pump_post_fail=g_pump_drop=0;
  g_next_window.store(kFirstWindowHandle);
  g_next_atom.store(kFirstClassAtom);
  g_cursor_x = g_cursor_y = g_cursor_show = 0;
  g_capture = g_active = g_foreground = 0; g_clip = false;
  std::memset(g_key_down, 0, sizeof(g_key_down));
  std::memset(g_key_toggled, 0, sizeof(g_key_toggled));
  g_hooks.clear(); g_next_hook = 0x71000000ull;
}

void register_user32_window_shims() {
  register_shim("user32.dll", "RegisterClassExW", s_register_class);
  register_shim("user32.dll", "UnregisterClassW", s_unregister_class);
  register_shim("user32.dll", "CreateWindowExW", s_create_window);
  register_shim("user32.dll", "DestroyWindow", s_destroy_window);
  register_shim("user32.dll", "ShowWindow", s_show_window);
  register_shim("user32.dll", "UpdateWindow", s_update_window);
  register_shim("user32.dll", "IsWindow", s_is_window);
  register_shim("user32.dll", "IsWindowVisible", s_is_visible);
  register_shim("user32.dll", "PostMessageW", s_post_message);
  register_shim("user32.dll", "PostThreadMessageW", s_post_thread_message);
  register_shim("user32.dll", "PeekMessageW", s_peek_message);
  register_shim("user32.dll", "GetMessageW", s_get_message);
  register_shim("user32.dll", "PostQuitMessage", s_post_quit_message);
  register_shim("user32.dll", "TranslateMessage", s_translate_message);
  register_shim("user32.dll", "DispatchMessageW", s_dispatch_message);
  register_shim("user32.dll", "DefWindowProcW", s_def_window_proc);
  register_shim("user32.dll", "InvalidateRect", s_invalidate_rect);
  register_shim("user32.dll", "SetTimer", s_set_timer);
  register_shim("user32.dll", "KillTimer", s_kill_timer);
  register_shim("user32.dll", "BeginPaint", s_begin_paint);
  register_shim("user32.dll", "EndPaint", s_end_paint);
  register_shim("user32.dll", "ValidateRect", s_validate_rect);
  register_shim("user32.dll", "GetUpdateRect", s_get_update_rect);
  register_shim("user32.dll", "WaitMessage", s_wait_message);
  register_shim("user32.dll", "MsgWaitForMultipleObjects", s_msg_wait);
  register_shim("user32.dll", "MsgWaitForMultipleObjectsEx", s_msg_wait);
  register_shim("user32.dll", "SendMessageW", s_send_message);
  register_shim("user32.dll", "GetWindowLongPtrW", s_get_window_long);
  register_shim("user32.dll", "GetWindowLongW", s_get_window_long);
  register_shim("user32.dll", "SetWindowLongPtrW", s_set_window_long);
  register_shim("user32.dll", "SetWindowLongW", s_set_window_long);
  register_shim("user32.dll", "GetWindowRect", s_get_window_rect);
  register_shim("user32.dll", "GetClientRect", s_get_client_rect);
  register_shim("user32.dll", "SetWindowPos", s_set_window_pos);
  register_shim("user32.dll", "ScreenToClient", s_screen_to_client);
  register_shim("user32.dll", "ClientToScreen", s_client_to_screen);
  register_shim("user32.dll", "GetCursorPos", s_get_cursor_pos);
  register_shim("user32.dll", "SetCursorPos", s_set_cursor_pos);
  register_shim("user32.dll", "ClipCursor", s_clip_cursor);
  register_shim("user32.dll", "ShowCursor", s_show_cursor);
  register_shim("user32.dll", "GetAsyncKeyState", s_async_key);
  register_shim("user32.dll", "GetKeyState", s_key_state);
  register_shim("user32.dll", "SystemParametersInfoW", s_system_params);
  register_shim("user32.dll", "EnumDisplaySettingsW", s_enum_display<true>);
  register_shim("user32.dll", "EnumDisplaySettingsA", s_enum_display<false>);
  register_shim("user32.dll", "EnumDisplaySettingsExW", s_enum_display<true>);
  register_shim("user32.dll", "EnumDisplaySettingsExA", s_enum_display<false>);
  register_shim("user32.dll", "EnumDisplayDevicesW", s_enum_display_devices<true>);
  register_shim("user32.dll", "EnumDisplayDevicesA", s_enum_display_devices<false>);
  register_shim("user32.dll", "MonitorFromWindow", s_monitor_from_window);
  register_shim("user32.dll", "MonitorFromPoint", s_monitor_from_point);
  register_shim("user32.dll", "MonitorFromRect", s_monitor_from_rect);
  register_shim("user32.dll", "GetMonitorInfoW", s_get_monitor_info<true>);
  register_shim("user32.dll", "GetMonitorInfoA", s_get_monitor_info<false>);
  register_shim("user32.dll", "EnumDisplayMonitors", s_enum_display_monitors);
  register_shim("user32.dll", "GetSystemMetrics", s_get_system_metrics);
  register_shim("user32.dll", "GetSystemMetricsForDpi", s_get_system_metrics);
  register_shim("user32.dll", "ChangeDisplaySettingsW", s_change_display_settings<true>);
  register_shim("user32.dll", "ChangeDisplaySettingsExW", s_change_display_settings_ex_w);
  register_shim("gdi32.dll", "GetDeviceCaps", s_get_device_caps);
  register_shim("dwmapi.dll", "DwmIsCompositionEnabled", s_dwm_composition);
  register_shim("dwmapi.dll", "DwmFlush", s_dwm_ok);
  register_shim("dwmapi.dll", "DwmEnableComposition", s_dwm_ok);
  register_shim("user32.dll", "AdjustWindowRect", s_adjust_rect);
  register_shim("user32.dll", "SetRect", s_set_rect);
  register_shim("user32.dll", "SetPropW", s_set_prop);
  register_shim("user32.dll", "GetPropW", s_get_prop);
  register_shim("user32.dll", "SetDlgItemTextW", s_set_dlg_text);
  register_shim("user32.dll", "GetDesktopWindow", s_desktop);
  register_shim("user32.dll", "GetForegroundWindow", s_foreground);
  register_shim("user32.dll", "GetActiveWindow", s_active);
  register_shim("user32.dll", "SetActiveWindow", s_set_active);
  register_shim("user32.dll", "GetParent", s_parent);
  register_shim("user32.dll", "GetWindow", s_get_window);
  register_shim("user32.dll", "GetLastActivePopup", s_last_active_popup);
  register_shim("user32.dll", "IsIconic", s_is_iconic);
  register_shim("user32.dll", "IsWindowEnabled", s_is_enabled);
  register_shim("user32.dll", "SetCapture", s_set_capture);
  register_shim("user32.dll", "ReleaseCapture", s_release_capture);
  register_shim("user32.dll", "LoadCursorW", s_load_cursor);
  register_shim("user32.dll", "LoadIconW", s_load_icon);
  register_shim("user32.dll", "MessageBoxW", s_message_box);
  register_shim("user32.dll", "SetWindowsHookExW", s_set_hook);
  register_shim("user32.dll", "UnhookWindowsHookEx", s_unhook);
  register_shim("user32.dll", "CallNextHookEx", s_call_next_hook);
  register_shim("user32.dll", "MapVirtualKeyW", s_map_vk);
  register_shim("user32.dll", "SendInput", s_send_input);
  register_shim("user32.dll", "CallWindowProcW", s_call_window_proc_shim);
  DMC5RT_LOG("dmc5rt", "[user32] virtual windows and message queue registered");
}
}  // namespace dmc5rt
