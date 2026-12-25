#include "dmc5rt/window.h"
#include "dmc5rt/log.h"
#include <algorithm>
#include <atomic>
#include <condition_variable>
#include <cctype>
#include <cstddef>
#include <cstdint>
#include <iterator>
#include <deque>
#include <mutex>
#include <string>
#include <unordered_map>
#include <utility>

namespace dmc5rt {
namespace {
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
std::deque<VirtualMessage> g_messages;
std::atomic<uint64_t> g_next_window{kFirstWindowHandle};
std::atomic<uint16_t> g_next_atom{kFirstClassAtom};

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
  if (hwnd && m.hwnd != hwnd) return false;
  if (min_msg || max_msg) {
    if (m.message < min_msg || m.message > max_msg) return false;
  }
  return true;
}
bool take_message(VirtualMessage& out, uint64_t hwnd, uint32_t min_msg,
                  uint32_t max_msg, bool remove) {
  auto it = std::find_if(g_messages.begin(), g_messages.end(),
      [&](const VirtualMessage& m) { return matches(m, hwnd, min_msg, max_msg); });
  if (it == g_messages.end()) return false;
  out = *it;
  if (remove) g_messages.erase(it);
  return true;
}
uint64_t call_window_proc(GuestCtx& c, uint64_t proc, const VirtualMessage& m) {
  if (!proc) return 0;
  const uint64_t rva = proc >= c.image_base && c.image_base
      ? proc - c.image_base : proc;
  GuestFn fn = find_guest_fn(rva);
  if (!fn) {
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
void enqueue(const VirtualMessage& m) {
  {
    std::lock_guard<std::mutex> lock(g_mutex);
    g_messages.push_back(m);
  }
  g_message_cv.notify_all();
}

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
  if (!stack_arg(c, 0x28, x) || !stack_arg(c, 0x30, y) ||
      !stack_arg(c, 0x38, width) || !stack_arg(c, 0x40, height) ||
      !stack_arg(c, 0x48, parent) || !stack_arg(c, 0x50, menu) ||
      !stack_arg(c, 0x58, instance)) {
    c.gpr[RAX] = 0;
    return;
  }
  const std::string class_name = fold(utf8_ascii(c, c.gpr[RDX]));
  const std::string title = utf8_ascii(c, c.gpr[8]);
  std::lock_guard<std::mutex> lock(g_mutex);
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
  g_windows.emplace(handle, std::move(w));
  c.gpr[RAX] = handle;
}
void s_destroy_window(GuestCtx& c) {
  const uint64_t handle = c.gpr[RCX];
  uint64_t proc = 0;
  {
    std::lock_guard<std::mutex> lock(g_mutex);
    auto it = g_windows.find(handle);
    if (it == g_windows.end()) { c.gpr[RAX] = 0; return; }
    proc = it->second.wndproc;
  }
  call_window_proc(c, proc, VirtualMessage{handle, WM_DESTROY});
  call_window_proc(c, proc, VirtualMessage{handle, WM_NCDESTROY});
  {
    std::lock_guard<std::mutex> lock(g_mutex);
    g_windows.erase(handle);
  }
  c.gpr[RAX] = 1;
}
void s_show_window(GuestCtx& c) {
  std::lock_guard<std::mutex> lock(g_mutex);
  auto it = g_windows.find(c.gpr[RCX]);
  if (it == g_windows.end()) { c.gpr[RAX] = 0; return; }
  const bool was_visible = it->second.visible;
  const int32_t command = static_cast<int32_t>(c.gpr[RDX]);
  it->second.visible = command != 0;
  c.gpr[RAX] = was_visible ? 1 : 0;
}
void s_update_window(GuestCtx& c) {
  std::lock_guard<std::mutex> lock(g_mutex);
  c.gpr[RAX] = g_windows.count(c.gpr[RCX]) ? 1 : 0;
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
  {
    std::lock_guard<std::mutex> lock(g_mutex);
    if (hwnd && !g_windows.count(hwnd)) { c.gpr[RAX] = 0; return; }
  }
  enqueue(VirtualMessage{hwnd, static_cast<uint32_t>(c.gpr[RDX]),
                         c.gpr[8], c.gpr[9]});
  c.gpr[RAX] = 1;
}
void s_post_thread_message(GuestCtx& c) {
  enqueue(VirtualMessage{0, static_cast<uint32_t>(c.gpr[RDX]), c.gpr[8], c.gpr[9]});
  c.gpr[RAX] = 1;
}
void s_peek_message(GuestCtx& c) {
  uint64_t flags = 0;
  if (!stack_arg(c, 0x28, flags)) { c.gpr[RAX] = 0; return; }
  const uint64_t min_value = c.gpr[8];
  const uint64_t max_value = c.gpr[9];
  VirtualMessage message;
  std::lock_guard<std::mutex> lock(g_mutex);
  if (!take_message(message, c.gpr[RDX], static_cast<uint32_t>(min_value),
                    static_cast<uint32_t>(max_value), (flags & PM_REMOVE) != 0)) {
    c.gpr[RAX] = 0;
    return;
  }
  c.gpr[RAX] = write_message(c, c.gpr[RCX], message) ? 1 : 0;
}
void s_get_message(GuestCtx& c) {
  const uint64_t min_value = c.gpr[8];
  const uint64_t max_value = c.gpr[9];
  VirtualMessage message;
  {
    std::unique_lock<std::mutex> lock(g_mutex);
    g_message_cv.wait(lock, [&] {
      return std::any_of(g_messages.begin(), g_messages.end(),
          [&](const VirtualMessage& m) {
            return matches(m, c.gpr[RDX], static_cast<uint32_t>(min_value),
                           static_cast<uint32_t>(max_value));
          });
    });
    take_message(message, c.gpr[RDX], static_cast<uint32_t>(min_value),
                 static_cast<uint32_t>(max_value), true);
  }
  if (!write_message(c, c.gpr[RCX], message)) {
    c.gpr[RAX] = static_cast<uint64_t>(-1);
  } else {
    c.gpr[RAX] = message.message == WM_QUIT ? 0 : 1;
  }
}
void s_post_quit_message(GuestCtx& c) {
  enqueue(VirtualMessage{0, WM_QUIT, c.gpr[RCX], 0});
  c.gpr[RAX] = 0;
}
void s_translate_message(GuestCtx& c) { c.gpr[RAX] = 1; }
void s_dispatch_message(GuestCtx& c) {
  VirtualMessage message;
  if (!read_message(c, c.gpr[RCX], message)) { c.gpr[RAX] = 0; return; }
  uint64_t proc = 0;
  {
    std::lock_guard<std::mutex> lock(g_mutex);
    auto it = g_windows.find(message.hwnd);
    if (it != g_windows.end()) proc = it->second.wndproc;
  }
  c.gpr[RAX] = call_window_proc(c, proc, message);
}
void s_def_window_proc(GuestCtx& c) { c.gpr[RAX] = 0; }
void s_send_message(GuestCtx& c) {
  uint64_t proc = 0;
  {
    std::lock_guard<std::mutex> lock(g_mutex);
    auto it = g_windows.find(c.gpr[RCX]);
    if (it != g_windows.end()) proc = it->second.wndproc;
  }
  c.gpr[RAX] = call_window_proc(c, proc, VirtualMessage{
      c.gpr[RCX], static_cast<uint32_t>(c.gpr[RDX]), c.gpr[8], c.gpr[9]});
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
  c.gpr[RAX] = write_rect(c, c.gpr[RDX], 0, 0, w.width, w.height) ? 1 : 0;
}
void s_set_window_pos(GuestCtx& c) {
  uint64_t width = 0, height = 0, flags = 0;
  if (!stack_arg(c, 0x28, width) || !stack_arg(c, 0x30, height) ||
      !stack_arg(c, 0x38, flags)) {
    c.gpr[RAX] = 0; return;
  }
  const int32_t x = static_cast<int32_t>(c.gpr[8]);
  const int32_t y = static_cast<int32_t>(c.gpr[9]);
  std::lock_guard<std::mutex> lock(g_mutex);
  auto it = g_windows.find(c.gpr[RCX]);
  if (it == g_windows.end()) { c.gpr[RAX] = 0; return; }
  auto& w = it->second;
  if (!(flags & 0x0002u)) { w.x = x; w.y = y; }  // SWP_NOMOVE
  if (!(flags & 0x0001u)) {  // SWP_NOSIZE
    w.width = static_cast<int32_t>(width);
    w.height = static_cast<int32_t>(height);
  }
  c.gpr[RAX] = 1;
}
}  // namespace

bool post_virtual_message(uint64_t hwnd, uint32_t message,
                          uint64_t wparam, uint64_t lparam) {
  if (hwnd) {
    std::lock_guard<std::mutex> lock(g_mutex);
    if (!g_windows.count(hwnd)) return false;
  }
  enqueue(VirtualMessage{hwnd, message, wparam, lparam});
  return true;
}

void reset_virtual_windows_for_test() {
  std::lock_guard<std::mutex> lock(g_mutex);
  g_classes.clear();
  g_windows.clear();
  g_messages.clear();
  g_next_window.store(kFirstWindowHandle);
  g_next_atom.store(kFirstClassAtom);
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
  register_shim("user32.dll", "SendMessageW", s_send_message);
  register_shim("user32.dll", "GetWindowLongPtrW", s_get_window_long);
  register_shim("user32.dll", "GetWindowLongW", s_get_window_long);
  register_shim("user32.dll", "SetWindowLongPtrW", s_set_window_long);
  register_shim("user32.dll", "SetWindowLongW", s_set_window_long);
  register_shim("user32.dll", "GetWindowRect", s_get_window_rect);
  register_shim("user32.dll", "GetClientRect", s_get_client_rect);
  register_shim("user32.dll", "SetWindowPos", s_set_window_pos);
  DMC5RT_LOG("dmc5rt", "[user32] virtual windows and message queue registered");
}
}  // namespace dmc5rt
