#pragma once
#include <cstdint>
#include <cstddef>
#include <cstring>
// Guest model for recompiled code: flat memory + register context.
// Generated functions (player's machine only) take GuestCtx&.
// Register order: rax rcx rdx rbx rsp rbp rsi rdi r8..r15.
namespace dmc5rt {
struct GuestCtx {
  uint64_t gpr[16]{};
  alignas(16) uint8_t xmm[16][16]{};
  uint64_t rip = 0;
  uint32_t eflags = 0x202;
  uint8_t* mem = nullptr;
  size_t mem_size = 0;
  size_t bump = 0;  // guest heap bump offset (VirtualAlloc shim)
};
enum : int { RAX=0, RCX=1, RDX=2, RBX=3, RSP=4, RBP=5, RSI=6, RDI=7 };
bool guest_init(GuestCtx& ctx, size_t bytes);
void guest_shutdown(GuestCtx& ctx);
// Bounds-checked guest memory access (generated code helpers).
inline bool guest_range(const GuestCtx& c, uint64_t a, size_t n) {
  return c.mem && a < c.mem_size && n <= c.mem_size - a;
}
template <typename T> bool guest_read(const GuestCtx& c, uint64_t a, T& v) {
  if (!guest_range(c, a, sizeof(T))) return false;
  std::memcpy(&v, c.mem + a, sizeof(T)); return true;
}
template <typename T> bool guest_write(GuestCtx& c, uint64_t a, const T& v) {
  if (!guest_range(c, a, sizeof(T))) return false;
  std::memcpy(c.mem + a, &v, sizeof(T)); return true;
}
// EFLAGS helpers for lifted cmp/test.
inline void set_eflags_sub(GuestCtx& c, uint64_t a, uint64_t b) {
  uint64_t r = a - b;
  c.eflags = (c.eflags & ~0x8D5u) | (r == 0 ? 0x40 : 0) |
             ((int64_t)r < 0 ? 0x80 : 0) | (a < b ? 0x1 : 0);
}
using ShimFn = void (*)(GuestCtx&);
void register_shim(const char* dll, const char* name, ShimFn fn);
ShimFn find_shim(const char* dll, const char* name);
size_t shim_count();
}  // namespace dmc5rt
