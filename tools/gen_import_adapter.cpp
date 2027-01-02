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
#include <cstdlib>
#include <cstdint>
#include <cstdio>
#include <algorithm>
#include <atomic>
#include <cstring>
#include <string>
#include <vector>
#include <mutex>
#include <exception>
#include <typeinfo>

namespace {
struct Binding { std::string dll, name; dmc5rt::ShimFn fn = nullptr; };
std::vector<Binding> g_bindings;
bool g_registered = false;
unsigned long g_import_calls = 0;
char g_last_import[320] = "-";
// Raw fields of the newest import; formatted only when someone asks.
// snprintf on every import call was a large part of the call cost.
struct LastImport {
  unsigned long no; uint64_t rcx, rdx, r8; char dll[48]; char name[112];
} g_li;
// Call histogram for the post-load stall (device 2026-12-29: presents
// climb, draws stay 0, one last_import sample per heartbeat says
// nothing about what the frame loop polls). Relaxed atomics only.
constexpr int kHistN = 8192;
std::atomic<uint32_t> g_hist_import[kHistN];
std::atomic<uint32_t> g_hist_guest[kHistN];
std::atomic<uint64_t> g_hist_guest_va[kHistN];
extern "C" const char *recomp_last_import(void) {
  if (g_li.dll[0])
    std::snprintf(g_last_import, sizeof g_last_import,
                  "#%lu %s!%s rcx=0x%llx rdx=0x%llx r8=0x%llx", g_li.no,
                  g_li.dll, g_li.name, (unsigned long long)g_li.rcx,
                  (unsigned long long)g_li.rdx, (unsigned long long)g_li.r8);
  return g_last_import;
}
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
  if (!g_registered) {
    std::set_terminate([] {
      const char *what = "-"; const char *type = "-";
      if (auto ep = std::current_exception()) {
        try { std::rethrow_exception(ep); }
        catch (const dmc5rt::GuestException &e) {
          type = "GuestException";
          static char buf[96];
          std::snprintf(buf, sizeof buf, "code=0x%x flags=0x%x",
                        e.code, e.flags);
          what = buf;
        }
        catch (const std::exception &e) { type = typeid(e).name(); what = e.what(); }
        catch (...) { type = "unknown"; }
      }
      std::fprintf(stderr,
          "checkpoint abort_summary source=std_terminate type=%s "
          "what=%s last_import=%s\n", type, what, recomp_last_import());
      std::fflush(stderr);
      std::_Exit(134);
    });
    dmc5rt::register_win32_shims(); g_registered = true;
  }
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
  g_li.no = g_import_calls;
  g_li.rcx = cpu->gpr[1]; g_li.rdx = cpu->gpr[2]; g_li.r8 = cpu->gpr[8];
  { /* stpncpy zero-padded 158B into shared g_li every import/
     * COM call; bindings are stable pointers, copy on change. */
    static thread_local const char *last_dll = nullptr, *last_name = nullptr;
    if (dll != last_dll) {
      *stpncpy(g_li.dll, dll, sizeof g_li.dll - 1) = 0; last_dll = dll;
    }
    if (name != last_name) {
      *stpncpy(g_li.name, name, sizeof g_li.name - 1) = 0; last_name = name;
    } }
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
  } catch (const dmc5rt::GuestException &e) {
    // RaiseException: guest SEH/C++ throw. This is NOT a host bug:
    // the old catch(...) below labelled it type=unknown and
    // _Exit(134)'d the whole app (device 2026-12-28 run_0_aoh1:
    // presents=180 draw=1, new thread start=0x144422640, then
    // abort_summary shim_exception via RaiseException). Log the
    // exact code/info/return site and rethrow: the guest-thread
    // launcher catches GuestException and ends only that thread
    // with the exception code, app_entry catches it on the entry
    // thread. Guest catch handlers in lifted frames are not
    // dispatched yet -- that needs SEH unwind dispatch, and the
    // code logged here is the evidence for it.
    std::fprintf(stderr,
        "checkpoint raise_exception code=0x%x flags=0x%x "
        "info=0x%llx,0x%llx,0x%llx,0x%llx ret=0x%llx via %s!%s\n",
        e.code, e.flags,
        (unsigned long long)e.info[0], (unsigned long long)e.info[1],
        (unsigned long long)e.info[2], (unsigned long long)e.info[3],
        (unsigned long long)ret_addr, dll, name);
    std::fflush(stderr);
    throw;
  } catch (const std::exception &e) {
    // Uncaught shim exception used to std::terminate -> bare sig6
    // with no source in the tail (destroy_window run 2026-12-27).
    std::fprintf(stderr,
        "checkpoint abort_summary source=shim_exception via %s!%s "
        "type=%s what=%s\n", dll, name, typeid(e).name(), e.what());
    std::fflush(stderr);
    std::_Exit(134);
  } catch (...) {
    std::fprintf(stderr,
        "checkpoint abort_summary source=shim_exception via %s!%s "
        "type=unknown\n", dll, name);
    std::fflush(stderr);
    std::_Exit(134);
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
    std::fprintf(stderr,
        "checkpoint abort_summary source=unbound_import index=%d\n", index);
    std::fflush(stderr);
    std::_Exit(134);
  }
  Binding &b = g_bindings[index];
  if (index < kHistN)
    g_hist_import[index].fetch_add(1, std::memory_order_relaxed);
  call_shim(cpu, b.fn, b.dll.c_str(), b.name.c_str());
}

