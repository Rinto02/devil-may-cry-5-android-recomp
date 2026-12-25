#include "dmc5rt/guest.h"
#include <cassert>
#include <cstdio>
// Phase B synthetic differential: hand-lifted-style functions (guest regs,
// eflags, guest memory) vs plain reference semantics. No game code; this
// validates the lift *contract*, not pcrecomp output on the real exe.

// Reference: int64 clamp_add(a,b,lo,hi) = min(max(a+b,lo),hi), store to [out]
static int64_t ref_clamp_add(int64_t a, int64_t b, int64_t lo, int64_t hi) {
  __int128 s = (__int128)a + b;
  if (s < lo) return lo;
  if (s > hi) return hi;
  return (int64_t)s;
}
// Lifted style: rcx=a rdx=b r8=lo r9=hi, stack arg out ptr at [rsp+0x28]
static void lifted_clamp_add(dmc5rt::GuestCtx& c) {
  using namespace dmc5rt;
  uint64_t a = c.gpr[RCX], b = c.gpr[RDX];
  set_eflags_add(c, a, b);
  int64_t s = (int64_t)(a + b);
  bool overflow = (c.eflags & 0x800) != 0;
  int64_t r;
  if (overflow) r = ((int64_t)a < 0) ? (int64_t)c.gpr[8] : (int64_t)c.gpr[9];
  else if (s < (int64_t)c.gpr[8]) r = (int64_t)c.gpr[8];
  else if (s > (int64_t)c.gpr[9]) r = (int64_t)c.gpr[9];
  else r = s;
  uint64_t out = 0;
  assert(guest_read(c, c.gpr[RSP] + 0x28, out));
  assert(guest_write(c, out, (uint64_t)r));
  c.gpr[RAX] = (uint64_t)r;
}
// Reference/lifted: sum of rcx uint32s at guest rdx, flags from final sub
static void lifted_mem_sum(dmc5rt::GuestCtx& c) {
  using namespace dmc5rt;
  uint64_t acc = 0;
  for (uint64_t i = 0; i < c.gpr[RCX]; i++) {
    uint32_t v = 0;
    assert(guest_read(c, c.gpr[RDX] + i * 4, v));
    acc += v;
  }
  set_eflags_sub(c, acc, acc);
  c.gpr[RAX] = acc;
}
int main() {
  using namespace dmc5rt;
  GuestCtx ctx;
  assert(guest_init(ctx, 4 << 20));
  const int64_t cases[][4] = {{1,2,-10,10},{100,100,-10,10},{-100,0,-10,10},
    {INT64_MAX,1,-5,7},{INT64_MIN,-1,-5,7},{0,0,0,0},{-3,3,-3,3}};
  for (auto& tc : cases) {
    ctx.gpr[RSP] = 0x8000;
    assert(guest_write(ctx, ctx.gpr[RSP] + 0x28, (uint64_t)0x9000));
    ctx.gpr[RCX] = (uint64_t)tc[0]; ctx.gpr[RDX] = (uint64_t)tc[1];
    ctx.gpr[8] = (uint64_t)tc[2]; ctx.gpr[9] = (uint64_t)tc[3];
    lifted_clamp_add(ctx);
    uint64_t stored = 0;
    assert(guest_read(ctx, 0x9000, stored));
    assert((int64_t)ctx.gpr[RAX] == ref_clamp_add(tc[0], tc[1], tc[2], tc[3]));
    assert(stored == ctx.gpr[RAX]);
  }
  uint64_t expect = 0;
  for (uint32_t i = 0; i < 64; i++) {
    assert(guest_write(ctx, 0xa000 + i * 4, i * 2654435761u));
    expect += i * 2654435761u;
  }
  ctx.gpr[RCX] = 64; ctx.gpr[RDX] = 0xa000;
  lifted_mem_sum(ctx);
  assert(ctx.gpr[RAX] == expect && (ctx.eflags & 0x40));  // ZF set
  guest_shutdown(ctx);
  std::puts("[lift-differential] clamp_add overflow/branch + mem_sum flags OK");
  return 0;
}
