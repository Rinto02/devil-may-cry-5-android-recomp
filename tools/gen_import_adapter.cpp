// Import dispatch adapter: synthetic IAT VA -> shim registry.
// Generated CPU layout (pcrecomp cpu64.h): gpr[16] rax..r15, rip,
// cf/zf/sf/of/pf/af u64s, xmm[16], mxcsr. GuestCtx differs, so copy
// gpr + xmm-low in/out around the shim call. Guest pointers in regs
// are real VAs (image mapped); ctx.mem is set so mem+VA == VA when
// delta==0 (mem=nullptr, mem_size covers the image VA range), which
// matches the shims' guest_range/mem+addr convention.
#include "dmc5rt/guest.h"
#include "dmc5rt/win32_shim.h"
#include <cctype>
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

namespace {
void call_shim(GenCpu *cpu, dmc5rt::ShimFn fn, const char *dll,
               const char *name) {
  std::snprintf(g_last_import, sizeof g_last_import, "#%lu %s!%s rcx=0x%llx rdx=0x%llx r8=0x%llx",
                g_import_calls, dll, name,
                (unsigned long long)cpu->gpr[1], (unsigned long long)cpu->gpr[2],
                (unsigned long long)cpu->gpr[8]);
  if (g_import_calls < 128)
    std::fprintf(stderr, "checkpoint import #%lu %s!%s rcx=0x%llx rdx=0x%llx\n",
                 g_import_calls, dll, name,
                 (unsigned long long)cpu->gpr[1],
                 (unsigned long long)cpu->gpr[2]);
  g_import_calls++;
  dmc5rt::GuestCtx ctx;
  std::memcpy(ctx.gpr, cpu->gpr, sizeof ctx.gpr);
  for (int i = 0; i < 16; i++) std::memcpy(ctx.ymm[i], cpu->xmm[i], 16);
  ctx.rip = cpu->rip;
  ctx.image_base = 0x140000000ULL;  // pinned exe preferred base (delta 0);
                                    // shims resolving guest VAs to RVAs
                                    // (initterm, ImageDirectoryEntryToData)
                                    // silently skipped everything at 0
  ctx.mem = nullptr;
  ctx.identity_mem = true;  // guest_write must reach real VAs
  ctx.mem_size = (size_t)(1ULL << 48);  // identity: stack/image/host VAs
  ctx.bump = 0x150000000ULL;              // guest heap above image
  // Win64 call frame: generated call pushed the return address, so
  // [rsp] is that return address and stack args sit at rsp+0x28.
  // The shim is the callee: like a guest ret it must pop the return
  // address and preserve callee-saved regs (rbx,rbp,rsi,rdi,r12-15,
  // xmm6-15). Not popping leaked rsp by 8 per import; on device
  // three MSVCP ctor imports shifted rsp by 0x18, the wostringstream
  // epilogue popped rbx from a zero slot, and the caller faulted
  // mov (%rbx) with rbx=0 (guest_rip 0x1424a43be).
  const uint64_t entry_rsp = cpu->gpr[4];
  const uint64_t entry_rip = cpu->rip;
  uint64_t saved_gpr[16];
  std::memcpy(saved_gpr, cpu->gpr, sizeof saved_gpr);
  uint8_t saved_xmm[10][16];
  for (int i = 0; i < 10; i++) std::memcpy(saved_xmm[i], cpu->xmm[6 + i], 16);
  uint64_t ret_addr = 0;
  if (entry_rsp) std::memcpy(&ret_addr, (const void *)(uintptr_t)entry_rsp, 8);
  try {
    fn(ctx);
  } catch (const dmc5rt::GuestExit &e) {
    std::fprintf(stderr, "checkpoint guest_exit code=%d via %s!%s\n",
                 e.code, dll, name);
    std::fflush(stderr);
    std::_Exit(10 + (e.code & 0x3f));
  }
  std::memcpy(cpu->gpr, ctx.gpr, sizeof cpu->gpr);
  for (int i = 0; i < 16; i++) std::memcpy(cpu->xmm[i], ctx.ymm[i], 16);
  if (ctx.gpr[4] == entry_rsp) {
    // Normal return (longjmp-style shims move rsp themselves and
    // keep their restored callee-saved regs; leave those alone).
    static const int kCalleeSaved[] = {3, 5, 6, 7, 12, 13, 14, 15};
    static const char *kSavedName[] = {"rbx", "rbp", "rsi", "rdi",
                                       "r12", "r13", "r14", "r15"};
    static unsigned long g_shim_clobber_logs = 0;
    for (int i = 0; i < 8; i++) {
      int r = kCalleeSaved[i];
      if (cpu->gpr[r] != saved_gpr[r] && g_shim_clobber_logs < 32) {
        std::fprintf(stderr,
                     "checkpoint shim_callee_saved_clobber %s!%s %s "
                     "0x%llx->0x%llx\n",
                     dll, name, kSavedName[i],
                     (unsigned long long)cpu->gpr[r],
                     (unsigned long long)saved_gpr[r]);
        g_shim_clobber_logs++;
      }
      cpu->gpr[r] = saved_gpr[r];
    }
    for (int i = 0; i < 10; i++) std::memcpy(cpu->xmm[6 + i], saved_xmm[i], 16);
    cpu->gpr[4] = entry_rsp + 8;  // pop return address, like ret
    if (ret_addr) cpu->rip = ret_addr;
  }
  // A shim that explicitly set ctx.rip (longjmp/exception unwind)
  // wins over both the stale entry rip and the stack return address.
  if (ctx.rip != entry_rip) cpu->rip = ctx.rip;
}
}  // namespace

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
  call_shim(cpu, b.fn, b.dll.c_str(), b.name.c_str());
}

