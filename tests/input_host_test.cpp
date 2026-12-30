#include "dmc5rt/guest.h"
#include "dmc5rt/input.h"
#include "dmc5rt/win32_shim.h"
#include "dmc5rt/window.h"
#include <cassert>
#include <cmath>
#include <cstdio>

using namespace dmc5rt;
int main() {
  GuestCtx c;
  assert(guest_init(c, 1 << 16));
  register_win32_shims();
  reset_virtual_windows_for_test();

  PadState state;
  state.buttons = 0x25;
  state.lx = -0.75f;
  state.ry = 0.5f;
  input_set_pad_state(state);
  PadState read = pad_state();
  assert(read.buttons == 0x25 && read.lx == -0.75f && read.ry == 0.5f);

  PadState keys;
  keys.buttons = PAD_A | PAD_DPAD_LEFT;
  keys.ly = 0.9f;
  assert(pad_keys(keys) == ((1u << 0) | (1u << 2) | (1u << 4)));
  assert(pad_keys(PadState{}) == 0);

  // Input can target the thread queue before a window exists.
  assert(input_post_key(0, 0x41, true, 2));
  c.gpr[RCX] = 0x1000;
  c.gpr[RDX] = 0;
  c.gpr[8] = 0;
  c.gpr[9] = 0;
  auto peek = find_shim("user32.dll", "PeekMessageW");
  assert(peek);
  c.gpr[RSP] = 0x2000;
  assert(guest_write(c, 0x2028, uint64_t{PM_REMOVE}));
  peek(c);
  assert(c.gpr[RAX] == 1);
  uint32_t msg = 0;
  uint64_t wp = 0, lp = 0;
  assert(guest_read(c, 0x1008, msg) && msg == WM_KEYDOWN);
  assert(guest_read(c, 0x1010, wp) && wp == 0x41);
  assert(guest_read(c, 0x1018, lp) && lp == 2);

  assert(input_post_pointer(0, -12, 34, 1));
  peek(c);
  assert(c.gpr[RAX] == 1);
  assert(guest_read(c, 0x1008, msg) && msg == WM_MOUSEMOVE);
  assert(guest_read(c, 0x1018, lp));
  assert(static_cast<uint32_t>(lp) == 0x0022fff4u);

  assert(input_post_mouse_button(0, 1, 10, 20, true));
  peek(c);
  assert(c.gpr[RAX] == 1);
  assert(guest_read(c, 0x1008, msg) && msg == WM_LBUTTONDOWN);
  assert(!input_post_mouse_button(0, 4, 0, 0, true));

  // Sanitize: clamp, NaN->0, dead zone.
  PadState wild; wild.buttons = 0x1FFFF; wild.lx = 2.0f; wild.ly = NAN;
  wild.rx = 0.05f; wild.ry = -3.0f;
  input_set_pad_state(wild); read = pad_state();
  assert(read.buttons == 0xFFFF && read.lx == 1.0f && read.ly == 0.0f &&
         read.rx == 0.0f && read.ry == -1.0f);
  // Touch merges with physical; physical axes win.
  PadState touch; touch.buttons = PAD_A | PAD_RT; touch.lx = -0.5f;
  input_set_touch_pad_state(touch); read = pad_state();
  assert((read.buttons & PAD_A) && (read.buttons & PAD_RT));
  assert(read.lx == 1.0f);
  input_clear(); read = pad_state();
  assert(read.buttons == 0 && read.lx == 0.0f);
  input_set_touch_pad_state(touch); read = pad_state();
  assert(read.lx == -0.5f);
  // Remap: swap A/B, unbind RT; invalid maps rejected whole.
  uint32_t map[16];
  for (int i = 0; i < 16; ++i) map[i] = 1u << i;
  map[2] = PAD_A; map[3] = PAD_B; map[5] = 0;
  assert(input_set_remap(map));
  read = pad_state();
  assert((read.buttons & PAD_B) && !(read.buttons & PAD_A) &&
         !(read.buttons & PAD_RT));
  uint32_t bad[16]; for (int i = 0; i < 16; ++i) bad[i] = 1u << i;
  bad[0] = PAD_A;  // duplicate destination
  assert(!input_set_remap(bad));
  bad[0] = PAD_Y | PAD_X;  // multi-bit destination
  assert(!input_set_remap(bad));
  assert(!input_set_remap(nullptr));
  read = pad_state();  // previous map kept
  assert((read.buttons & PAD_B) && !(read.buttons & PAD_RT));
  input_reset_remap(); read = pad_state();
  assert((read.buttons & PAD_A) && (read.buttons & PAD_RT));
  // Touch zones: diamond, shoulders, d-pad, dead center, out of range.
  assert(touch_zone_button(0.89f, 0.65f) == PAD_Y);
  assert(touch_zone_button(0.81f, 0.78f) == PAD_X);
  assert(touch_zone_button(0.96f, 0.78f) == PAD_B);
  assert(touch_zone_button(0.89f, 0.91f) == PAD_A);
  assert(touch_zone_button(0.07f, 0.08f) == PAD_LT);
  assert(touch_zone_button(0.93f, 0.08f) == PAD_RT);
  assert(touch_zone_button(0.11f, 0.69f) == PAD_DPAD_UP);
  assert(touch_zone_button(0.50f, 0.50f) == 0);
  assert(touch_zone_button(-0.1f, 0.5f) == 0);
  assert(touch_zone_button(NAN, 0.5f) == 0);
  input_clear();
  read = pad_state();
  assert(read.buttons == 0 && read.lx == 0.0f && read.ry == 0.0f);
  guest_shutdown(c);
  std::puts("[input-host-test] pad state and platform key/pointer injection OK");
  return 0;
}
