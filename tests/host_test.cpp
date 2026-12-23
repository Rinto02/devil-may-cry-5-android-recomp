#include "dmc5rt/guest.h"
#include "dmc5rt/win32_shim.h"
#include "dmc5rt/dx11_vulkan.h"
#include <cassert>
#include <cstdio>
// Synthetic "lifted" function in pcrecomp output style: guest regs/mem,
// no host pointers. Computes sum 1..rcx, stores to [rdx], returns rax.
static void lifted_sum(dmc5rt::GuestCtx& c) {
  using namespace dmc5rt;
  uint64_t n = c.gpr[RCX], acc = 0;
  for (uint64_t i = 1; i <= n; i++) { acc += i; set_eflags_sub(c, n, i); }
  assert(guest_write(c, c.gpr[RDX], acc));
  c.gpr[RAX] = acc;
}
int main() {
  using namespace dmc5rt;
  GuestCtx ctx;
  assert(guest_init(ctx, 4 << 20));
  ctx.gpr[RCX] = 100; ctx.gpr[RDX] = 0x2000;
  lifted_sum(ctx);
  uint64_t stored = 0;
  assert(guest_read(ctx, 0x2000, stored) && stored == 5050 && ctx.gpr[RAX] == 5050);
  assert(!guest_read(ctx, ctx.mem_size, stored));  // OOB rejected
  register_win32_shims();
  assert(shim_count() >= 9);
  assert(find_shim("kernel32.dll", "NoSuchFn") == nullptr);
  auto qpc = find_shim("kernel32.dll", "QueryPerformanceCounter");
  assert(qpc); ctx.gpr[RCX] = 0x3000; qpc(ctx);
  assert(ctx.gpr[RAX] == 1 && guest_read(ctx, 0x3000, stored) && stored > 0);
  auto va = find_shim("kernel32.dll", "VirtualAlloc");
  assert(va); ctx.gpr[RCX] = 0; ctx.gpr[RDX] = 0x1234; va(ctx);
  assert(ctx.gpr[RAX] >= 0x100000);
  assert(dx11_init(nullptr));
  dx11_present(); dx11_present();
  assert(dx11_present_count() == 2);
  dx11_shutdown();
  guest_shutdown(ctx);
  std::puts("[m2-host-test] lifted fn + shims + dx11 present OK");
  return 0;
}
