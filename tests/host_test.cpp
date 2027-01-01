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
  assert(shim_count() >= 30);
  assert(find_shim("kernel32.dll", "NoSuchFn") == nullptr);
  auto qpc = find_shim("kernel32.dll", "QueryPerformanceCounter");
  assert(qpc); ctx.gpr[RCX] = 0x3000; qpc(ctx);
  assert(ctx.gpr[RAX] == 1 && guest_read(ctx, 0x3000, stored) && stored > 0);
  auto va = find_shim("kernel32.dll", "VirtualAlloc");
  assert(va); ctx.gpr[RCX] = 0; ctx.gpr[RDX] = 0x1234; va(ctx);
  assert(ctx.gpr[RAX] >= 0x100000);
  {  // Identity VirtualAlloc (dispatch 966): usable host memory, not bump VA
    GuestCtx id; id.identity_mem = true; id.mem_size = (size_t)(1ull << 48);
    id.bump = 0x150000000ull;
    id.gpr[RCX] = 0; id.gpr[RDX] = 0x23f0; id.gpr[8] = 0x3000; id.gpr[9] = 4; va(id);
    uint64_t base = id.gpr[RAX];
    assert(base && base != 0x150000000ull && (base & 0xffff) == 0);
    for (uint64_t n : {0x40ull, 0x1000ull, 0x80030ull, 0x11000ull}) {
      // 64 KiB allocation granularity, as Windows guarantees
      id.gpr[RCX] = 0; id.gpr[RDX] = n; id.gpr[8] = 0x3000; id.gpr[9] = 4; va(id);
      assert(id.gpr[RAX] && (id.gpr[RAX] & 0xffff) == 0);
      std::memset((void*)(uintptr_t)id.gpr[RAX], 0x5a, (size_t)n);  // all mapped
    }
    guest_write(id, base + 0x28, (uint64_t)0x1122334455667788ull);
    uint64_t back = 0; assert(guest_read(id, base + 0x28, back) && back == 0x1122334455667788ull);
    auto vq = find_shim("kernel32.dll", "VirtualQuery"); assert(vq);
    static uint8_t mbi[48];
    id.gpr[RCX] = base + 0x28; id.gpr[RDX] = (uint64_t)(uintptr_t)mbi; id.gpr[8] = 48; vq(id);
    uint64_t alloc_base = 0; std::memcpy(&alloc_base, mbi + 8, 8);
    uint32_t state = 0; std::memcpy(&state, mbi + 32, 4);
    assert(id.gpr[RAX] == 48 && alloc_base == base && state == 0x1000);
    auto vp = find_shim("kernel32.dll", "VirtualProtect"); assert(vp);
    static uint32_t oldp = 0;
    id.gpr[RCX] = base; id.gpr[RDX] = 0x23f0; id.gpr[8] = 2;
    id.gpr[9] = (uint64_t)(uintptr_t)&oldp; vp(id);
    assert(id.gpr[RAX] == 1 && oldp == 4);
    id.gpr[8] = 4; vp(id); assert(id.gpr[RAX] == 1 && oldp == 2);
    auto vf = find_shim("kernel32.dll", "VirtualFree"); assert(vf);
    id.gpr[RCX] = base; id.gpr[RDX] = 0; id.gpr[8] = 0x8000; vf(id);
    assert(id.gpr[RAX] == 1);
    // Quarantine: released VA stays mapped/readable (teardown UAF
    // rip=0x1424cf394), VirtualQuery reports MEM_FREE.
    uint64_t after = 1; assert(guest_read(id, base + 0x3da0, after));
    id.gpr[RCX] = base; id.gpr[RDX] = (uint64_t)(uintptr_t)mbi; id.gpr[8] = 48; vq(id);
    std::memcpy(&state, mbi + 32, 4); assert(state == 0x10000);
    auto ha = find_shim("kernel32.dll", "HeapAlloc"); assert(ha);
    id.gpr[RCX] = 0x60000; id.gpr[RDX] = 8; id.gpr[8] = 0x100; ha(id);
    assert(id.gpr[RAX]);
    guest_write(id, id.gpr[RAX] + 0x28, (uint64_t)7);
    auto hf = find_shim("kernel32.dll", "HeapFree"); assert(hf);
    uint64_t heap_ptr = id.gpr[RAX];
    id.gpr[8] = heap_ptr; hf(id); assert(id.gpr[RAX] == 1);
    uint64_t hv = 0; assert(guest_read(id, heap_ptr + 0x28, hv) && hv == 7);
    // RW floor: NOACCESS protect / reserve / decommit never make
    // guest VA inaccessible (teardown UAF rip=0x1424cf394).
    id.gpr[RCX] = 0; id.gpr[RDX] = 0x8000; id.gpr[8] = 0x2000; id.gpr[9] = 1; va(id);
    uint64_t res = id.gpr[RAX]; assert(res);
    guest_write(id, res + 0x3da0, (uint64_t)9);
    id.gpr[RCX] = res; id.gpr[RDX] = 0x8000; id.gpr[8] = 1;
    id.gpr[9] = (uint64_t)(uintptr_t)&oldp; vp(id); assert(id.gpr[RAX] == 1);
    uint64_t rv = 0; assert(guest_read(id, res + 0x3da0, rv) && rv == 9);
    id.gpr[RCX] = res; id.gpr[RDX] = 0x8000; id.gpr[8] = 0x4000; vf(id);
    assert(id.gpr[RAX] == 1);
    assert(guest_read(id, res + 0x3da0, rv));  // decommit: mapped, zeroed
  }
  assert(dx11_init(nullptr));
  dx11_present(); dx11_present();
  assert(dx11_present_count() == 2);

  // M2 batch2: stack, eflags, ymm, dispatch, crt, sync
  ctx.gpr[RSP] = 0x8000; assert(guest_push64(ctx, 0xdeadbeef));
  uint64_t popped = 0; assert(guest_pop64(ctx, popped) && popped == 0xdeadbeef);
  set_eflags_add(ctx, 0xffffffffffffffffull, 1); assert(ctx.eflags & 0x41);
  set_eflags_logic(ctx, 0); assert(ctx.eflags & 0x40);
  ctx.ymm[1][0] = 7; xmm_movaps(ctx, 2, 1); assert(ctx.ymm[2][0] == 7);
  ctx.ymm[2][20] = 9; ymm_zeroupper(ctx, 2); assert(ctx.ymm[2][20] == 0);
  register_guest_fn(0x4492134, lifted_sum);
  assert(find_guest_fn(0x4492134) && guest_fn_count() == 1);
  auto mc = find_shim("vcruntime140.dll", "memcpy"); assert(mc);
  guest_write(ctx, 0x4000, (uint64_t)0x1122334455667788ull);
  ctx.gpr[RCX] = 0x4100; ctx.gpr[RDX] = 0x4000; ctx.gpr[8] = 8; mc(ctx);
  assert(guest_read(ctx, 0x4100, stored) && stored == 0x1122334455667788ull);
  auto ce = find_shim("kernel32.dll", "CreateEventW"); assert(ce);
  ctx.gpr[RCX] = 0; ctx.gpr[RDX] = 1; ctx.gpr[8] = 0; ce(ctx);
  uint64_t ev = ctx.gpr[RAX]; assert(ev);
  auto ws = find_shim("kernel32.dll", "WaitForSingleObject"); assert(ws);
  ctx.gpr[RCX] = ev; ctx.gpr[RDX] = 1; ws(ctx); assert(ctx.gpr[RAX] == 0x102);
  auto se = find_shim("kernel32.dll", "SetEvent"); assert(se);
  ctx.gpr[RCX] = ev; se(ctx); assert(ctx.gpr[RAX] == 1);
  ctx.gpr[RCX] = ev; ctx.gpr[RDX] = 1000; ws(ctx); assert(ctx.gpr[RAX] == 0);
  // Manual-reset events stay signaled until ResetEvent.
  ctx.gpr[RCX] = ev; ctx.gpr[RDX] = 1000; ws(ctx); assert(ctx.gpr[RAX] == 0);
  auto re = find_shim("kernel32.dll", "ResetEvent"); assert(re);
  ctx.gpr[RCX] = ev; re(ctx);
  ctx.gpr[RCX] = ev; ctx.gpr[RDX] = 1; ws(ctx); assert(ctx.gpr[RAX] == 0x102);

  // Auto-reset events release one waiter and then clear their signal.
  ctx.gpr[RCX] = 0; ctx.gpr[RDX] = 0; ctx.gpr[8] = 0; ce(ctx);
  uint64_t auto_ev = ctx.gpr[RAX]; assert(auto_ev);
  ctx.gpr[RCX] = auto_ev; se(ctx);
  ctx.gpr[RCX] = auto_ev; ctx.gpr[RDX] = 1000; ws(ctx); assert(ctx.gpr[RAX] == 0);
  ctx.gpr[RCX] = auto_ev; ctx.gpr[RDX] = 1; ws(ctx); assert(ctx.gpr[RAX] == 0x102);
  auto srw = find_shim("kernel32.dll", "AcquireSRWLockExclusive"); assert(srw);
  ctx.gpr[RCX] = 0x5000; srw(ctx);
  auto srwr = find_shim("kernel32.dll", "ReleaseSRWLockExclusive"); assert(srwr);
  ctx.gpr[RCX] = 0x5000; srwr(ctx);
  dx11_shutdown();
  guest_shutdown(ctx);
  std::puts("[m2-host-test] lifted fn + crt/sync shims + stack/ymm/dispatch + dx11 OK");
  return 0;
}