/* Registered guest-fn VAs: GetProcAddress hands out 0x7FF200000000+n*16
 * and DX11 COM vtables 0x7FF100000000+slot*16, both registered via
 * register_guest_fn. Generated code dispatches those VAs like any
 * indirect call; without this bridge the dispatch guard aborted at
 * device #5300 on the first GetProcAddress result it called. Same
 * GenCpu<->GuestCtx conversion + stack-pop as an import call. */
extern "C" int recomp_call_registered_guest_fn(void *cpu_ptr,
                                               uint64_t target) {
  if (!g_registered) { dmc5rt::register_win32_shims(); g_registered = true; }
  dmc5rt::GuestFn fn = dmc5rt::find_guest_fn(target);
  if (!fn) return 0;
  char label[48];
  std::snprintf(label, sizeof label, "guest_fn@0x%llx",
                (unsigned long long)target);
  call_shim((GenCpu *)cpu_ptr, fn, "registered", label);
  return 1;
}

// Synthetic dispatch VA for a shim by name (vtable slots): route_special
// in gen_runtime_support turns IMPORT_BASE+index*16 into recomp_call_import.
// Vtable-only bindings live in a reserved index range (>=4096, VA
// IMPORT_BASE+0x10000..) that IAT binding can never overwrite: on device
// init_tables() ran during bind_thunks (via recomp_data_import at the
// first MSVCP140 slot, index 121), synth() appended at the then-current
// size, and the following IAT binds overwrote those entries -- the
// streambuf underflow slot (index 127) ended up naming the
// basic_streambuf<char> ctor, and dispatch #22 faulted at 0 with
// last_import still #11. Case-insensitive DLL match also matters:
// msvcp_shim asks for "msvcp140.dll", the IAT says "MSVCP140.dll".
namespace {
bool dll_ieq(const std::string &a, const char *b) {
  if (!b) return false;
  size_t n = std::strlen(b);
  if (a.size() != n) return false;
  for (size_t i = 0; i < n; i++)
    if (std::tolower((unsigned char)a[i]) !=
        std::tolower((unsigned char)b[i]))
      return false;
  return true;
}
int g_next_synthetic = 4096;
}  // namespace
extern "C" const char *recomp_import_label(int index) {
  static char buf[320];
  if (index < 0 || index >= (int)g_bindings.size() ||
      g_bindings[index].name.empty())
    return "?";
  std::snprintf(buf, sizeof buf, "%s!%s", g_bindings[index].dll.c_str(),
                g_bindings[index].name.c_str());
  return buf;
}
extern "C" uint64_t recomp_synthetic_import(const char *dll, const char *name) {
  if (!g_registered) { dmc5rt::register_win32_shims(); g_registered = true; }
  for (size_t i = 0; i < g_bindings.size(); i++)
    if (dll_ieq(g_bindings[i].dll, dll) && g_bindings[i].name == name)
      return 0x7f1000000000ULL + (uint64_t)i * 16;
  int index = g_next_synthetic++;
  if (recomp_bind_import(index, dll, name))
    return 0x7f1000000000ULL + (uint64_t)index * 16;
  return 0;
}
