#pragma once
#include <cstdint>
#include <cstddef>
// Guest model for recompiled code: flat memory + register context.
// Generated functions (player's machine only) take GuestCtx&.
namespace dmc5rt {
struct GuestCtx {
  uint64_t gpr[16]{};      // rax..r15
  uint64_t rip = 0;
  uint32_t eflags = 0;
  uint8_t* mem = nullptr;  // guest image base
  size_t mem_size = 0;
};
bool guest_init(GuestCtx& ctx, size_t bytes);
void guest_shutdown(GuestCtx& ctx);
// Import dispatch: generated code calls shims by name hash.
using ShimFn = void (*)(GuestCtx&);
ShimFn find_shim(const char* dll, const char* name);
}  // namespace dmc5rt
