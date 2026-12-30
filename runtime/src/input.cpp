#include "dmc5rt/input.h"
#include "dmc5rt/window.h"
#include "dmc5rt/raw_input.h"
#include <cmath>
#include <cstdio>
#include <dlfcn.h>
#include <mutex>

namespace dmc5rt {
namespace {
std::mutex g_input_mutex;
PadState g_physical, g_touch;
uint32_t g_remap[16] = {PAD_Y,PAD_X,PAD_B,PAD_A,PAD_RB,PAD_RT,PAD_LB,PAD_LT,
    PAD_DPAD_UP,PAD_DPAD_DOWN,PAD_DPAD_LEFT,PAD_DPAD_RIGHT,
    PAD_START,PAD_SELECT,PAD_L3,PAD_R3};
float sanitize_axis(float v) {
  if (std::isnan(v)) return 0.0f;
  if (v > 1.0f) v = 1.0f;
  if (v < -1.0f) v = -1.0f;
  return std::fabs(v) < 0.12f ? 0.0f : v;
}
PadState sanitize(PadState s) {
  s.buttons &= 0xFFFFu;
  s.lx = sanitize_axis(s.lx); s.ly = sanitize_axis(s.ly);
  s.rx = sanitize_axis(s.rx); s.ry = sanitize_axis(s.ry);
  return s;
}
uint64_t pack_xy(int32_t x, int32_t y) {
  return (static_cast<uint32_t>(static_cast<uint16_t>(x)) |
      (static_cast<uint32_t>(static_cast<uint16_t>(y)) << 16));
}
}  // namespace

PadState pad_state() {
  std::lock_guard<std::mutex> lock(g_input_mutex);
  PadState out;
  uint32_t merged = g_physical.buttons | g_touch.buttons;
  for (int i = 0; i < 16; ++i)
    if (merged & (1u << i)) out.buttons |= g_remap[i];
  out.lx = g_physical.lx != 0 ? g_physical.lx : g_touch.lx;
  out.ly = g_physical.ly != 0 ? g_physical.ly : g_touch.ly;
  out.rx = g_physical.rx != 0 ? g_physical.rx : g_touch.rx;
  out.ry = g_physical.ry != 0 ? g_physical.ry : g_touch.ry;
  return out;
}
PadState app_pad_state() {
  using Fn = PadState (*)();
  static const Fn shell = [] {
    Fn f = nullptr;
    if (void* h = dlopen("libdmc5recomp_shell.so", RTLD_NOW | RTLD_NOLOAD))
      f = reinterpret_cast<Fn>(dlsym(h, "_ZN6dmc5rt9pad_stateEv"));
    std::fprintf(stderr, "checkpoint input_bridge app_pad=%s\n",
                 f ? "found" : "missing");
    return f;
  }();
  return shell ? shell() : pad_state();
}
void input_set_pad_state(const PadState& state) {
  std::lock_guard<std::mutex> lock(g_input_mutex);
  g_physical = sanitize(state);
}
void input_set_touch_pad_state(const PadState& state) {
  std::lock_guard<std::mutex> lock(g_input_mutex);
  g_touch = sanitize(state);
}
void input_clear() {
  std::lock_guard<std::mutex> lock(g_input_mutex);
  g_physical = {}; g_touch = {};
}
XInputGamepad xinput_from_pad(const PadState& s) {
  // PadButton bit -> XINPUT_GAMEPAD_* mask (triggers are analog).
  static const struct { uint32_t pad; uint16_t xi; } map[] = {
      {PAD_DPAD_UP, 0x0001}, {PAD_DPAD_DOWN, 0x0002}, {PAD_DPAD_LEFT, 0x0004},
      {PAD_DPAD_RIGHT, 0x0008}, {PAD_START, 0x0010}, {PAD_SELECT, 0x0020},
      {PAD_L3, 0x0040}, {PAD_R3, 0x0080}, {PAD_LB, 0x0100}, {PAD_RB, 0x0200},
      {PAD_A, 0x1000}, {PAD_B, 0x2000}, {PAD_X, 0x4000}, {PAD_Y, 0x8000}};
  XInputGamepad out{};
  for (const auto& m : map)
    if (s.buttons & m.pad) out.buttons |= m.xi;
  out.lt = (s.buttons & PAD_LT) ? 255 : 0;
  out.rt = (s.buttons & PAD_RT) ? 255 : 0;
  auto axis = [](float v) { return static_cast<int16_t>(v * 32767.0f); };
  out.lx = axis(s.lx); out.ly = axis(s.ly);
  out.rx = axis(s.rx); out.ry = axis(s.ry);
  return out;
}
uint32_t pad_keys(const PadState& s) {
  uint32_t k = 0;
  if ((s.buttons & PAD_DPAD_UP) || s.ly > 0.5f) k |= 1u << 0;
  if ((s.buttons & PAD_DPAD_DOWN) || s.ly < -0.5f) k |= 1u << 1;
  if ((s.buttons & PAD_DPAD_LEFT) || s.lx < -0.5f) k |= 1u << 2;
  if ((s.buttons & PAD_DPAD_RIGHT) || s.lx > 0.5f) k |= 1u << 3;
  if (s.buttons & PAD_A) k |= 1u << 4;
  if (s.buttons & (PAD_B | PAD_START)) k |= 1u << 5;
  return k;
}
bool input_set_remap(const uint32_t map[16]) {
  if (!map) return false;
  uint32_t used = 0;
  for (int i = 0; i < 16; ++i) {
    uint32_t d = map[i];
    if (d == 0) continue;
    if (d & ~0xFFFFu) return false;
    if (d & (d - 1)) return false;        // single bit only
    if (used & d) return false;           // no duplicate destination
    used |= d;
  }
  std::lock_guard<std::mutex> lock(g_input_mutex);
  for (int i = 0; i < 16; ++i) g_remap[i] = map[i];
  return true;
}
void input_reset_remap() {
  std::lock_guard<std::mutex> lock(g_input_mutex);
  for (int i = 0; i < 16; ++i) g_remap[i] = 1u << i;
}
uint32_t touch_zone_button(float nx, float ny) {
  if (std::isnan(nx) || std::isnan(ny) || nx < 0 || nx > 1 ||
      ny < 0 || ny > 1) return 0;
  struct Zone { float x0, y0, x1, y1; uint32_t bit; };
  static const Zone zones[] = {
    {0.00f,0.00f,0.14f,0.16f,PAD_LT}, {0.15f,0.00f,0.29f,0.16f,PAD_LB},
    {0.71f,0.00f,0.85f,0.16f,PAD_RB}, {0.86f,0.00f,1.00f,0.16f,PAD_RT},
    // D-pad cross, bottom-left.
    {0.07f,0.62f,0.15f,0.76f,PAD_DPAD_UP},
    {0.07f,0.86f,0.15f,1.00f,PAD_DPAD_DOWN},
    {0.00f,0.75f,0.07f,0.87f,PAD_DPAD_LEFT},
    {0.15f,0.75f,0.22f,0.87f,PAD_DPAD_RIGHT},
    // Face diamond, bottom-right: Y top, X left, B right, A bottom.
    {0.85f,0.58f,0.93f,0.72f,PAD_Y},
    {0.77f,0.71f,0.85f,0.85f,PAD_X},
    {0.93f,0.71f,1.00f,0.85f,PAD_B},
    {0.85f,0.84f,0.93f,0.98f,PAD_A},
  };
  for (const auto& z : zones)
    if (nx >= z.x0 && nx < z.x1 && ny >= z.y0 && ny < z.y1) return z.bit;
  return 0;
}
bool input_post_key(uint64_t hwnd, uint32_t virtual_key, bool down,
                    uint16_t repeat_count) {
  const uint64_t repeat = repeat_count ? repeat_count : 1;
  const bool posted=post_virtual_message(hwnd, down ? WM_KEYDOWN : WM_KEYUP,
                                         virtual_key, repeat);
  // RAWKEYBOARD MakeCode is a scan code, not the VK: Enter/Esc/arrows
  // with VK-as-scancode read as unrelated keys to a raw-input game.
  uint16_t make = static_cast<uint16_t>(virtual_key), flags = 0;
  switch (virtual_key) {
    case 0x0D: make = 0x1C; break;                 // Enter
    case 0x1B: make = 0x01; break;                 // Esc
    case 0x26: make = 0x48; flags = 2; break;      // Up (E0)
    case 0x28: make = 0x50; flags = 2; break;      // Down
    case 0x25: make = 0x4B; flags = 2; break;      // Left
    case 0x27: make = 0x4D; flags = 2; break;      // Right
    case 0x20: make = 0x39; break;                 // Space
    default: break;
  }
  raw_input_emit_keyboard(hwnd,static_cast<uint16_t>(virtual_key),
                          make,down,static_cast<uint16_t>(repeat),flags);
  return posted;
}
bool input_post_pointer(uint64_t hwnd, int32_t x, int32_t y,
                        uint32_t buttons) {
  const bool posted=post_virtual_message(hwnd, WM_MOUSEMOVE, buttons, pack_xy(x, y));
  raw_input_emit_mouse(hwnd,x,y,0,0,buttons);
  return posted;
}
bool input_post_mouse_button(uint64_t hwnd, uint32_t button,
                             int32_t x, int32_t y, bool down) {
  uint32_t message = 0;
  switch (button) {
    case 1: message = down ? WM_LBUTTONDOWN : WM_LBUTTONUP; break;
    case 2: message = down ? WM_RBUTTONDOWN : WM_RBUTTONUP; break;
    case 3: message = down ? WM_MBUTTONDOWN : WM_MBUTTONUP; break;
    default: return false;
  }
  const bool posted=post_virtual_message(hwnd, message, 0, pack_xy(x, y));
  const uint16_t flags=button==1?(down?0x0001:0x0002):
                       button==2?(down?0x0004:0x0008):(down?0x0010:0x0020);
  raw_input_emit_mouse(hwnd,x,y,flags,0,0);
  return posted;
}
}  // namespace dmc5rt
