// Import dispatch adapter: synthetic IAT VA -> shim registry.
// Generated CPU layout (pcrecomp cpu64.h): gpr[16] rax..r15, rip,
// cf/zf/sf/of/pf/af u64s, xmm[16], mxcsr. GuestCtx differs, so copy
// gpr + xmm-low in/out around the shim call. Guest pointers in regs
// are real VAs (image mapped); ctx.mem is set so mem+VA == VA when
// delta==0 (mem=nullptr, mem_size covers the image VA range), which
// matches the shims' guest_range/mem+addr convention.
#include "dmc5rt/guest.h"
#include "dmc5rt/win32_shim.h"
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

namespace {
struct Binding { std::string dll, name; dmc5rt::ShimFn fn = nullptr; };
std::vector<Binding> g_bindings;
bool g_registered = false;
unsigned long g_import_calls = 0;
struct GenCpu {
  uint64_t gpr[16];
  uint64_t rip;
  uint64_t cf, zf, sf, of, pf, af;
  uint8_t xmm[16][16];
  uint32_t mxcsr;
};
}  // namespace

extern "C" int recomp_bind_import(int index, const char *dll,
                                  const char *name) {
  if (!g_registered) { dmc5rt::register_win32_shims(); g_registered = true; }
  if (index >= (int)g_bindings.size()) g_bindings.resize(index + 1);
  Binding &b = g_bindings[index];
  b.dll = dll ? dll : "?";
  b.name = name ? name : "?";
  b.fn = dmc5rt::find_shim(b.dll.c_str(), b.name.c_str());
  if (!b.fn) b.fn = dmc5rt::find_shim_by_name(b.name.c_str());
  return b.fn ? 1 : 0;
}

extern "C" void recomp_call_import(void *cpu_ptr, int index) {
  GenCpu *cpu = (GenCpu *)cpu_ptr;
  if (index < 0 || index >= (int)g_bindings.size() ||
      !g_bindings[index].fn) {
    std::fprintf(stderr,
                 "checkpoint FATAL unbound import index=%d %s!%s\n", index,
                 index >= 0 && index < (int)g_bindings.size()
                     ? g_bindings[index].dll.c_str() : "?",
                 index >= 0 && index < (int)g_bindings.size()
                     ? g_bindings[index].name.c_str() : "?");
    std::fflush(stderr);
    std::abort();
  }
  Binding &b = g_bindings[index];
  if (g_import_calls < 128)
    std::fprintf(stderr, "checkpoint import #%lu %s!%s rcx=0x%llx rdx=0x%llx\n",
                 g_import_calls, b.dll.c_str(), b.name.c_str(),
                 (unsigned long long)cpu->gpr[1],
                 (unsigned long long)cpu->gpr[2]);
  g_import_calls++;
  dmc5rt::GuestCtx ctx;
  std::memcpy(ctx.gpr, cpu->gpr, sizeof ctx.gpr);
  for (int i = 0; i < 16; i++) std::memcpy(ctx.ymm[i], cpu->xmm[i], 16);
  ctx.rip = cpu->rip;
  ctx.mem = nullptr;
  ctx.mem_size = (size_t)0x160000000ULL;  // mem+VA == VA at delta 0
  ctx.bump = 0x150000000ULL;              // guest heap above image
  try {
    b.fn(ctx);
  } catch (const dmc5rt::GuestExit &e) {
    std::fprintf(stderr, "checkpoint guest_exit code=%d via %s!%s\n",
                 e.code, b.dll.c_str(), b.name.c_str());
    std::fflush(stderr);
    std::_Exit(10 + (e.code & 0x3f));
  }
  std::memcpy(cpu->gpr, ctx.gpr, sizeof cpu->gpr);
  for (int i = 0; i < 16; i++) std::memcpy(cpu->xmm[i], ctx.ymm[i], 16);
}
