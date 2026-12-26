#pragma once
#include <cstdint>
#include <cstddef>
#include <cstring>
#include <algorithm>
#if defined(__unix__) || defined(__ANDROID__)
#include <sys/mman.h>
#include <unistd.h>
#include <cstdio>
#endif
// Guest model for recompiled code: flat memory + register context.
// Generated functions (player's machine only) take GuestCtx&.
// Register order: rax rcx rdx rbx rsp rbp rsi rdi r8..r15.
namespace dmc5rt {
struct GuestCtx {
  uint64_t gpr[16]{};
  alignas(32) uint8_t ymm[16][32]{};  // XMM = low 16 bytes (AVX gate open, helpers ready)
  uint64_t rip = 0;
  uint64_t image_base = 0;  // guest PE image base; used to resolve WndProc VAs
  uint32_t eflags = 0x202;
  uint8_t* mem = nullptr;
  size_t mem_size = 0;
  size_t bump = 0;  // guest heap bump offset (VirtualAlloc shim)
  bool identity_mem = false;  // guest VA == host VA (image mapped at base)
};
enum : int { RAX=0, RCX=1, RDX=2, RBX=3, RSP=4, RBP=5, RSI=6, RDI=7 };
bool guest_init(GuestCtx& ctx, size_t bytes);
void guest_shutdown(GuestCtx& ctx);
// Bounds-checked guest memory access (generated code helpers).
inline bool guest_range(const GuestCtx& c, uint64_t a, size_t n) {
  // Identity mode: guest VA == host VA, including Android tagged heap
  // pointers (0xb400... from bionic calloc, top byte is a tag, TBI
  // dereferences fine). The old a < mem_size (2^48) check rejected
  // every tagged pointer, so guest_write into shim-allocated COM
  // objects silently failed: device [0]=vtable stayed 0 and the
  // guest faulted call [rax] with rax=0 right after
  // D3D11CreateDevice OK (dispatch 11350759). Generated code
  // dereferences these VAs directly anyway; reject null/wrap and
  // the low null-page range: a misrouted enum/offset (device:
  // GetDisplayModeList format=0x1c landing in adapter GetDesc)
  // must fail the range check, not memset host address 0x1c.
  if (c.identity_mem) return a >= 0x10000 && a + n >= a;
  return c.mem && a < c.mem_size && n <= c.mem_size - a;
}
// Guest-visible host pointers must look like Windows user pointers:
// top byte zero, sign bit clear. Bionic calloc returns Android
// tagged heap pointers (0xb400..., top byte = tag, sign bit set);
// guest code uses the sign bit as its own flag in refcounted/
// tagged-pointer slots (device fault dispatch 11949796: caller
// 0x14172ebb2 masks slot ptr with 0x7fffffffffffffff, cmpxchg
// old value 1, release 0x1424afb40 reads [rcx+8] with rcx=1;
// fault rbx=0x3400006e154cac90 is a 0xb4 stack ptr after guest
// sign-masking). Untag every host pointer handed to the guest;
// TBI dereferences the canonical form identically.
inline uint64_t guest_untag(uint64_t a) {
  return a & 0x00FFFFFFFFFFFFFFull;
}
inline uint8_t* guest_ptr(const GuestCtx& c, uint64_t a) {
  return c.mem ? c.mem + a : (uint8_t*)(uintptr_t)guest_untag(a);
}
// Identity mode: guest_range cannot know what is mapped, so a shim
// scanning an unterminated guest buffer walked into a guard page and
// host-faulted (dispatch 11954180, again 11960484 wcsstr fault_addr
// page-start). mincore is NOT enough: it reports PROT_NONE guard /
// reserved pages as mapped. Probe /proc/self/maps permissions
// (readable for reads, writable for writes); thread-local VMA range
// cache keeps per-unit scans cheap, a miss re-parses so fresh
// allocations are seen. A page unmapped after a positive probe can
// still fault -- generated code dereferences it directly anyway.
inline bool guest_page_access(uint64_t a, bool writable) {
#if defined(__unix__) || defined(__ANDROID__)
  uint64_t addr = a & 0x00FFFFFFFFFFFFFFull;
  thread_local uint64_t lo = 0, hi = 0;
  thread_local int perms = 0;  // 1=r 2=w
  if (addr < lo || addr >= hi) {
    lo = hi = 0; perms = 0;
    std::FILE* f = std::fopen("/proc/self/maps", "r");
    if (!f) return false;
    char line[512];
    while (std::fgets(line, sizeof line, f)) {
      unsigned long long s = 0, e = 0; char pr[5] = {};
      if (std::sscanf(line, "%llx-%llx %4s", &s, &e, pr) != 3) continue;
      if (addr >= s && addr < e) {
        lo = s; hi = e;
        perms = (pr[0] == 'r' ? 1 : 0) | (pr[1] == 'w' ? 2 : 0);
        break;
      }
      if (s > addr) break;  // maps is sorted: no VMA contains addr
    }
    std::fclose(f);
    if (!hi) return false;
  }
  return writable ? (perms & 2) != 0 : (perms & 1) != 0;
#else
  (void)a; (void)writable; return true;
#endif
}
inline bool guest_page_mapped(uint64_t a) { return guest_page_access(a, false); }
inline bool guest_page_writable(uint64_t a) { return guest_page_access(a, true); }
// Whole-span probe for bulk memcpy/memchr/fread-style access: first+
// last page alone misses a PROT_NONE hole in the middle.
inline bool guest_span_ok(const GuestCtx& c, uint64_t a, uint64_t n,
                          bool writable) {
  if (!n) return true;
  if (!guest_range(c, a, (size_t)std::min<uint64_t>(n, SIZE_MAX))) return false;
  if (!c.identity_mem) return n <= c.mem_size && a <= c.mem_size - n;
#if defined(__unix__) || defined(__ANDROID__)
  static const long ps = sysconf(_SC_PAGESIZE);
  uint64_t end = a + n - 1;
  for (uint64_t p = a & ~(uint64_t)(ps - 1);; p += (uint64_t)ps) {
    if (!guest_page_access(p, writable)) return false;
    if (p >= (end & ~(uint64_t)(ps - 1))) break;
  }
#endif
  return true;
}
template <typename T> bool guest_read(const GuestCtx& c, uint64_t a, T& v) {
  if (!guest_range(c, a, sizeof(T))) return false;
  if (c.identity_mem && (!guest_page_mapped(a) ||
      !guest_page_mapped(a + sizeof(T) - 1))) return false;
  std::memcpy(&v, guest_ptr(c, a), sizeof(T)); return true;
}
template <typename T> bool guest_write(GuestCtx& c, uint64_t a, const T& v) {
  if (!guest_range(c, a, sizeof(T))) return false;
  if (c.identity_mem && (!guest_page_writable(a) ||
      !guest_page_writable(a + sizeof(T) - 1))) return false;
  std::memcpy(guest_ptr(c, a), &v, sizeof(T)); return true;
}
// EFLAGS helpers for lifted cmp/test.
inline void set_eflags_sub(GuestCtx& c, uint64_t a, uint64_t b) {
  uint64_t r = a - b;
  c.eflags = (c.eflags & ~0x8D5u) | (r == 0 ? 0x40 : 0) |
             ((int64_t)r < 0 ? 0x80 : 0) | (a < b ? 0x1 : 0);
}
// EFLAGS add/logic for lifted add/test/and/or/xor.
inline void set_eflags_add(GuestCtx& c, uint64_t a, uint64_t b) {
  uint64_t r = a + b;
  c.eflags = (c.eflags & ~0x8D5u) | (r == 0 ? 0x40 : 0) |
             ((int64_t)r < 0 ? 0x80 : 0) | (r < a ? 0x1 : 0) |
             ((((a ^ r) & (b ^ r)) >> 63) ? 0x800 : 0);
}
inline void set_eflags_logic(GuestCtx& c, uint64_t r) {
  c.eflags = (c.eflags & ~0x8D5u) | (r == 0 ? 0x40 : 0) |
             ((int64_t)r < 0 ? 0x80 : 0);
}
// Guest stack (RSP in guest memory, grows down, 16-byte call alignment).
inline bool guest_push64(GuestCtx& c, uint64_t v) {
  c.gpr[RSP] -= 8; return guest_write(c, c.gpr[RSP], v);
}
inline bool guest_pop64(GuestCtx& c, uint64_t& v) {
  if (!guest_read(c, c.gpr[RSP], v)) return false;
  c.gpr[RSP] += 8; return true;
}
// XMM/YMM lane helpers (AVX presence unproven; prepared, not claimed).
inline void xmm_movaps(GuestCtx& c, int dst, int src) {
  std::memcpy(c.ymm[dst], c.ymm[src], 16);
}
inline void ymm_zeroupper(GuestCtx& c, int r) {
  std::memset(c.ymm[r] + 16, 0, 16);
}
using ShimFn = void (*)(GuestCtx&);
// Guest process exit / SEH raise unwind the host call stack as exceptions;
// the generated-code entry point catches them (ExitProcess/exit/abort).
struct GuestExit { int code; };
struct GuestException { uint32_t code; uint32_t flags; uint64_t info[4]; };
// Lifted-function dispatch by guest RVA (generated code registers here).
using GuestFn = void (*)(GuestCtx&);
void register_guest_fn(uint64_t rva, GuestFn fn);
GuestFn find_guest_fn(uint64_t rva);
size_t guest_fn_count();
void register_shim(const char* dll, const char* name, ShimFn fn);
ShimFn find_shim(const char* dll, const char* name);
// Any-DLL lookup for GetProcAddress (exact symbol name).
ShimFn find_shim_by_name(const char* name);
size_t shim_count();
}  // namespace dmc5rt
