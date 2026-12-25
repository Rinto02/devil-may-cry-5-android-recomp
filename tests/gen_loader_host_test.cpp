#include "dmc5rt/gen_loader.h"
#include <cassert>
#include <cstdio>
using namespace dmc5rt;
static void fn_add(GuestCtx& c) { c.gpr[RAX] = c.gpr[RCX] + c.gpr[RDX]; set_eflags_add(c, c.gpr[RCX], c.gpr[RDX]); }
static void fn_mem(GuestCtx& c) { uint64_t v=0; guest_read(c, c.gpr[RCX], v); guest_write(c, c.gpr[RCX]+8, v*2); c.gpr[RAX]=v*2; }
int main() {
  gen_clear();
  assert(gen_register(0x1000, fn_add));
  assert(!gen_register(0x1000, fn_add));  // duplicate rejected
  assert(!gen_register(0x2000, nullptr));
  assert(gen_register(0x2000, fn_mem));
  assert(gen_count() == 2);
  GuestCtx c; c.image_base = 0x140000000ULL;
  assert(guest_init(c, 1 << 20));
  c.gpr[RCX] = 40; c.gpr[RDX] = 2;
  assert(gen_dispatch(c, 0x140001000ULL));  // VA form
  assert(c.gpr[RAX] == 42 && c.rip == 0x1000);
  guest_write(c, 0x4000, (uint64_t)21);
  c.gpr[RCX] = 0x4000;
  assert(gen_dispatch(c, 0x2000));  // RVA form
  uint64_t out = 0; guest_read(c, 0x4008, out); assert(out == 42);
  assert(!gen_dispatch(c, 0x9999));  // honest unresolved
  assert(gen_unresolved_count() == 1);
  guest_shutdown(c);
  std::printf("[gen-loader-host-test] registry/dispatch/unresolved OK\n");
  return 0;
}
