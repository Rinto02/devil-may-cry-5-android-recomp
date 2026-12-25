#pragma once
#include <cstdint>
#include <cstddef>
#include "dmc5rt/guest.h"
namespace dmc5rt {
// Generated-code registry: RVA -> lifted function (player-local code).
// Unresolved dispatch is an honest error, never a guessed success.
using GenFn = void (*)(GuestCtx&);
bool gen_register(uint64_t rva, GenFn fn);
GenFn gen_lookup(uint64_t rva);
size_t gen_count();
void gen_clear();
// Dispatch by RVA or VA (image_base+rva). Returns false + logs checkpoint
// when unresolved; on success ctx.rip = rva before call.
bool gen_dispatch(GuestCtx& ctx, uint64_t target);
uint64_t gen_unresolved_count();
}  // namespace dmc5rt
