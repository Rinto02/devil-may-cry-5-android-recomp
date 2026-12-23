#include "dmc5rt/guest.h"
#include "dmc5rt/win32_shim.h"
#include <cassert>
int main() {
  dmc5rt::GuestCtx ctx;
  assert(dmc5rt::guest_init(ctx, 1 << 20));
  ctx.mem[0] = 0x42;
  assert(ctx.mem[0] == 0x42);
  dmc5rt::register_win32_shims();
  assert(dmc5rt::find_shim("kernel32.dll", "NoSuchFn") == nullptr);
  dmc5rt::guest_shutdown(ctx);
  return 0;
}
