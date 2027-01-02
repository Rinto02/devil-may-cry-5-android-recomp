/* libdmc5game.so entry: the APK counterpart of the link_entry.sh
 * harness. Built only on the player's phone, together with the lifted
 * objects (tools/build_app_lib.sh). */
#include "app_common.h"
#include "dmc5rt/win32_shim.h"
#include "dmc5rt/window.h"
#include "dmc5rt/audio.h"
#include <cstdint>
#include <cstring>
#include <dlfcn.h>
#include <pthread.h>
#include <sched.h>
#include <signal.h>
#include <sys/syscall.h>
#include <sys/time.h>
#include <cstdio>
#include <algorithm>
#include <map>
#include <string>
#include <vector>
#include <ucontext.h>
#include <unistd.h>

#ifndef DMC5_ENTRY_SYMBOL
#define DMC5_ENTRY_SYMBOL "L_000144492134"
#endif
#ifndef DMC5_LIB_STAMP
#define DMC5_LIB_STAMP "unstamped"
#endif

extern "C" {
void recomp_set_self_handle(void *);
uint64_t recomp_map_image(const char *);
int recomp_run_entry(void *, void *);
uint64_t recomp_last_dispatch(void) __attribute__((weak));
unsigned long recomp_last_dispatch_no(void) __attribute__((weak));
void recomp_dump_dispatch_ring(void) __attribute__((weak));
void recomp_dump_fault_forensics(long, uint64_t) __attribute__((weak));
void recomp_dump_main_trace(void) __attribute__((weak));
uint64_t recomp_last_dlc_app(void) __attribute__((weak));
const char *recomp_last_dlc_rel(void) __attribute__((weak));
}

