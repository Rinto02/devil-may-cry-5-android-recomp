#include "dmc5rt/guest.h"
#include "dmc5rt/input.h"
#include "dmc5rt/win32_shim.h"
#include "dmc5rt/window.h"
#include <cassert>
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

  input_clear();
  read = pad_state();
  assert(read.buttons == 0 && read.lx == 0.0f && read.ry == 0.0f);
  guest_shutdown(c);
  std::puts("[input-host-test] pad state and platform key/pointer injection OK");
  return 0;
}