// Top 25 imports / registered guest fns (COM slots) since the last dump.
extern "C" void recomp_dump_import_hist(void) {
  struct Row { uint32_t n; int index; uint64_t va; };
  std::vector<Row> rows;
  for (int i = 0; i < kHistN; i++) {
    uint32_t n = g_hist_import[i].exchange(0, std::memory_order_relaxed);
    if (n) rows.push_back({n, i, 0});
    uint32_t m = g_hist_guest[i].exchange(0, std::memory_order_relaxed);
    if (m) rows.push_back({m, -1, g_hist_guest_va[i].load()});
  }
  std::sort(rows.begin(), rows.end(),
            [](const Row &a, const Row &b) { return a.n > b.n; });
  for (size_t i = 0; i < rows.size() && i < 25; i++) {
    const Row &r = rows[i];
    if (r.index >= 0 && r.index < (int)g_bindings.size())
      std::fprintf(stderr, "checkpoint call_hist n=%u %s!%s\n", r.n,
                   g_bindings[r.index].dll.c_str(),
                   g_bindings[r.index].name.c_str());
    else
      std::fprintf(stderr, "checkpoint call_hist n=%u guest_fn@0x%llx\n",
                   r.n, (unsigned long long)r.va);
  }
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
  { const int h = (int)((target >> 4) % kHistN);
    g_hist_guest_va[h].store(target, std::memory_order_relaxed);
    g_hist_guest[h].fetch_add(1, std::memory_order_relaxed); }
  /* snprintf per COM call (20k/frame) only fed last_import
   * label; target already recorded in hist above. */
  call_shim((GenCpu *)cpu_ptr, fn, "registered", "guest_fn");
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

/* Guest-VA call bridges for CreateThread start routines and WndProc:
 * both are lifted guest functions (0x14...), not registered shims, so
 * find_guest_fn misses them and the old shims failed/returned 0.
 * Build a fresh GenCpu on its own guest stack, push the exit sentinel
 * as return address, and dispatch() the VA like generated code does.
 * dispatch() routes guest image / synthetic import / registered VAs. */
extern "C" void dispatch(void *cpu, uint64_t target);
namespace {
// Guest stacks are pooled and NEVER freed (device 2026-12-26,
 // rip=0x1424cf394 again after HeapFree/VirtualFree quarantine):
 // 1MB calloc is mmap-backed, so std::free(stack) on thread/WndProc
 // return munmaps VA guest code may still hold pointers into
 // (teardown cleanup loop faulted on an unmapped page while
 // r13+0x3da0 itself was readable). Pooling bounds memory; VA
 // stays mapped for process life, like Windows committed stacks.
std::mutex g_stack_pool_m;
std::vector<uint8_t *> g_stack_pool;
uint8_t *acquire_guest_stack() {
  std::lock_guard<std::mutex> g(g_stack_pool_m);
  if (!g_stack_pool.empty()) {
    uint8_t *s = g_stack_pool.back(); g_stack_pool.pop_back();
    std::memset(s, 0, 16 << 20);
    return s;
  }
  return (uint8_t *)std::calloc(1, 16 << 20); /* guest stack 16MB: cleanup loop depth */
}
void release_guest_stack(uint8_t *s) {
  std::lock_guard<std::mutex> g(g_stack_pool_m);
  g_stack_pool.push_back(s);  // quarantine: never std::free
}
uint64_t call_guest_va(uint64_t va, uint64_t rcx, uint64_t rdx,
                       uint64_t r8, uint64_t r9) {
  // Fresh stack per call: a WndProc dispatch nests inside a guest
  // thread's frames, so a reused buffer would corrupt the outer call.
  uint8_t *stack = acquire_guest_stack();
  if (!stack) return 0;
  GenCpu cpu{};
  uint64_t rsp = ((uint64_t)(uintptr_t)(stack + (16 << 20)) &
                  0x00FFFFFFFFFFFFFFull) - 0x28;  // untag: guest sign-bit ptr idiom
  rsp &= ~0xfull;
  rsp -= 8;
  *(uint64_t *)(uintptr_t)rsp = 0x7f2000000000ULL;  // EXIT_SENTINEL
  cpu.gpr[1] = rcx; cpu.gpr[2] = rdx; cpu.gpr[8] = r8; cpu.gpr[9] = r9;
  cpu.gpr[4] = rsp;
  cpu.rip = va;
  dispatch(&cpu, va);
  uint64_t result = cpu.gpr[0];
  release_guest_stack(stack);
  return result;
}
}  // namespace
extern "C" uint32_t recomp_run_guest_thread(uint64_t start, uint64_t param) {
  std::fprintf(stderr, "checkpoint thread start=0x%llx param=0x%llx\n",
               (unsigned long long)start, (unsigned long long)param);
  std::fflush(stderr);
  uint64_t code = call_guest_va(start, param, 0, 0, 0);
  std::fprintf(stderr, "checkpoint thread exit start=0x%llx code=%llu\n",
               (unsigned long long)start, (unsigned long long)code);
  std::fflush(stderr);
  return (uint32_t)code;
}
extern "C" uint64_t recomp_call_guest_proc(uint64_t va, uint64_t rcx,
                                           uint64_t rdx, uint64_t r8,
                                           uint64_t r9) {
  return call_guest_va(va, rcx, rdx, r8, r9);
}