namespace {
// SIGQUIT: Android ANR/lmkd-adjacent kill path sends it; the
// 2027-01-01 presents=5220 crash left no fault line at all.
const int kSignals[] = {SIGSEGV, SIGBUS, SIGILL, SIGFPE, SIGABRT,
                        SIGTRAP, SIGSYS, SIGQUIT};

/* Opt-in CPU sampling profiler: create the file
 * /sdcard/Download/dmc5-app/profile. Every 10s logs which module
 * and exported symbol the CPU time went to. */
#define PROF_N 65536
static uintptr_t g_prof_pc[PROF_N];
static uintptr_t g_prof_lr[PROF_N];
static unsigned g_prof_i;
static void on_prof(int, siginfo_t*, void* uc) {
    ucontext_t* u = static_cast<ucontext_t*>(uc);
#if defined(__aarch64__)
    uintptr_t pc = u->uc_mcontext.pc;
    uintptr_t lr = u->uc_mcontext.regs[30];
#else
    uintptr_t pc = u->uc_mcontext.gregs[REG_RIP];
    uintptr_t lr = 0;
#endif
    unsigned i = __atomic_fetch_add(&g_prof_i, 1, __ATOMIC_RELAXED);
    __atomic_store_n(&g_prof_pc[i % PROF_N], pc, __ATOMIC_RELAXED);
    __atomic_store_n(&g_prof_lr[i % PROF_N], lr, __ATOMIC_RELAXED);
}
static void* prof_report(void*) {
    unsigned done = 0;
    for (;;) {
        sleep(10);
        unsigned end = __atomic_load_n(&g_prof_i, __ATOMIC_RELAXED);
        unsigned n = end - done;
        if (n > PROF_N) n = PROF_N;
        std::map<std::string, unsigned> mods, syms, callers;
        for (unsigned k = end - n; k != end; k++) {
            uintptr_t pc = __atomic_load_n(&g_prof_pc[k % PROF_N], __ATOMIC_RELAXED);
            Dl_info d;
            std::string mod = "?", sym = "?";
            if (dladdr(reinterpret_cast<void*>(pc), &d) && d.dli_fname) {
                const char* b = strrchr(d.dli_fname, '/');
                mod = b ? b + 1 : d.dli_fname;
                if (d.dli_sname) sym = d.dli_sname;
            }
            mods[mod]++;
            syms[mod + ":" + sym]++;
            /* Who called into libc/linker: lr is exact for leaf
             * functions, a hint for the rest. */
            if (mod == "libc.so" || mod == "linker64" || mod == "libc++_shared.so") {
                uintptr_t lr = __atomic_load_n(&g_prof_lr[k % PROF_N], __ATOMIC_RELAXED);
                std::string from = "?";
                Dl_info c;
                if (lr && dladdr(reinterpret_cast<void*>(lr), &c) && c.dli_fname) {
                    const char* b = strrchr(c.dli_fname, '/');
                    from = std::string(b ? b + 1 : c.dli_fname) + ":" +
                           (c.dli_sname ? c.dli_sname : "?");
                }
                callers[mod + ":" + sym + " <- " + from]++;
            }
        }
        done = end;
        if (!n) continue;
        auto top = [n](const char* tag, std::map<std::string, unsigned>& m, int max) {
            std::vector<std::pair<unsigned, std::string>> v;
            for (auto& kv : m) v.push_back({kv.second, kv.first});
            std::sort(v.rbegin(), v.rend());
            for (int i = 0; i < max && i < (int)v.size(); i++)
                fprintf(stderr, "checkpoint %s %.1f%% %s\n", tag,
                        100.0 * v[i].first / n, v[i].second.c_str());
        };
        fprintf(stderr, "checkpoint prof samples=%u\n", n);
        top("prof_module", mods, 8);
        top("prof_symbol", syms, 25);
        top("prof_caller", callers, 20);
        fflush(stderr);
    }
    return nullptr;
}
static void start_profiler() {
    static bool on = false;
    if (on || access("/sdcard/Download/dmc5-app/profile", F_OK) != 0) return;
    on = true;
    struct sigaction sa = {};
    sa.sa_sigaction = on_prof;
    sa.sa_flags = SA_SIGINFO | SA_RESTART | SA_ONSTACK;
    sigemptyset(&sa.sa_mask);
    sigaction(SIGPROF, &sa, nullptr);
    pthread_t t;
    if (pthread_create(&t, nullptr, prof_report, nullptr)) return;
    pthread_detach(t);
    struct itimerval it = {};
    it.it_interval.tv_usec = it.it_value.tv_usec = 4000;
    setitimer(ITIMER_PROF, &it, nullptr);
    fprintf(stderr, "checkpoint prof started\n");
}
struct sigaction g_old[8];

/* Record where it died, then hand the signal back to the previous
 * handler (ART / debuggerd) so Android still writes its tombstone. */
void on_fault(int sig, siginfo_t *si, void *uc) {
    for (int i = 0; i < 8; i++)
        if (kSignals[i] == sig) sigaction(sig, &g_old[i], nullptr);
    // tid + host pc/lr: which thread died and whether the fault is
    // in lifted guest code, the runtime, or DXVK (2026-12-28 crash
    // after Present#1 had neither).
    unsigned long long pc = 0, lr = 0;
#if defined(__aarch64__)
    if (uc) {
        auto *m = &static_cast<ucontext_t *>(uc)->uc_mcontext;
        pc = m->pc; lr = m->regs[30];
    }
#endif
    char line[256];
    int n = snprintf(line, sizeof line,
        "checkpoint app_fault sig=%d code=%d addr=%p tid=%ld pc=0x%llx "
        "lr=0x%llx last_dispatch=#%lu target=0x%llx\n",
        sig, si ? si->si_code : 0, si ? si->si_addr : nullptr,
        (long)syscall(SYS_gettid), pc, lr,
        recomp_last_dispatch_no ? recomp_last_dispatch_no() : 0,
        recomp_last_dispatch ? (unsigned long long)recomp_last_dispatch() : 0);
    if (n > 0) { ssize_t w = write(2, line, (size_t)n); (void)w; fsync(2); }
    // Which module pc/lr live in (lifted lib vs DXVK vs shell):
    // device 2026-12-29 sig11 addr=0x80808080808088 pc/lr were bare
    // host addresses, so guest-vs-DXVK fault was unprovable.
    Dl_info di;
    if (pc && dladdr((void *)(uintptr_t)pc, &di) && di.dli_fname)
        fprintf(stderr, "checkpoint app_fault_pc module=%s offset=0x%llx sym=%s\n",
                di.dli_fname,
                (unsigned long long)(pc - (uint64_t)(uintptr_t)di.dli_fbase),
                di.dli_sname ? di.dli_sname : "-");
    if (lr && dladdr((void *)(uintptr_t)lr, &di) && di.dli_fname)
        fprintf(stderr, "checkpoint app_fault_lr module=%s offset=0x%llx sym=%s\n",
                di.dli_fname,
                (unsigned long long)(lr - (uint64_t)(uintptr_t)di.dli_fbase),
                di.dli_sname ? di.dli_sname : "-");
    // Faulting-thread guest regs/rip/objects + per-thread trace.
    // These existed for the Termux harness (link_entry.sh) but the
    // APK handler never called them: the 2026-12-29 crash log held
    // only the global dispatch ring, whose last entries were other
    // threads still running during the dump (ring tid != fault
    // tid), so the faulting guest function stayed unnamed.
    // Which DLC content was last opened (Vergil crash logger):
    // separates DLC-open crash from the demon-chain sig11.
    fprintf(stderr,
        "checkpoint app_fault_dlc last_app=%llu last_rel=%s\n",
        recomp_last_dlc_app
            ? (unsigned long long)recomp_last_dlc_app() : 0,
        recomp_last_dlc_rel ? recomp_last_dlc_rel() : "-");
    if (recomp_dump_fault_forensics)
        recomp_dump_fault_forensics((long)syscall(SYS_gettid),
            si ? (uint64_t)(uintptr_t)si->si_addr : 0);
    if (recomp_dump_main_trace) recomp_dump_main_trace();
    if (recomp_dump_dispatch_ring) recomp_dump_dispatch_ring();
    fflush(stderr);
    fsync(2);
    // Abort/trap/sys returning would silently continue execution;
    // synchronous faults re-fault into the restored handler.
    if (sig == SIGABRT || sig == SIGTRAP || sig == SIGSYS ||
        sig == SIGQUIT)
        raise(sig);
}

/* Diagnostic switch for the random heap crashes: with this file
 * present every guest thread (they inherit the mask) shares one core,
 * so ARM's weaker memory ordering cannot be seen by the game. If the
 * crashes stop, that ordering is the cause. */
void maybe_pin_one_core() {
    const char *flag = "/sdcard/Download/dmc5-app/one_core";
    if (access(flag, F_OK) != 0) {
        fprintf(stderr, "checkpoint one_core off\n");
        return;
    }
    cpu_set_t have, one;
    int cpu = -1;
    if (sched_getaffinity(0, sizeof have, &have) == 0)
        for (int i = 0; i < CPU_SETSIZE; i++)
            if (CPU_ISSET(i, &have)) cpu = i;  // last = fastest core
    CPU_ZERO(&one);
    if (cpu >= 0) CPU_SET(cpu, &one);
    int ok = cpu >= 0 && sched_setaffinity(0, sizeof one, &one) == 0;
    fprintf(stderr, "checkpoint one_core on cpu=%d ok=%d\n", cpu, ok);
}
struct Run { void *fn; void *cpu; int ret; };
void *run_thread(void *arg) {
    Run *r = static_cast<Run *>(arg);
    static unsigned char alt[65536];
    stack_t ss = {};
    ss.ss_sp = alt; ss.ss_size = sizeof alt;
    sigaltstack(&ss, nullptr);
    maybe_pin_one_core();
    try {
        r->ret = recomp_run_entry(r->fn, r->cpu);
    } catch (const dmc5rt::GuestExit &e) {
        fprintf(stderr, "checkpoint app guest_exit code=%d\n", e.code);
        r->ret = 1;
    } catch (const dmc5rt::GuestException &e) {
        // RaiseException on the entry thread: log and end the run,
        // never let it escape the pthread into std::terminate.
        fprintf(stderr,
            "checkpoint app guest_exception code=0x%x flags=0x%x\n",
            e.code, e.flags);
        r->ret = 1;
    } catch (...) {
        fprintf(stderr, "checkpoint app entry_exception type=unknown\n");
        r->ret = 1;
    }
    return nullptr;
}
}  // namespace

