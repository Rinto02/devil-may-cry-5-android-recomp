#include "dmc5rt/input.h"
#include "dmc5rt/window.h"
#include "dmc5rt/raw_input.h"
#include <mutex>

namespace dmc5rt {
namespace {
std::mutex g_input_mutex;
PadState g_pad_state;
uint64_t pack_xy(int32_t x, int32_t y) {
  const uint32_t packed = (static_cast<uint32_t>(static_cast<uint16_t>(x)) |
      (static_cast<uint32_t>(static_cast<uint16_t>(y)) << 16));
  return packed;
}
}  // namespace

PadState pad_state() {
  std::lock_guard<std::mutex> lock(g_input_mutex);
  return g_pad_state;
}
void input_set_pad_state(const PadState& state) {
  std::lock_guard<std::mutex> lock(g_input_mutex);
  g_pad_state = state;
}
void input_clear() {
  std::lock_guard<std::mutex> lock(g_input_mutex);
  g_pad_state = {};
}
bool input_post_key(uint64_t hwnd, uint32_t virtual_key, bool down,
                    uint16_t repeat_count) {
  const uint64_t repeat = repeat_count ? repeat_count : 1;
  const bool posted=post_virtual_message(hwnd, down ? WM_KEYDOWN : WM_KEYUP,
                                         virtual_key, repeat);
  raw_input_emit_keyboard(hwnd,static_cast<uint16_t>(virtual_key),
                          static_cast<uint16_t>(virtual_key),down,
                          static_cast<uint16_t>(repeat));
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
