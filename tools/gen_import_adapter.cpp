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
char g_last_import[320] = "-";
extern "C" const char *recomp_last_import(void) { return g_last_import; }
extern "C" uint64_t recomp_synthetic_import(const char *dll, const char *name);
extern "C" uint64_t recomp_data_import(const char *dll, const char *name);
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
  std::snprintf(g_last_import, sizeof g_last_import, "#%lu %s!%s rcx=0x%llx rdx=0x%llx r8=0x%llx",
                g_import_calls, b.dll.c_str(), b.name.c_str(),
                (unsigned long long)cpu->gpr[1], (unsigned long long)cpu->gpr[2],
                (unsigned long long)cpu->gpr[8]);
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
  ctx.identity_mem = true;  // guest_write must reach real VAs
  ctx.mem_size = (size_t)(1ULL << 48);  // identity: stack/image/host VAs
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

// Synthetic dispatch VA for a shim by name (vtable slots): route_special
// in gen_runtime_support turns IMPORT_BASE+index*16 into recomp_call_import.
extern "C" uint64_t recomp_synthetic_import(const char *dll, const char *name) {
  if (!g_registered) { dmc5rt::register_win32_shims(); g_registered = true; }
  for (size_t i = 0; i < g_bindings.size(); i++)
    if (g_bindings[i].dll == dll && g_bindings[i].name == name)
      return 0x7f1000000000ULL + (uint64_t)i * 16;
  int index = (int)g_bindings.size();
  if (recomp_bind_import(index, dll, name))
    return 0x7f1000000000ULL + (uint64_t)index * 16;
  return 0;
}