/* Shell surface handoff (recents/lock): new ANativeWindow or null.
 * Runtime presents OCCLUDED while null, recreates swapchain surface
 * on the new window at next Present. Process/game stay alive. */
extern "C" __attribute__((visibility("default")))
void dmc5_app_set_window(void *window) {
    dmc5rt::dx11_set_host_window(window);
    // Guest was never told focus lost/returned: engine parked on
    // OCCLUDED/message-wait stayed black, and never stopped in
    // background (heat/LMK). Activation + audio pause/resume here.
    dmc5rt::window_host_visibility(window != nullptr);
    if (window) dmc5rt::audio_resume(); else dmc5rt::audio_pause();
    fprintf(stderr, "checkpoint bg_set_window window=%p\n", window);
    fflush(stderr);
}
extern "C" __attribute__((visibility("default")))
int dmc5_app_run(const Dmc5AppParams *p) {
    // Which lib is actually running? Device 2026-12-29 run_1:
    // presents=2280 shader=2596 draw=0, exported before the prev
    // run's FATAL point (presents=2580 target=0x1426f04e2), and
    // the log carried no build identity -- rebuilt-with-seeds vs
    // old lib was unprovable from the log alone. Stamp git rev +
    // harvested seed batch at build time, print it first.
    int rc = app_prepare(p);
    // After app_prepare: it dup2s stderr onto run.log, so printing
    // the stamp before it sent the line to logcat only and no
    // device log ever carried lib identity (2026-12-29 sig11 logs).
    fprintf(stderr, "checkpoint lib_build stamp=%s\n", DMC5_LIB_STAMP);
    fflush(stderr);
    if (rc) return rc;
    if (!p->game_dir) return -3;
    std::string dir = p->game_dir, exe = dir + "/DevilMayCry5.exe";
    setenv("GAME_DIR", dir.c_str(), 1);
    setenv("EXE", exe.c_str(), 1);

    struct sigaction sa = {};
    sa.sa_sigaction = on_fault;
    sa.sa_flags = SA_SIGINFO | SA_ONSTACK;
    sigemptyset(&sa.sa_mask);
    for (int i = 0; i < 8; i++) sigaction(kSignals[i], &sa, &g_old[i]);
    start_profiler();

    Dl_info info;
    void *self = dladdr((void *)dmc5_app_run, &info) && info.dli_fname
        ? dlopen(info.dli_fname, RTLD_NOW | RTLD_NOLOAD | RTLD_GLOBAL) : nullptr;
    if (!self) { fprintf(stderr, "checkpoint app self_handle FAIL\n"); return -4; }
    recomp_set_self_handle(self);
    void *fn = dlsym(self, DMC5_ENTRY_SYMBOL);
    fprintf(stderr, "checkpoint app entry_symbol=%s addr=%p\n", DMC5_ENTRY_SYMBOL, fn);
    if (!fn) return -5;
    if (!recomp_map_image(exe.c_str())) return -6;

    static unsigned char cpu[65536], stack[16 << 20];
    *reinterpret_cast<uint64_t *>(cpu + 32) =
        (uint64_t)(uintptr_t)(stack + sizeof stack - 64) & 0x00FFFFFFFFFFFFFFull;
    static Run run;
    run = {fn, cpu, 0};
    pthread_attr_t attr;
    pthread_attr_init(&attr);
    pthread_attr_setstacksize(&attr, 64u << 20);  // deep lifted recursion
    pthread_t t;
    int err = pthread_create(&t, &attr, run_thread, &run);
    pthread_attr_destroy(&attr);
    if (err) return -7;
    pthread_join(t, nullptr);
    fprintf(stderr, "checkpoint app entry_call=%s\n",
            run.ret ? "returned" : "fell_through");
    return 0;
}
