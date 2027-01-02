/* Runtime support for lifted generated code (owner-local link).
 * Provides the three symbols the lifter leaves undefined:
 *   g_image_delta - live_base - PE ImageBase; 0 until the guest
 *                   image is mapped at its preferred base.
 *   dispatch      - call to a guest VA: resolve L_<va> in the
 *                   generated shared lib and call it.
 *   dispatch_jmp  - tail jump to a guest VA: same resolution.
 * Unresolved target (import IAT slot value, vtable entry, ...) is
 * logged with its VA and aborts honestly - never a guessed return.
 * First 256 dispatches are logged as the entry checkpoint trace.
 *
 * Resolution order matters on Android/bionic (Termux): entry was
 * found via dlsym(handle) yet dispatch #0 to a supplement-lifted
 * symbol reported UNRESOLVED through dlsym(RTLD_DEFAULT) - bionic's
 * RTLD_DEFAULT does not reliably search dlopened libraries even
 * with RTLD_GLOBAL. So the harness registers the dlopen handle via
 * recomp_set_self_handle() and resolve() tries, in order: self
 * handle, dladdr-derived own-library handle, RTLD_DEFAULT; each
 * with lower- and upper-case hex name variants. */
#define _GNU_SOURCE
#include <dlfcn.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <setjmp.h>
#include <pthread.h>
#include <signal.h>
#include <sys/mman.h>
#include <sys/syscall.h>
#include <unistd.h>
#ifdef __cplusplus
extern "C" {
#endif

int64_t g_image_delta = 0;

typedef void (*gen_fn)(void *cpu);
#define IMPORT_BASE 0x7f1000000000ULL
#define IMPORT_END  (IMPORT_BASE + 0x100000ULL)
#define EXIT_SENTINEL 0x7f2000000000ULL
extern void recomp_call_import(void *cpu, int index);
extern int recomp_call_registered_guest_fn(void *cpu, uint64_t target);
extern __attribute__((weak)) const char *recomp_import_label(int index);
/* Lock journal (win32_shim.cpp): recovery abandons the faulting
 * frame, so locks it acquired must be rolled back or every
 * waiter parks forever (presents=5280 freeze, lib 969a294). */
extern __attribute__((weak)) uint64_t recomp_lock_journal_mark(void);
extern __attribute__((weak)) void recomp_lock_journal_commit(uint64_t);
extern __attribute__((weak)) int recomp_lock_journal_rollback(uint64_t);
/* Per-thread: guest threads return via the same sentinel while the
 * main thread is still inside recomp_run_entry; a shared jmp_buf
 * would longjmp into another thread's stack. */
static __thread jmp_buf g_entry_jmp; static __thread int g_entry_armed;
static unsigned long g_dispatch_count;
/* A shared counter bumped on every guest call bounces one cache line
 * between all guest threads. Exact while boot logs need it, then
 * each thread publishes in blocks of 1024. */
static inline void count_dispatch(void) {
    static __thread unsigned n;
    static __thread int batched;
    if (!batched) {
        if (__atomic_load_n(&g_dispatch_count, __ATOMIC_RELAXED) < 4096) {
            g_dispatch_count++; return;
        }
        batched = 1;  // past boot: no shared atomic load per dispatch
    }
    if (!(++n & 1023)) g_dispatch_count += 1024;
}
static uint64_t g_last_dispatch; static unsigned long g_last_dispatch_no;
/* Current guest cpu on this host thread, for unresolved-target
 * forensics: device 2026-12-28 FATAL unresolved 0x14438aabc named
 * no tid/caller/regs, so which thread jumped there (Wwise sink
 * init vs frame loop) was unprovable from the log tail. */
static __thread void *g_cur_cpu;
static int target_plausible(uint64_t t);
static int page_mapped(uint64_t addr);
uint64_t recomp_last_dispatch(void) { return g_last_dispatch; }
unsigned long recomp_last_dispatch_no(void) { return g_last_dispatch_no; }
static void *g_self_handle;
/* Named fatal (device 2026-12-27 destroy_window then host_fault
 * sig=6 si_code=-1, no source in tail): every honest stop prints
 * checkpoint abort_summary source=... and _exit(134), never a bare
 * abort() whose origin the tail cannot name. */
static void recomp_fatal(const char *source) {
    fprintf(stderr, "checkpoint abort_summary source=%s dispatch=%lu\n",
            source, g_dispatch_count);
    fflush(stderr);
    _exit(134);
}
/* Guest TLS slot 0: generated chunks define weak thread-local
 * recomp_guest_tls[1088] (TEB +0x58 array); the loader copies the
 * PE TLS template into slot 0 of every thread. Nobody did, so a
 * thread_local access read slot 0 = null. Populate once per thread
 * before entry / first dispatch on that thread. */
extern __attribute__((weak)) __thread uint64_t recomp_guest_tls[1088];
extern __attribute__((weak)) const uint8_t *recomp_tls_template;
extern __attribute__((weak)) uint32_t recomp_tls_template_size;
extern __attribute__((weak)) uint32_t recomp_tls_zero_fill;
static __thread int g_tls_slot_ready;
static void ensure_tls_slot(void) {
    if (g_tls_slot_ready) return;
    g_tls_slot_ready = 1;
    if (!&recomp_guest_tls || !&recomp_tls_template ||
        !recomp_tls_template)
        return;
    if (recomp_guest_tls[0]) return; /* never free guest-visible VA */
    uint32_t total = recomp_tls_template_size + recomp_tls_zero_fill;
    if (!total) total = 8;
    uint8_t *block = (uint8_t *)calloc(1, total);
    if (!block) return;
    memcpy(block, recomp_tls_template, recomp_tls_template_size);
    recomp_guest_tls[0] = (uint64_t)(uintptr_t)block & 0x00FFFFFFFFFFFFFFull; /* untag */
    fprintf(stderr, "checkpoint tls slot0=0x%llx size=%u\n",
            (unsigned long long)recomp_guest_tls[0], total);
}

/* Dispatch ring: last 32 boundaries with args + caller return.
 * Device faults past dispatch 256 had no trace of the caller chain
 * (normalize underflow #5372: only last_import memmove named, the
 * normalize entry/caller that fed it an empty string invisible).
 * Harness fault handler dumps this via recomp_dump_dispatch_ring. */
#define RING_SIZE 128
/* Per thread: a shared sequence cost one contended atomic per guest
 * call. The dump runs on the faulting thread, so it shows its chain. */
static __thread struct {
    unsigned long seq, no;
    long tid;
    uint64_t target, ret, rcx, rdx, r8, r9, rsp, rbx, rdi;
} g_ring[RING_SIZE];
static __thread unsigned long g_ring_seq;
void recomp_dump_dispatch_ring(void) {
    unsigned long seq = g_ring_seq;
    unsigned long start = seq > 64 ? seq - 64 : 0; /* tail-readable */
    for (unsigned long i = start; i < seq; i++) {
        __typeof__(g_ring[0]) *e = &g_ring[i % RING_SIZE];
        if (e->seq != i) continue;
        fprintf(stderr,
                "checkpoint dispatch_ring #%lu tid=%ld target=0x%llx ret=0x%llx "
                "rcx=0x%llx rdx=0x%llx r8=0x%llx r9=0x%llx rsp=0x%llx "
                "rbx=0x%llx rdi=0x%llx\n",
                e->no, e->tid, (unsigned long long)e->target,
                (unsigned long long)e->ret, (unsigned long long)e->rcx,
                (unsigned long long)e->rdx, (unsigned long long)e->r8,
                (unsigned long long)e->r9, (unsigned long long)e->rsp,
                (unsigned long long)e->rbx, (unsigned long long)e->rdi);
    }
    fflush(stderr);
}
/* Wwise-range dispatch ring: device proof flag=1, zero audio OS
 * attempts, sync waiters parked normally, then Term task faults on
 * null [rdi+0x68]. Which guest functions in the Wwise region ran
 * between init and Term (device-create path taken or skipped) was
 * invisible: main ring holds only last boundaries of all threads.
 * Record every dispatch with target or ret in 0x142700000..
 * 0x142900000, dump last 128 at fault. */
#define WW_RING_SIZE 512
static struct {
    unsigned long seq, no; long tid;
    uint64_t target, ret, rcx, rdx, r8, r9;
} g_ww_ring[WW_RING_SIZE];
static unsigned long g_ww_seq;
static int ww_range(uint64_t v) {
    return v >= 0x142700000ULL && v < 0x142900000ULL;
}
void recomp_dump_wwise_dispatch(void) {
    unsigned long seq = g_ww_seq;
    unsigned long start = seq > 128 ? seq - 128 : 0;
    fprintf(stderr, "checkpoint wwise_dispatch_total=%lu\n", seq);
    for (unsigned long i = start; i < seq; i++) {
        __typeof__(g_ww_ring[0]) *e = &g_ww_ring[i % WW_RING_SIZE];
        if (e->seq != i) continue;
        fprintf(stderr,
                "checkpoint wwise_dispatch_dump #%lu tid=%ld "
                "target=0x%llx ret=0x%llx rcx=0x%llx rdx=0x%llx "
                "r8=0x%llx r9=0x%llx\n",
                e->no, e->tid, (unsigned long long)e->target,
                (unsigned long long)e->ret, (unsigned long long)e->rcx,
                (unsigned long long)e->rdx, (unsigned long long)e->r8,
                (unsigned long long)e->r9);
    }
    fflush(stderr);
}
static int ptr_plausible(uint64_t v) {
    return v > 0x10000ULL && v < 0x800000000000ULL;
}
static void log_narrow(const char *what, uint64_t at) {
    fprintf(stderr, "checkpoint %s=0x%llx \"", what,
            (unsigned long long)at);
    if (ptr_plausible(at)) {
        for (int k = 0; k < 96; k++) {
            unsigned char ch = 0;
            memcpy(&ch, (void *)(uintptr_t)(at + k), 1);
            if (!ch) break;
            fputc(ch >= 0x20 && ch < 0x7f ? ch : '.', stderr);
        }
    }
    fprintf(stderr, "\"\n");
}

void recomp_set_self_handle(void *handle) { g_self_handle = handle; }

/* Own-library handle via dladdr on this function, cached. Works
 * even if the harness never registered a handle. */
/* pthread_once: a second thread used to see "tried" before the handle
 * was stored and died with a false unresolved_dispatch. */
static void *g_own_handle;
static void open_own_handle(void) {
    Dl_info info;
    if (dladdr((void *)open_own_handle, &info) && info.dli_fname)
        g_own_handle = dlopen(info.dli_fname, RTLD_NOW | RTLD_NOLOAD | RTLD_GLOBAL);
}
static void *own_handle(void) {
    static pthread_once_t once = PTHREAD_ONCE_INIT;
    pthread_once(&once, open_own_handle);
    return g_own_handle;
}

static gen_fn try_handle(void *handle, const char *name) {
    if (!handle) return NULL;
    dlerror();
    return (gen_fn)dlsym(handle, name);
}

static gen_fn lookup(uint64_t target, char *name_out, size_t name_sz,
                     const char **via_out) {
    char lower[32], upper[32];
    snprintf(lower, sizeof lower, "L_%012llx", (unsigned long long)target);
    snprintf(upper, sizeof upper, "L_%012llX", (unsigned long long)target);
    void *handles[3] = { g_self_handle, own_handle(), RTLD_DEFAULT };
    const char *vias[3] = { "self_handle", "own_handle", "RTLD_DEFAULT" };
    for (int i = 0; i < 3; i++) {
        gen_fn fn = try_handle(handles[i], lower);
        if (fn) {
            snprintf(name_out, name_sz, "%s", lower);
            *via_out = vias[i];
            return fn;
        }
        if (strcmp(lower, upper) != 0) {
            fn = try_handle(handles[i], upper);
            if (fn) {
                snprintf(name_out, name_sz, "%s", upper);
                *via_out = vias[i];
                return fn;
            }
        }
    }
    snprintf(name_out, name_sz, "%s", lower);
    *via_out = "none";
    return NULL;
}

/* Small open-address cache: dlsym per dispatch is far too slow
 * once init gets past the checkpoint trace. */
#define CACHE_BITS 19 /* 512K slots: 181k lifted fns in 16K cache = constant dlsym thrash */
#define CACHE_SIZE (1u << CACHE_BITS)
static uint64_t g_cache_key[CACHE_SIZE];
static gen_fn g_cache_fn[CACHE_SIZE];

/* Insert-only, probed: overwriting a colliding slot let another
 * thread pair the new key with the old function. */
#define CACHE_PROBES 16
static gen_fn resolve(uint64_t target, const char *kind) {
    unsigned home = (unsigned)((target >> 4) * 2654435761u) &
                    (CACHE_SIZE - 1);
    for (unsigned p = 0; p < CACHE_PROBES; p++) {
        unsigned slot = (home + p) & (CACHE_SIZE - 1);
        uint64_t key = __atomic_load_n(&g_cache_key[slot], __ATOMIC_ACQUIRE);
        if (!key) break;
        if (key != target) continue;
        gen_fn hit = __atomic_load_n(&g_cache_fn[slot], __ATOMIC_ACQUIRE);
        if (!hit) break; /* another thread is still filling it */
        count_dispatch();
        return hit;
    }
    char name[32]; const char *via = "none";
    gen_fn fn = lookup(target, name, sizeof name, &via);
    if (g_dispatch_count < 256)
        fprintf(stderr, "checkpoint %s #%lu target=0x%llx %s=%s via=%s\n",
                kind, g_dispatch_count, (unsigned long long)target, name,
                fn ? "resolved" : "UNRESOLVED", via);
    count_dispatch();
    if (!fn) {
        const char *err = dlerror();
        Dl_info info; const char *fname = "?";
        if (dladdr((void *)resolve, &info) && info.dli_fname)
            fname = info.dli_fname;
        fprintf(stderr,
                "checkpoint FATAL unresolved %s target=0x%llx name=%s "
                "self_handle=%s own_handle=%s lib=%s dlerror=%s "
                "(symbol not defined/exported, or import/vtable "
                "binding not yet wired)\n",
                kind, (unsigned long long)target, name,
                g_self_handle ? "set" : "UNSET",
                own_handle() ? "set" : "UNSET", fname,
                err ? err : "-");
        if (g_cur_cpu) {
            uint64_t *g = (uint64_t *)g_cur_cpu;
            fprintf(stderr,
                    "checkpoint unresolved_forensics tid=%ld kind=%s "
                    "target=0x%llx rip=0x%llx rax=0x%llx rcx=0x%llx "
                    "rdx=0x%llx rbx=0x%llx rsp=0x%llx rbp=0x%llx "
                    "rsi=0x%llx rdi=0x%llx r8=0x%llx r9=0x%llx "
                    "r12=0x%llx r13=0x%llx r14=0x%llx r15=0x%llx\n",
                    (long)syscall(SYS_gettid), kind,
                    (unsigned long long)target,
                    (unsigned long long)g[16], (unsigned long long)g[0],
                    (unsigned long long)g[1], (unsigned long long)g[2],
                    (unsigned long long)g[3], (unsigned long long)g[4],
                    (unsigned long long)g[5], (unsigned long long)g[6],
                    (unsigned long long)g[7], (unsigned long long)g[8],
                    (unsigned long long)g[9], (unsigned long long)g[12],
                    (unsigned long long)g[13], (unsigned long long)g[14],
                    (unsigned long long)g[15]);
            fprintf(stderr, "checkpoint unresolved_stack rsp=0x%llx:",
                    (unsigned long long)g[4]);
            for (int k = 0; k < 16; k++) {
                uint64_t v = 0;
                if (page_mapped(g[4] + k * 8))
                    memcpy(&v, (void *)(uintptr_t)((g[4] + k * 8) &
                                                   0x00ffffffffffffffULL), 8);
                fprintf(stderr, " [%d]=0x%llx%s", k,
                        (unsigned long long)v,
                        target_plausible(v) ? "*" : "");
            }
            fprintf(stderr, "\n");
        }
        fflush(stderr);
        recomp_fatal("unresolved_dispatch");
    }
    for (unsigned p = 0; p < CACHE_PROBES; p++) {
        unsigned slot = (home + p) & (CACHE_SIZE - 1);
        uint64_t empty = 0;
        if (__atomic_compare_exchange_n(&g_cache_key[slot], &empty, target, 0,
                                        __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
            __atomic_store_n(&g_cache_fn[slot], fn, __ATOMIC_RELEASE);
            break;
        }
        if (empty == target) break;
    }
    return fn;
}

static int route_special(void *cpu, uint64_t target) {
    if (target >= IMPORT_BASE && target < IMPORT_END) {
        /* Synthetic VA (IAT slot or vtable slot >=4096): route to the
         * import adapter, and log it in the checkpoint trace -- an
         * unlogged synthetic dispatch left dispatch #22 (streambuf
         * underflow vtable slot) invisible on device. */
        int index = (int)((target - IMPORT_BASE) / 16);
        if (g_dispatch_count < 256)
            fprintf(stderr,
                    "checkpoint dispatch #%lu target=0x%llx "
                    "synthetic_import index=%d %s\n",
                    g_dispatch_count, (unsigned long long)target, index,
                    recomp_import_label(index));
        count_dispatch();
        recomp_call_import(cpu, index);
        return 1;
    }
    /* Registered guest-fn VAs (GetProcAddress 0x7FF2..., DX11 COM
     * vtable slots 0x7FF1..., MF COM 0x7FF38...): bridge into
     * the shim registry. Device 2027-01-02 Vergil loading crash:
     * MF base 0x7FF380000000 was outside the old <0x7FF30 range,
     * guard skip_return_0 x5 then caller 0x1428ba711 null deref.
     * Device #5300 guard-aborted calling the first GetProcAddress
     * result because only IMPORT_BASE was routable. */
    if (target >= 0x7FF100000000ULL && target < 0x7FF400000000ULL) {
        if (g_dispatch_count < 256)
            fprintf(stderr,
                    "checkpoint dispatch #%lu target=0x%llx "
                    "registered_guest_fn\n",
                    g_dispatch_count, (unsigned long long)target);
        count_dispatch();
        if (!recomp_call_registered_guest_fn(cpu, target)) {
            fprintf(stderr,
                    "checkpoint FATAL unregistered guest_fn target=0x%llx\n",
                    (unsigned long long)target);
            fflush(stderr);
            recomp_fatal("unregistered_guest_fn");
        }
        return 1;
    }
    if (target == EXIT_SENTINEL && g_entry_armed) {
        fprintf(stderr, "checkpoint entry_returned via sentinel\n");
        fflush(stderr);
        _longjmp(g_entry_jmp, 1);
    }
    return 0;
}
/* Batch guard (device dispatch #268): target was a garbage qword
 * (x86 code bytes) after _Lockit dtor in use_facet, rcx=guest
 * vtable, rdx=adjustor thunk. A vtable slot read outside its table
 * must stop here with full regs/stack, not dlsym a nonsense symbol
 * and lose the caller. Plausible targets: guest image code,
 * synthetic imports, exit sentinel. Anything else is a layout bug
 * to name, never a guessed jump (rdx candidate is logged only). */
static int target_plausible(uint64_t t) {
    /* Guest code lives in .text only (RVA 0x1000..0x4511c07 for the
     * pinned exe; allow the whole first 0x4600000). A target in
     * .rdata/.data is a vtable/object address called directly --
     * layout bug, guard it with the slot dump below instead of
     * resolving a nonsense L_ symbol. */
    if (t >= 0x140001000ULL && t < 0x144600000ULL) return 1;
    if (t >= IMPORT_BASE && t < IMPORT_END) return 1;
    if (t >= 0x7FF100000000ULL && t < 0x7FF400000000ULL) return 1;
    if (t == EXIT_SENTINEL) return 1;
    return 0;
}

/* Per-thread fault forensics (device dispatch #11950603): after
 * pak patch_008 read + patch_009 INVALID + signal_event, FATAL
 * signal=11 fault_addr=0x9 (null object + byte field 9), same
 * before/after the string-scan batch, so not a string scan. The
 * harness only knew the MAIN thread cpu struct, so the dumped
 * regs (guest_rip=synthetic import, rdi=object) were the waiting
 * main thread's, not the faulting pak thread's -- the actual
 * faulting regs/object were invisible. Register every thread's
 * cpu at dispatch, track last dispatch per thread, and dump all
 * of them (guarded object qwords) from the fault handler. */
#define MAX_THREAD_CPUS 32
/* Per-thread dispatch ring: objdump 0x1427f8500/0x1427f8590 are AK
 * Term destructors gated on flag bytes -- the game is shutting
 * audio down and init never ran, so the gate is why main flow
 * stops before audio init. Main ring (all threads) + wwise ring
 * cannot show the main thread's own last steps. Keep last 64
 * dispatches per thread; dump main_trace (entry thread, 64) +
 * thread_trace (12/thread) at fault. */
#define THREAD_TRACE_SIZE 64
static struct {
    volatile long tid;
    void *cpu;
    unsigned long last_no;
    uint64_t last_target, last_ret;
    unsigned long trace_n;
    struct { unsigned long no; uint64_t target, ret, rcx, rdx; }
        trace[THREAD_TRACE_SIZE];
} g_thread_cpus[MAX_THREAD_CPUS];
static volatile long g_main_tid;
static __thread int g_thread_slot = -1;
static __thread void *g_thread_cpu;
static long host_tid(void) { static __thread long t; if (!t) t=(long)syscall(SYS_gettid); return t; } /* cached: was syscall/dispatch */
static void register_thread_cpu(void *cpu, unsigned long no,
                                uint64_t target, uint64_t ret) {
    if (g_thread_cpu != cpu || g_thread_slot < 0) {
        long tid = host_tid();
        int slot = -1;
        for (int i = 0; i < MAX_THREAD_CPUS; i++) {
            if (g_thread_cpus[i].tid == tid) { slot = i; break; }
            if (!g_thread_cpus[i].tid &&
                __sync_bool_compare_and_swap(&g_thread_cpus[i].tid, 0, tid)) {
                slot = i; break;
            }
        }
        g_thread_slot = slot;
        g_thread_cpu = cpu;
        if (slot >= 0) g_thread_cpus[slot].cpu = cpu;
    }
    if (g_thread_slot >= 0) {
        __typeof__(g_thread_cpus[0]) *tc = &g_thread_cpus[g_thread_slot];
        tc->last_no = no; tc->last_target = target; tc->last_ret = ret;
        __typeof__(tc->trace[0]) *e =
            &tc->trace[tc->trace_n++ % THREAD_TRACE_SIZE];
        e->no = no; e->target = target; e->ret = ret;
        uint64_t *g = (uint64_t *)cpu; e->rcx = g[1]; e->rdx = g[2];
    }
}
static int page_mapped(uint64_t addr) {
    /* Android TBI: top byte is a tag, untag before probing. */
    addr &= 0x00ffffffffffffffULL;
    if (addr < 0x10000ULL) return 0;
    long ps = sysconf(_SC_PAGESIZE);
    if (ps <= 0) ps = 4096;
    unsigned char vec = 0;
    return mincore((void *)(uintptr_t)(addr & ~(uint64_t)(ps - 1)),
                   (size_t)ps, &vec) == 0;
}
static void dump_obj_qwords(const char *name, uint64_t base) {
    if (!page_mapped(base)) {
        fprintf(stderr, "checkpoint fault_obj %s=0x%llx unmapped\n",
                name, (unsigned long long)base);
        return;
    }
    fprintf(stderr, "checkpoint fault_obj %s=0x%llx qwords:", name,
            (unsigned long long)base);
    for (int i = 0; i < 16; i++) {
        uint64_t v = 0;
        if (page_mapped(base + i * 8))
            memcpy(&v, (void *)(uintptr_t)((base + i * 8) &
                                           0x00ffffffffffffffULL), 8);
        fprintf(stderr, " [%d]=0x%llx", i, (unsigned long long)v);
    }
    fprintf(stderr, "\n");
}
static void dump_thread_trace(int slot, unsigned long keep,
                              const char *tag) {
    __typeof__(g_thread_cpus[0]) *tc = &g_thread_cpus[slot];
    unsigned long n = tc->trace_n;
    unsigned long from = n > keep ? n - keep : 0;
    for (unsigned long i = from; i < n; i++) {
        __typeof__(tc->trace[0]) *e = &tc->trace[i % THREAD_TRACE_SIZE];
        const char *lbl = "";
        if (e->target >= IMPORT_BASE && e->target < IMPORT_END &&
            recomp_import_label)
            lbl = recomp_import_label(
                (int)((e->target - IMPORT_BASE) / 16));
        fprintf(stderr,
                "checkpoint %s tid=%ld #%lu target=0x%llx%s%s ret=0x%llx "
                "rcx=0x%llx rdx=0x%llx\n",
                tag, tc->tid, e->no, (unsigned long long)e->target,
                lbl && *lbl ? " " : "", lbl ? lbl : "",
                (unsigned long long)e->ret,
                (unsigned long long)e->rcx,
                (unsigned long long)e->rdx);
    }
}
void recomp_dump_main_trace(void) {
    fprintf(stderr, "checkpoint main_trace main_tid=%ld\n", g_main_tid);
    for (int i = 0; i < MAX_THREAD_CPUS; i++)
        if (g_thread_cpus[i].tid && g_thread_cpus[i].tid == g_main_tid)
            dump_thread_trace(i, THREAD_TRACE_SIZE, "main_trace");
    for (int i = 0; i < MAX_THREAD_CPUS; i++)
        if (g_thread_cpus[i].tid && g_thread_cpus[i].tid != g_main_tid)
            dump_thread_trace(i, 12, "thread_trace");
    fflush(stderr);
}
void recomp_dump_fault_forensics(long fault_tid, uint64_t fault_addr) {
    fprintf(stderr,
            "checkpoint fault_forensics fault_tid=%ld fault_addr=0x%llx\n",
            fault_tid, (unsigned long long)fault_addr);
    for (int i = 0; i < MAX_THREAD_CPUS; i++) {
        long tid = g_thread_cpus[i].tid;
        uint64_t *g = (uint64_t *)g_thread_cpus[i].cpu;
        /* CPU structs live on guest-thread stacks/heap and are freed
         * at thread exit; slots are never cleared. Dereferencing a
         * dead thread's cpu in the fault dump is a teardown UAF
         * (host_fault sig11 fault_addr=heap, threads exiting). */
        if (!tid || !g || !page_mapped((uint64_t)(uintptr_t)g)) continue;
        fprintf(stderr,
                "checkpoint fault_thread tid=%ld%s cpu=%p rip=0x%llx "
                "last_dispatch=#%lu target=0x%llx ret=0x%llx "
                "rax=0x%llx rcx=0x%llx rdx=0x%llx rbx=0x%llx "
                "rsp=0x%llx rbp=0x%llx rsi=0x%llx rdi=0x%llx "
                "r8=0x%llx r9=0x%llx r10=0x%llx r14=0x%llx r15=0x%llx\n",
                tid, tid == fault_tid ? " FAULTING" : "", (void *)g,
                (unsigned long long)g[16], g_thread_cpus[i].last_no,
                (unsigned long long)g_thread_cpus[i].last_target,
                (unsigned long long)g_thread_cpus[i].last_ret,
                (unsigned long long)g[0], (unsigned long long)g[1],
                (unsigned long long)g[2], (unsigned long long)g[3],
                (unsigned long long)g[4], (unsigned long long)g[5],
                (unsigned long long)g[6], (unsigned long long)g[7],
                (unsigned long long)g[8], (unsigned long long)g[9],
                (unsigned long long)g[10], (unsigned long long)g[14],
                (unsigned long long)g[15]);
        if (tid == fault_tid) {
            /* The null+9 object itself is gone; dump the objects
             * the faulting thread was holding so the owner field
             * that stayed null is named in one run. */
            dump_obj_qwords("rdi", g[7]);
            dump_obj_qwords("rcx", g[1]);
            dump_obj_qwords("rax", g[0]);
            dump_obj_qwords("rbx", g[3]);
            dump_obj_qwords("r14", g[14]);
            dump_obj_qwords("r13", g[13]);
            dump_obj_qwords("r12", g[12]);
            dump_obj_qwords("r15", g[15]);
            fprintf(stderr, "checkpoint fault_stack rsp=0x%llx:",
                    (unsigned long long)g[4]);
            for (int k = 0; k < 16; k++) {
                uint64_t v = 0;
                if (page_mapped(g[4] + k * 8))
                    memcpy(&v, (void *)(uintptr_t)((g[4] + k * 8) &
                                                   0x00ffffffffffffffULL), 8);
                fprintf(stderr, " [%d]=0x%llx%s", k,
                        (unsigned long long)v,
                        target_plausible(v) ? "*" : "");
            }
            fprintf(stderr, "\n");
        }
    }
    /* Tail-proof summary (device tail 2026-12-26): the user can
     * only send the last ~40 lines, and the FAULTING thread line
     * + rdi/rcx/rax objects printed FIRST were cut off, leaving
     * fault_obj rbx=0x340000723612ec90 (stack ptr, top tag byte
     * 0xb4 corrupted to 0x34) + stack rets 0x14172ebb7 /
     * 0x140a8bac8 + non-faulting tids 10047-10054. Repeat the
     * faulting thread compactly LAST so one tail names it. */
    for (int i = 0; i < MAX_THREAD_CPUS; i++) {
        if (g_thread_cpus[i].tid != fault_tid || !g_thread_cpus[i].cpu ||
            !page_mapped((uint64_t)(uintptr_t)g_thread_cpus[i].cpu))
            continue;
        uint64_t *g = (uint64_t *)g_thread_cpus[i].cpu;
        fprintf(stderr,
                "checkpoint fault_summary tid=%ld FAULTING "
                "fault_addr=0x%llx rip=0x%llx last_dispatch=#%lu "
                "target=0x%llx ret=0x%llx rax=0x%llx rcx=0x%llx "
                "rdx=0x%llx rbx=0x%llx rsp=0x%llx rdi=0x%llx "
                "r8=0x%llx r9=0x%llx r12=0x%llx r13=0x%llx r14=0x%llx r15=0x%llx\n",
                fault_tid, (unsigned long long)fault_addr,
                (unsigned long long)g[16], g_thread_cpus[i].last_no,
                (unsigned long long)g_thread_cpus[i].last_target,
                (unsigned long long)g_thread_cpus[i].last_ret,
                (unsigned long long)g[0], (unsigned long long)g[1],
                (unsigned long long)g[2], (unsigned long long)g[3],
                (unsigned long long)g[4], (unsigned long long)g[7],
                (unsigned long long)g[8], (unsigned long long)g[9],
                (unsigned long long)g[12], (unsigned long long)g[13],
                (unsigned long long)g[14], (unsigned long long)g[15]);
    }
    fflush(stderr);
}

static unsigned long g_dispatch_recoveries;
/* Self-referential dummy: every qword points back to the dummy,
 * so [rax+8], [[rax+8]+8], ... stay mapped for callers that
 * dereference a recovered/null return (see guard_target). */
static uint64_t dispatch_dummy_addr(void) {
    /* 64KB: a caller reading [rax+0x400] on the old 512B dummy
     * would segfault past it -- same crash class, bigger offset.
     * Atomic once-init: two threads racing the old lazy fill
     * could hand out a half-zero dummy, nested deref addr=0x8. */
    static uint64_t g_dispatch_dummy[8192];
    static int g_dispatch_dummy_state; /* 0=empty 1=filling 2=ready */
    int expected = 0;
    if (__atomic_compare_exchange_n(&g_dispatch_dummy_state, &expected, 1,
                                    0, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
        /* Hybrid dummy (device 2027-01-01, lib 3c558c5, demon
         * animation presents9960): all-self dummy survived the
         * nested deref, then caller 0x1427b7650 faulted
         * addr=0xac00ff0000aaac -- numeric/count fields read as
         * host pointer poison downstream math. First 8 qwords
         * self (vtable/ptr chain [rax+8], [[rax+8]+8]), rest
         * zero (counts/indices/flags read empty). Recovery,
         * not root: objdump 0x1427b6900-0x1427b6c00 +
         * 0x1427b7600-0x1427b7800 still owed. */
        for (int i = 0; i < 8192; i++)
            g_dispatch_dummy[i] = i < 8
                ? (uint64_t)(uintptr_t)g_dispatch_dummy : 0;
        __atomic_store_n(&g_dispatch_dummy_state, 2, __ATOMIC_RELEASE);
    } else {
        while (__atomic_load_n(&g_dispatch_dummy_state, __ATOMIC_ACQUIRE) != 2)
            ;
    }
    return (uint64_t)(uintptr_t)g_dispatch_dummy;
}
/* Returns 1 when the implausible target was recovered (skip the
 * call, return 0 to the stacked caller) instead of aborting the
 * whole app. Device 2026-12-31 (lib 0823a14, Turnip, presents
 * 10920, Nero picture back max_rgb=249): dispatch #492621824
 * target=0x202444c6060a1fb4 = instruction bytes at
 * [0x141c97b70+0x38]; rcx object slot[0]=0x141c97b70 is a .text
 * function address where a vtable was expected, caller
 * 0x1429ec3cc / 0x142b7a93a. The object layout root needs
 * objdump 0x1429ec300-0x1429ec400 + 0x141c97b70, but one bad
 * virtual call must not kill a running game: same recovery
 * contract as sig11_recover (return 0, callee-saved untouched,
 * rsp popped, rip=ret), logged rate-limited, cap 1M then fatal
 * so a tight retry loop still surfaces honestly. */
/* Diagnostic: with the flag file present no fault is skipped or
 * papered over, so the log ends at the FIRST bad pointer instead of a
 * later crash caused by an earlier "recovery". */
static int strict_mode(void) {
    static int mode; /* 0 unknown, 1 normal, 2 strict */
    int m = __atomic_load_n(&mode, __ATOMIC_RELAXED);
    if (!m) {
        m = access("/sdcard/Download/dmc5-app/strict", F_OK) == 0 ? 2 : 1;
        __atomic_store_n(&mode, m, __ATOMIC_RELAXED);
        fprintf(stderr, "checkpoint strict=%s\n", m == 2 ? "on" : "off");
    }
    return m == 2;
}
static int guard_target(void *cpu, uint64_t target, const char *kind) {
    if (target_plausible(target)) return 0;
    {
        uint64_t *g = (uint64_t *)cpu;
        uint64_t ret = 0;
        /* Guard must not segfault itself on a pattern/garbage rsp:
         * range check alone passes unmapped heap-pattern values. */
        if (g[4] > 0x10000ULL && page_mapped(g[4]) &&
            page_mapped(g[4] + 7))
            memcpy(&ret, (void *)(uintptr_t)g[4], 8);
        if (!strict_mode() && ret && ret != EXIT_SENTINEL &&
            target_plausible(ret)) {
            unsigned long n = __atomic_add_fetch(
                &g_dispatch_recoveries, 1, __ATOMIC_RELAXED);
            /* Device 2027-01-01 (lib 5fb8b39, presents6630,
             * prologue cutscene): bad target 0xffff273e, ret
             * 0x1427b6b7d, skip_return_0 crashed instantly at
             * [rax+8] in L_0001427B6950 (addr=0x8) -- this caller
             * dereferences the return value. Return a zeroed dummy
             * for this caller only; other callers keep return 0
             * (proven past the Nero point 2026-12-31). Recovery,
             * not root: bad-target source needs objdump
             * 0x1427b6900-0x1427b6c00. */
            /* Device 2027-01-01 (lib 49ed166, presents7080):
             * zeroed dummy still crashed addr=0x8 in same caller
             * (+0x20 later) -- nested deref of a zero field.
             * Self-referential dummy: every qword points back to
             * the dummy, so [rax+8], [[rax+8]+8], ... stay mapped. */
            /* Widened 2027-01-02 (lib eceb7d8, DLC loaded 31/31,
             * presents6960): same chain faulted in the outer
             * caller 0x1427b7650, so dummy return covers the whole
             * proven region, not only the inner caller. */
            int dummy = ret >= 0x1427b6900ULL && ret < 0x1427b7800ULL;
            if (n <= 32 || (n & 0xffffUL) == 0)
                fprintf(stderr,
                        "checkpoint dispatch_recover count=%lu kind=%s "
                        "target=0x%llx rax=0x%llx rcx=0x%llx rdx=0x%llx "
                        "r8=0x%llx r9=0x%llx rbx=0x%llx rdi=0x%llx "
                        "ret=0x%llx action=%s\n",
                        n, kind, (unsigned long long)target,
                        (unsigned long long)g[0],
                        (unsigned long long)g[1],
                        (unsigned long long)g[2],
                        (unsigned long long)g[8],
                        (unsigned long long)g[9],
                        (unsigned long long)g[3],
                        (unsigned long long)g[7],
                        (unsigned long long)ret,
                        dummy ? "skip_return_dummy" : "skip_return_0");
            if (n > (1UL << 20)) recomp_fatal("dispatch_recover_cap");
            g[0] = dummy ? dispatch_dummy_addr() : 0;
            g[16] = ret;   /* rip = caller continuation */
            g[4] += 8;     /* pop return address */
            return 1;
        }
    }
    uint64_t *g = (uint64_t *)cpu;
    fprintf(stderr,
            "checkpoint FATAL dispatch_guard %s #%lu target=0x%llx "
            "rax=0x%llx rcx=0x%llx rdx=0x%llx rbx=0x%llx rsp=0x%llx "
            "rbp=0x%llx rsi=0x%llx rdi=0x%llx r8=0x%llx r9=0x%llx\n",
            kind, g_dispatch_count, (unsigned long long)target,
            (unsigned long long)g[0], (unsigned long long)g[1],
            (unsigned long long)g[2], (unsigned long long)g[3],
            (unsigned long long)g[4], (unsigned long long)g[5],
            (unsigned long long)g[6], (unsigned long long)g[7],
            (unsigned long long)g[8], (unsigned long long)g[9]);
    /* Object/vtable forensics: dump [rax]/[rcx] and, when either
     * points into guest .rdata (a vtable) or host tables, its first
     * 16 slots -- settles slot-offset vs object-vs-vtable confusion
     * (dispatch #268: rcx=guest vtable 0x14451faf8, rax=facet) in
     * one run instead of another objdump round trip. */
    const char *rn[2] = {"rax", "rcx"};
    for (int r = 0; r < 2; r++) {
        uint64_t base = g[r == 0 ? 0 : 1];
        if (base < 0x10000ULL) continue;
        fprintf(stderr, "checkpoint dispatch_guard %s_obj=0x%llx slots:",
                rn[r], (unsigned long long)base);
        for (int i = 0; i < 16; i++) {
            uint64_t v = 0;
            memcpy(&v, (void *)(uintptr_t)(base + i * 8), 8);
            fprintf(stderr, " [%d]=0x%llx", i, (unsigned long long)v);
        }
        fprintf(stderr, "\n");
    }
    for (int i = 0; i < 8; i++) {
        uint64_t v = 0;
        if (g[4]) memcpy(&v, (void *)(uintptr_t)(g[4] + i * 8), 8);
        fprintf(stderr, "checkpoint dispatch_guard stack[%d]=0x%llx%s\n",
                i, (unsigned long long)v,
                target_plausible(v) ? " plausible" : "");
    }
    /* Caller context one-liner (2026-12-30 instant crash: guard
     * skip_return_obj fed uninitialized obj to caller
     * 0x1416cb1af, slot[2]=string dispatch). Plausible stack
     * return addresses name the caller chain in one grep. */
    fprintf(stderr, "checkpoint dispatch_guard callers:");
    for (int i = 0; i < 16; i++) {
        uint64_t v = 0;
        if (g[4]) memcpy(&v, (void *)(uintptr_t)(g[4] + i * 8), 8);
        if (target_plausible(v))
            fprintf(stderr, " [%d]=0x%llx", i, (unsigned long long)v);
    }
    fprintf(stderr, "\n");
    fflush(stderr);
    recomp_fatal("dispatch_guard");
    return 0;
}
/* Win64 ABI enforcement at every dispatch boundary (device #68):
 * caller 0x1424a4c80 kept the dest wstring `this` in a callee-saved
 * register across the extract sequence (guest 0x140035710, use_facet,
 * _Lock/_Unlock imports, mid-function aliases) and called
 * basic_string append/assign 0x1424a6150 with rcx=0x40, fault 0x5c.
 * The import adapter already restores callee-saved regs, but a
 * guest-to-guest dispatch restored nothing: one lifted callee whose
 * prologue/epilogue (or mid-function alias entry) mishandles a saved
 * register silently corrupts every caller above it. The ABI says a
 * callee preserves rbx,rbp,rsi,rdi,r12-r15,xmm6-15, so enforce it
 * here for guest and import targets alike, and log the boundary
 * that actually clobbered (first 32) so the device run names it.
 * Only on a normal return (rip == stacked return address, rsp
 * popped by 8..0x88 for ret/ret-imm): SEH/fiber targets
 * move rsp+rip themselves and keep their restored regs. A target
 * that falls through without ret (rsp/rip untouched) gets its
 * return address popped here instead of leaking rsp by 8 into the
 * caller's frame slots. */
static unsigned long g_callee_saved_restores;
/* Tail-jump trampoline (user fix_tail_jump concept, hardened):
 * dispatch_jmp only records the jump and generated code returns
 * immediately, so run_guest performs it in this same host frame.
 * A guest loop split across two lifted functions (cleanup loop at
 * rip=0x1424cf394) no longer adds a host frame per iteration.
 *
 * Call-loop leak (device 2026-12-27, dispatch #12194603,
 * rip=0x1424cf223, fault_addr exactly cpu-0x4000298 = the whole
 * 64MB host stack, r12=0x6b08 iterations): the loop body CALLS a
 * callee (dispatch) whose subtree exits by tail-jumping to the
 * caller's continuation. The innermost run_guest executed that
 * continuation, the next iteration called again from there, and
 * every iteration leaked the call_target+run_guest+generated
 * frames below -- they only pop when guest code returns without
 * a pending jump, which a loop never does. 513k dispatches /
 * ~27k iterations consumed 64MB (~2.4KB per iteration).
 *
 * Fix: each run_guest frame records the guest rsp at its call
 * boundary (entry_rsp, pointing at the return address). At a
 * dispatch_jmp, guest rsp R says which guest frames are already
 * popped: a host frame with entry_rsp < R belongs to a guest
 * frame that no longer exists, so unwind to the
 * innermost frame with entry_rsp >= R (never past the outermost
 * frame for this cpu, never across a cpu boundary -- a callback
 * on a fresh guest stack has an unrelated rsp) and execute the
 * jump there. Jump within the current guest frame (R <=
 * entry_rsp) keeps the old record-and-return path. Abandoned
 * call_target frames skip callee-saved restore: the guest
 * callee already ran its epilogue before jumping out, so guest
 * regs are the guest's own (the restore only compensates lifter
 * bugs on a normal ret, which this path never took).
 * Depth guard: a dispatch_jmp reached outside any run_guest
 * (direct callback entry) executes the old recursive path
 * instead of leaving a stale pending jump for an unrelated
 * later call on this thread. */
static __thread uint64_t g_tail_target;
static __thread int g_tail_from_jmp;
static __thread unsigned long g_tail_hops;
static unsigned long g_tail_unwinds;
struct tramp_frame {
    jmp_buf jb;
    uint64_t entry_rsp;
    void *cpu;
    unsigned depth;
    struct tramp_frame *prev;
    /* Callee-saved snapshot at frame entry (= caller values at
     * dispatch): captured continuations restore these, since
     * their dispatch call_target frames are unwound over. */
    uint64_t saved[8];
    unsigned char xmm[10][16];
};
static __thread struct tramp_frame *g_tramp_top;
/* Explicit continuation stack (device 2026-12-27, dispatch
 * #12174243, rip=0x1424cf223, fault_addr exactly cpu-0x40002a8 =
 * whole 64MB host stack again, tail_trampoline hops=1): the loop
 * back-edge is NOT a dispatch_jmp shape on device -- link_entry
 * never ran postprocess/compile, so dispatch+return chunks were
 * never converted (fixed in link_entry.sh), and any remaining
 * call-shape loop (push ret; dispatch; rip=next) still recurses
 * one host chain per iteration. Root fix for every shape: when
 * dispatch depth reaches 256, collapse the host chain to a
 * shallow frame (depth <=32, same cpu) and capture every
 * intermediate continuation ([entry_rsp] ret addr) plus this
 * call's continuation on a heap stack; run_guest's loop then
 * executes target, then continuations in LIFO order as guest
 * rsp returns to each call level. Genuine deep recursion keeps
 * exact semantics (continuations execute on unwind); loop leaks
 * prune stale continuations when guest rsp has moved past them.
 * Host depth is bounded regardless of guest transfer shape. */
struct cont_frame {
    uint64_t ret;
    uint64_t call_rsp;
    uint64_t saved[8];
    unsigned char xmm[10][16];
    int restore;
    void *cpu;
    void *owner; /* resume tramp_frame whose loop executes it */
};
static __thread struct cont_frame *g_cont;
static __thread size_t g_cont_n, g_cont_cap;
static unsigned long g_stack_collapses;
static const int kContSaved[] = {3, 5, 6, 7, 12, 13, 14, 15};
static void push_cont(void *cpu, uint64_t ret, uint64_t call_rsp,
                      int restore, void *owner,
                      const struct tramp_frame *snap) {
    if (g_cont_n == g_cont_cap) {
        size_t cap = g_cont_cap ? g_cont_cap * 2 : 1024;
        struct cont_frame *p =
            (struct cont_frame *)realloc(g_cont, cap * sizeof *p);
        if (!p) { fprintf(stderr, "checkpoint FATAL cont stack OOM\n");
                  fflush(stderr); recomp_fatal("cont_stack_oom"); }
        g_cont = p; g_cont_cap = cap;
    }
    struct cont_frame *c = &g_cont[g_cont_n++];
    uint64_t *g = (uint64_t *)cpu;
    c->ret = ret; c->call_rsp = call_rsp; c->restore = restore;
    c->cpu = cpu; c->owner = owner;
    if (restore && snap) {
        memcpy(c->saved, snap->saved, sizeof c->saved);
        memcpy(c->xmm, snap->xmm, sizeof c->xmm);
    } else if (restore) {
        for (int i = 0; i < 8; i++) c->saved[i] = g[kContSaved[i]];
        memcpy(c->xmm, (char *)cpu + 184 + 6 * 16, sizeof c->xmm);
    }
}
static void call_target(void *cpu, uint64_t target, const char *kind);
static void run_guest(gen_fn fn, void *cpu, uint64_t *last,
                      uint64_t entry_rsp) {
    struct tramp_frame frame;
    frame.entry_rsp = entry_rsp;
    frame.cpu = cpu;
    frame.prev = g_tramp_top;
    frame.depth = frame.prev ? frame.prev->depth + 1 : 1;
    if (!frame.prev) g_tail_target = 0; /* drop stale */
    g_tramp_top = &frame;
    if (_setjmp(frame.jb) == 0)
        fn(cpu);
    /* Resumed by longjmp from dispatch_jmp / stack collapse:
     * g_tail_target holds the jump to execute in this frame, and
     * the explicit continuation stack holds captured call
     * continuations to execute as guest rsp returns to them. */
    int cont_executed = 0;
    for (;;) {
        g_cur_cpu = cpu;
        uint64_t *g = (uint64_t *)cpu;
        if (g_tail_target) {
            uint64_t t = g_tail_target;
            g_tail_target = 0;
            /* Jumped straight to a captured continuation: consume
             * it, or it would execute a second time on return. */
            if (g_tail_from_jmp && g_cont_n &&
                g_cont[g_cont_n - 1].cpu == cpu &&
                g_cont[g_cont_n - 1].ret == t &&
                g[4] >= g_cont[g_cont_n - 1].call_rsp)
                g_cont_n--;
            g_tail_from_jmp = 0;
            g_last_dispatch = t;
            g_last_dispatch_no = g_dispatch_count;
            if (last) *last = t;
            g[16] = t;
            unsigned long hops = ++g_tail_hops;
            if (hops == 1 || hops % 1000000 == 0)
                fprintf(stderr, "checkpoint tail_trampoline hops=%lu "
                                "target=0x%llx\n", hops,
                        (unsigned long long)t);
            if (!route_special(cpu, t))
                resolve(t, "dispatch_jmp")(cpu);
            continue;
        }
        if (!g_cont_n || g_cont[g_cont_n - 1].cpu != cpu) break;
        if (g[16] == EXIT_SENTINEL) { g_cont_n = 0; break; }
        struct cont_frame *top = &g_cont[g_cont_n - 1];
        if (top->owner != &frame) {
            /* Only the owning resume frame executes its captured
             * continuations; nested loops returning normally must
             * not consume them out of order. If the owner frame is
             * no longer in the tramp chain (SEH over it),
             * the continuation is dead: prune. */
            int alive = 0;
            for (struct tramp_frame *f = &frame; f; f = f->prev)
                if ((void *)f == top->owner) { alive = 1; break; }
            if (alive) break;
            g_cont_n--;
            continue;
        }
        if (g[4] > top->call_rsp + 0x88 &&
            g[4] >= frame.entry_rsp) {
            g_cont_n--; /* guest unwound past owner level: stale */
            continue;
        }
        /* Execute next captured continuation in LIFO order. Guest
         * rsp may still be deeper than call_rsp (inline host
         * unwind skipped captured levels): reset rsp to the
         * continuation's level, ret slot popped. */
        struct cont_frame c = *top;
        g_cont_n--;
        cont_executed = 1;
        if (g[4] < c.call_rsp + 8) g[4] = c.call_rsp + 8;
        if (c.restore) {
            for (int i = 0; i < 8; i++) g[kContSaved[i]] = c.saved[i];
            memcpy((char *)cpu + 184 + 6 * 16, c.xmm, sizeof c.xmm);
        }
        g_tail_target = c.ret;
        g_tail_from_jmp = 0;
    }
    /* Explicit machine drained in this frame: guest has returned
     * to this frame's level, so rsp is its ret slot popped, even
     * if captured continuations left rsp deeper. Parked callers
     * below then unwind normally instead of leaking ret slots. */
    if (cont_executed && !g_cont_n &&
        ((uint64_t *)cpu)[4] < frame.entry_rsp + 8 &&
        frame.entry_rsp - ((uint64_t *)cpu)[4] < 0x100000)
        ((uint64_t *)cpu)[4] = frame.entry_rsp + 8;
    g_tramp_top = frame.prev;
}
/* Permanent sig11 recovery (2026-12-30, user: fix permanently).
 * Site guards (c79c0, a25660, 58a760) each cover one faulting
 * function; the next pattern/null deref in any other guest
 * function still kills the app. Root pattern source on our side
 * is fixed in heap_alloc (zero-fill, no 0xCD), but guest-side
 * sentinel fills (stack buffer 0xc8c8..., menu 0x8080...) and
 * empty container lookups (c79c0 rax=0) remain until objdump
 * proves each caller. So every guest dispatch boundary is a
 * recovery point: a SIGSEGV/SIGBUS on a null, repeated-byte
 * pattern, or non-canonical address inside a dispatched guest
 * function returns 0 to its caller (callee-saved restored, rsp
 * popped, rip=ret) instead of killing the process. Faults on
 * plausible addresses, and faults outside guest dispatch, chain
 * to the previous handler unchanged -- real corruption still
 * crashes honestly with forensics. Every recovery is logged
 * (first 32 + 1/65536) with target/ret/fault so the site stays
 * visible; this is recovery, not a root claim per site. */
struct recover_frame {
    sigjmp_buf jb;
    volatile uint64_t fault;
    uint64_t target, ret, entry_rsp;
    struct tramp_frame *tramp_top;
    struct recover_frame *prev;
};
static __thread struct recover_frame *g_recover_top;
static unsigned long g_sig11_recoveries;
static struct sigaction g_recover_old[2];
static int fault_addr_recoverable(uint64_t a) {
    /* Low corrupted pointer (device 2027-01-01, lib 7b196c3,
     * Turnip, presents 8460, Nero picture max_rgb=255): sig11
     * addr=0x2dd5c5a5, faulting rip=0x1428b4cb7 ret same,
     * rdx=0x2dd5c535, rcx obj qwords[0]=0x2dd5c535 -- a small
     * hash/int field dereferenced as pointer+0x70. Guest image
     * starts 0x140000000, host heap/stack/libs are 0x6f..0x80..,
     * so no valid mapping lives below the guest image; same
     * bad-object class as null/pattern. Recovery, not layout
     * root: objdump 0x1428b4a80-0x1428b4d00 still owed. */
    if (a < 0x140000000ULL) return 1;          /* null/low corrupted */
    if (a >= 0x800000000000ULL) return 1;      /* non-canonical */
    /* Corrupted mid-range pointer (device 2026-12-31, lib
     * c74b903, Turnip, presents 11040 past the 10920 dispatch
     * crash): sig11 addr=0x3d445d99f0 in guest fn 0x1429ec440
     * (ret 0x142a2576d), rax=0x3d445d99c8, rcx obj
     * qwords[0]=0x5b445d99c8 -- a mangled heap pointer, neither
     * guest image (0x140000000..0x150000000) nor host
     * stack/heap/libs (0x6f00000000..0x8000000000 on device).
     * No mapping can live in 0x200000000..0x6000000000 here, so
     * a deref there is the same bad-object class as null/pattern
     * and recovers the same way; plausible host/guest faults
     * still crash honestly. Recovery, not object-layout root:
     * objdump 0x1429ec300-0x1429ec500 + 0x142a25660-0x142a25800
     * still owed. */
    if (a >= 0x200000000ULL && a < 0x6000000000ULL) return 1;
    /* Sentinel 0xaaac class (device 2027-01-02 run_6, lib
     * 14d7f99, presents16260): scoped recovery fired 5x on
     * 0xac00ff0000aaac, then same chain faulted 0xff0000aaac --
     * same mangled sentinel, but mid-range so not recoverable
     * and the app died. Low 32 bits 0x0000aaac with any high
     * bits is that sentinel, never a mapping. Recovery, not
     * root: objdump 0x1427b6900-0x1427b7800 still owed. */
    if ((a & 0xffffffffULL) == 0x0000aaacULL) return 1;
    uint64_t b = a & 0xffULL;
    if (a == b * 0x0101010101010101ULL) return 1; /* pattern fill */
    if ((a >> 48) == ((a >> 40) & 0xffULL) * 0x101ULL &&
        (a & 0xffffULL) < 0x1000ULL) return 1; /* pattern + offset */
    return 0;
}
static void on_recover_fault(int sig, siginfo_t *si, void *uc) {
    (void)uc;
    uint64_t addr = si ? (uint64_t)(uintptr_t)si->si_addr : 0;
    struct recover_frame *rf = g_recover_top;
    if ((sig == SIGSEGV || sig == SIGBUS) && rf &&
        fault_addr_recoverable(addr)) {
        rf->fault = addr;
        /* In fast mode jb has no signal mask, so unblock here. */
        sigset_t set;
        sigemptyset(&set);
        sigaddset(&set, sig);
        pthread_sigmask(SIG_UNBLOCK, &set, NULL);
        siglongjmp(rf->jb, 1);
    }
    /* Not ours: restore previous handler and re-fault into it. */
    sigaction(sig, &g_recover_old[sig == SIGBUS ? 1 : 0], NULL);
}
static void install_recover_handler(void) {
    static int installed;
    /* Read first: a CAS per guest call is a contended write. */
    if (__atomic_load_n(&installed, __ATOMIC_ACQUIRE)) return;
    if (!__sync_bool_compare_and_swap(&installed, 0, 1)) return;
    struct sigaction sa;
    memset(&sa, 0, sizeof sa);
    sa.sa_sigaction = on_recover_fault;
    sa.sa_flags = SA_SIGINFO | SA_ONSTACK;
    sigemptyset(&sa.sa_mask);
    sigaction(SIGSEGV, &sa, &g_recover_old[0]);
    sigaction(SIGBUS, &sa, &g_recover_old[1]);
    fprintf(stderr, "checkpoint sig11_recover handler installed\n");
    fflush(stderr);
}
/* Fast calls skip the per-call syscall and shared atomic. On device
 * (2026-12-31, lib df586c0) that exposed guest thread races: 32+
 * sig11 recoveries at presents 9180 (0 before), black cutscene, then
 * a hang at the logo. So the old, slower sync is the default and the
 * fast one is opt-in by flag file. */
static unsigned long g_sync_seq;
/* Batched sync (2027-01-01 gameplay presents9720 fps10.7,
 * frame75-126ms bridge29-51ms, dispatch ~941k/present):
 * __sync_fetch_and_add on one shared counter per dispatch
 * bounces a cache line between all guest threads millions of
 * times a second. Publish in blocks of 256 per thread with a
 * seq-cst fence at each publish; shim locks keep their own
 * real synchronization. Fast flag still skips it entirely. */
static inline void sync_dispatch(void) {
    static __thread unsigned n;
    if ((++n & 255u) == 0) {
        __atomic_thread_fence(__ATOMIC_SEQ_CST);
        __sync_fetch_and_add(&g_sync_seq, 256);
    }
}
static int fast_calls(void) {
    static int mode; /* 0 unknown, 1 safe, 2 fast */
    static __thread int tls_mode; /* freeze batch: atomic load/dispatch */
    if (tls_mode) return tls_mode == 2;
    int m = __atomic_load_n(&mode, __ATOMIC_RELAXED);
    if (!m) {
        m = access("/sdcard/Download/dmc5-app/fast_calls", F_OK) == 0 ? 2 : 1;
        __atomic_store_n(&mode, m, __ATOMIC_RELAXED);
        fprintf(stderr, "checkpoint call_sync=%s\n", m == 2 ? "fast" : "safe");
    }
    tls_mode = m;
    return m == 2;
}
static void call_target(void *cpu, uint64_t target, const char *kind) {
    const int fast = fast_calls();
    if (fast) __atomic_thread_fence(__ATOMIC_SEQ_CST);
    else sync_dispatch();
    g_cur_cpu = cpu;
    uint64_t *g = (uint64_t *)cpu;
    static const int kSaved[] = {3, 5, 6, 7, 12, 13, 14, 15};
    static const char *kSavedName[] = {"rbx", "rbp", "rsi", "rdi",
                                       "r12", "r13", "r14", "r15"};
    uint64_t saved[8];
    for (int i = 0; i < 8; i++) saved[i] = g[kSaved[i]];
    /* cpu layout: gpr[16] rip flags[6] xmm[16] -> xmm at byte 184 */
    unsigned char saved_xmm[10][16];
    memcpy(saved_xmm, (char *)cpu + 184 + 6 * 16, sizeof saved_xmm);
    uint64_t entry_rsp = g[4];
    uint64_t ret_addr = 0;
    if (entry_rsp) memcpy(&ret_addr, (void *)(uintptr_t)entry_rsp, 8);
    unsigned long dispatch_no = g_dispatch_count;
    {
        unsigned long seq = g_ring_seq++;
        /* Forensic ring: 96B write/dispatch rotating 12KB/thread
         * evicted guest data at 941k dispatches/frame (audit
         * 2027-01-02). Exact while boot forensics need it, then
         * sample 1/8; fault dump still names recent boundaries. */
        if (dispatch_no > 65536 && (seq & 63)) goto ring_done;
        {
        __typeof__(g_ring[0]) *e = &g_ring[seq % RING_SIZE];
        e->seq = seq; e->no = dispatch_no; e->tid = host_tid();
        e->target = target;
        register_thread_cpu(cpu, dispatch_no, target, ret_addr);
        e->ret = ret_addr; e->rcx = g[1]; e->rdx = g[2];
        e->r8 = g[8]; e->r9 = g[9]; e->rsp = entry_rsp;
        e->rbx = g[3]; e->rdi = g[7];
        /* Boot-time audio trace only: stop after 64K hits, it was a
         * shared atomic plus a table scan on every audio call. */
        if ((ww_range(target) || ww_range(ret_addr)) && g_ww_seq < 65536) {
            unsigned long ws = __sync_fetch_and_add(&g_ww_seq, 1);
            __typeof__(g_ww_ring[0]) *w = &g_ww_ring[ws % WW_RING_SIZE];
            w->seq = ws; w->no = dispatch_no; w->tid = host_tid();
            w->target = target; w->ret = ret_addr;
            w->rcx = g[1]; w->rdx = g[2]; w->r8 = g[8]; w->r9 = g[9];
            /* First-seen Wwise target immediate log (cap 64): dump
             * only fires at fault, guard may remove fault. */
            static uint64_t seen[64]; static unsigned seen_n;
            int dup = 0;
            for (unsigned i = 0; i < seen_n; i++)
                if (seen[i] == target) { dup = 1; break; }
            if (!dup && seen_n < 64) {
                seen[seen_n++] = target;
                fprintf(stderr,
                        "checkpoint wwise_dispatch_first #%lu target=0x%llx "
                        "ret=0x%llx rcx=0x%llx rdx=0x%llx r8=0x%llx\n",
                        dispatch_no, (unsigned long long)target,
                        (unsigned long long)ret_addr,
                        (unsigned long long)g[1],
                        (unsigned long long)g[2],
                        (unsigned long long)g[8]);
                fflush(stderr);
            }
        }
        }
        ring_done:;
    }
    /* Normalize entry candidate: faulting path-normalize body is
     * 0x142533400..0x142533570 (supplied objdump), entry just below
     * it. Log args + caller stack for dispatches into that window
     * so one run names the entry and what string it was fed. */
    static unsigned long g_norm_entry_logs;
    if (target >= 0x142533000ULL && target < 0x142533400ULL &&
        g_norm_entry_logs++ < 16) {
        fprintf(stderr,
                "checkpoint normalize_entry #%lu target=0x%llx ret=0x%llx "
                "rcx=0x%llx rdx=0x%llx r8=0x%llx r9=0x%llx rbx=0x%llx "
                "rdi=0x%llx rsp=0x%llx\n",
                dispatch_no, (unsigned long long)target,
                (unsigned long long)ret_addr, (unsigned long long)g[1],
                (unsigned long long)g[2], (unsigned long long)g[8],
                (unsigned long long)g[9], (unsigned long long)g[3],
                (unsigned long long)g[7], (unsigned long long)entry_rsp);
        log_narrow("normalize_arg_rcx", g[1]);
        log_narrow("normalize_arg_rdx", g[2]);
        log_narrow("normalize_arg_r8", g[8]);
        log_narrow("normalize_arg_r9", g[9]);
        for (int i = 0; i < 16; i++) {
            uint64_t v = 0;
            if (entry_rsp) memcpy(&v, (void *)(uintptr_t)(entry_rsp + i * 8), 8);
            fprintf(stderr, "checkpoint normalize_caller_stack[%d]=0x%llx%s\n",
                    i, (unsigned long long)v,
                    target_plausible(v) ? " plausible" : "");
        }
        fflush(stderr);
    }
    /* Device #5485: after WinHttpCheckPlatform, guest fn 0x142533720
     * faulted at +0xe dereferencing [rax+8] with rax=0, rcx having
     * become 0x147de7010. Dump the entry object and the two globals
     * involved so one run names which pointer was never initialized
     * (diagnostic only; no masking of the null). */
    if (target == 0x142533720ULL) {
        fprintf(stderr,
                "checkpoint winhttp_next #%lu ret=0x%llx rcx=0x%llx "
                "rdx=0x%llx r8=0x%llx r9=0x%llx rsp=0x%llx\n",
                dispatch_no, (unsigned long long)ret_addr,
                (unsigned long long)g[1], (unsigned long long)g[2],
                (unsigned long long)g[8], (unsigned long long)g[9],
                (unsigned long long)entry_rsp);
        const uint64_t bases[3] = {g[1], 0x147dbf6d0ULL, 0x147de7010ULL};
        for (int b = 0; b < 3; b++) {
            fprintf(stderr, "checkpoint winhttp_next_obj[%d] base=0x%llx:",
                    b, (unsigned long long)bases[b]);
            for (int i = 0; i < 8; i++) {
                uint64_t v = 0;
                if (bases[b] > 0x10000 && bases[b] < 0x800000000000ULL)
                    memcpy(&v, (void *)(uintptr_t)(bases[b] + i * 8), 8);
                fprintf(stderr, " [%d]=0x%llx", i, (unsigned long long)v);
            }
            fprintf(stderr, "\n");
        }
        fflush(stderr);
    }
    uint64_t entry_rcx = g[1], entry_rdx = g[2], entry_r8 = g[8],
             entry_r9 = g[9];
    /* cpu rip (offset 128) is only updated by generated code at call
     * sites, so a fault inside a shim reported a stale guest_rip
     * (device #92: rip=0x1424a4cf7, long before the istream import).
     * Stamp the dispatch target; the import adapter overwrites it
     * with the return address on normal shim return. */
    g[16] = target;
    /* Device #994: argv argc=1 correct, yet the wide option scan
     * 0x1424a3f00 ran rcx=stack rdx=rcx+0x338 (103 entries, first
     * null, rsi=103, rbp=rcx). Dump the scan range + return address
     * so one run names the caller call site and whether the range
     * is the argv table, a caller vector, or a clobbered count. */
    if (target == 0x1424a3f00ULL) {
        uint64_t begin = g[1], end = g[2];
        fprintf(stderr,
                "checkpoint argv_scan #%lu ret=0x%llx begin=0x%llx "
                "end=0x%llx count=%lld rbx=0x%llx rbp=0x%llx "
                "rsi=0x%llx rdi=0x%llx r15=0x%llx entries:",
                dispatch_no, (unsigned long long)ret_addr,
                (unsigned long long)begin, (unsigned long long)end,
                (long long)((int64_t)(end - begin) / 8),
                (unsigned long long)g[3], (unsigned long long)g[5],
                (unsigned long long)g[6], (unsigned long long)g[7],
                (unsigned long long)g[15]);
        for (int i = 0; i < 8 && begin + i * 8 < end; i++) {
            uint64_t v = 0;
            memcpy(&v, (void *)(uintptr_t)(begin + i * 8), 8);
            fprintf(stderr, " [%d]=0x%llx", i, (unsigned long long)v);
        }
        fprintf(stderr, "\n");
        /* Name what the entries point at: first wide chars of the
         * first few entries settle file-line vs environ vs argv. */
        for (int i = 0; i < 4 && begin + i * 8 < end; i++) {
            uint64_t v = 0;
            memcpy(&v, (void *)(uintptr_t)(begin + i * 8), 8);
            fprintf(stderr, "checkpoint argv_scan_str [%d]=0x%llx \"",
                    i, (unsigned long long)v);
            if (v > 0x10000 && v < 0x800000000000ULL) {
                for (int k = 0; k < 32; k++) {
                    uint16_t ch = 0;
                    memcpy(&ch, (void *)(uintptr_t)(v + k * 2), 2);
                    if (!ch) break;
                    fputc(ch >= 0x20 && ch < 0x7f ? (int)ch : '.', stderr);
                }
            }
            fprintf(stderr, "\"\n");
        }
        /* Device #1001: empty configs/runtime.args found (size 0),
         * yet slot 0 stayed null: caller copies argv[1..] only when
         * argc>1 and embedded defaults start at slot 1, so the scan
         * derefs null before any option. A null entry can never
         * match the "-..." option being searched; point it at an
         * empty wide string instead of faulting. */
        {
            static const uint16_t empty_wide = 0;
            unsigned fixed = 0;
            for (uint64_t p = begin; p + 8 <= end && p < begin + 0x10000;
                 p += 8) {
                uint64_t v = 0;
                memcpy(&v, (void *)(uintptr_t)p, 8);
                if (!v) {
                    v = (uint64_t)(uintptr_t)&empty_wide;
                    memcpy((void *)(uintptr_t)p, &v, 8);
                    fixed++;
                }
            }
            if (fixed)
                fprintf(stderr,
                        "checkpoint argv_scan_null_fix count=%u\n", fixed);
        }
        fflush(stderr);
    }
    if (dispatch_no < 256)
        fprintf(stderr,
                "checkpoint dispatch_regs %s #%lu target=0x%llx "
                "rcx=0x%llx rdx=0x%llx r8=0x%llx r9=0x%llx "
                "rbx=0x%llx rbp=0x%llx rsi=0x%llx rdi=0x%llx "
                "rsp=0x%llx ret=0x%llx\n",
                kind, dispatch_no, (unsigned long long)target,
                (unsigned long long)g[1], (unsigned long long)g[2],
                (unsigned long long)g[8], (unsigned long long)g[9],
                (unsigned long long)g[3], (unsigned long long)g[5],
                (unsigned long long)g[6], (unsigned long long)g[7],
                (unsigned long long)entry_rsp,
                (unsigned long long)ret_addr);
    /* Wwise Term guard (device 2026-12-27, seq0-109): gate sequence
     * proves sink init was NEVER attempted (no xaudio load, only WMI
     * survey), yet scheduler runs AK Term 0x1427feae0 which derefs
     * [rdi+0x68] audio-device object = null, fault rip=0x1427feb6b.
     * Real AK Term on uninitialized engine is a no-op; guard exactly
     * that: field68==0 -> return 0 without executing teardown.
     * Audio stays unproven; wwise_dispatch summary names init path. */
    if (target == 0x1427feae0ULL) {
        uint64_t obj = ptr_plausible(g[7]) ? g[7] : 0x147e67860ULL;
        uint64_t field = 0;
        memcpy(&field, (void *)(uintptr_t)(obj + 0x68), 8);
        if (!field) {
            static unsigned long g_term_guards;
            fprintf(stderr,
                    "checkpoint wwise_term_guard #%lu count=%lu obj=0x%llx "
                    "field68=0 ret=0x%llx rcx=0x%llx rdx=0x%llx\n",
                    dispatch_no, ++g_term_guards,
                    (unsigned long long)obj,
                    (unsigned long long)ret_addr,
                    (unsigned long long)g[1], (unsigned long long)g[2]);
            fflush(stderr);
            g[0] = 0; g[4] = entry_rsp + 8; g[16] = ret_addr;
            return;
        }
    }
    /* Resource-entry sig11 guard (device 2026-12-29, prev run
     * presents~960 shader=1048): caller 0x1425888f0 passes
     * rcx=[rdi] where rdi is a resource-table entry whose qword[0]
     * is hash-like data (0x2b054798ef99a93), and 0x14258a760
     * derefs [rcx+0xa0] -> sig11 addr=0xb054798ef99b33. Earlier
     * same-region crash target=0x14258cb50 faulted on pattern
     * 0x80808080808088. A non-canonical rcx can never be a valid
     * object for these two entry points, so skip the call and
     * return 0 instead of killing loading; log every skip with
     * the entry qwords so the count/object stay visible. This is
     * a bypass, not the root: why qword[0] holds hash data where
     * a pointer is expected still needs the caller objdump. */
    if (!strict_mode() &&
        (target == 0x14258a760ULL || target == 0x14258cb50ULL) &&
        (g[1] < 0x10000ULL || g[1] >= 0x800000000000ULL)) {
        static unsigned long g_sig11_guards;
        uint64_t q0 = 0, q1 = 0, q2 = 0, q3 = 0;
        if (ptr_plausible(g[7])) {
            memcpy(&q0, (void *)(uintptr_t)g[7], 8);
            memcpy(&q1, (void *)(uintptr_t)(g[7] + 8), 8);
            memcpy(&q2, (void *)(uintptr_t)(g[7] + 16), 8);
            memcpy(&q3, (void *)(uintptr_t)(g[7] + 24), 8);
        }
        fprintf(stderr,
                "checkpoint sig11_guard #%lu count=%lu target=0x%llx "
                "rcx=0x%llx rdx=0x%llx rdi=0x%llx ret=0x%llx "
                "entry_qwords=%llx,%llx,%llx,%llx\n",
                dispatch_no, ++g_sig11_guards,
                (unsigned long long)target, (unsigned long long)g[1],
                (unsigned long long)g[2], (unsigned long long)g[7],
                (unsigned long long)ret_addr, (unsigned long long)q0,
                (unsigned long long)q1, (unsigned long long)q2,
                (unsigned long long)q3);
        fflush(stderr);
        g[0] = 0; g[4] = entry_rsp + 8; g[16] = ret_addr;
        return;
    }
    /* Menu-transition null-lookup guard (device 2026-12-29/30,
     * presents~3120 and again 6840 after save create): entry
     * 0x1424c79c0(rcx=obj, rdx=0x145828500 static descriptor)
     * subcalls 0x1424c8f50, then inline lookup after ret
     * 0x1424c7a34 yields rax=0 and [rax+8] faults at
     * 0x1424c7a6e. Fault object vtable=0x144520c18, qwords[1..9]
     * all zero (fresh object, lookup source never populated).
     * The 54fbc4b subret dummy guard fired 0 times: null is
     * inline, not the subcall return. Skip exactly this
     * fresh-object shape and return the object; log every skip
     * plus first entries of any shape so the next log proves
     * whether the guard fired and what successful entries look
     * like. Bypass, not root: why the lookup source is empty
     * still needs objdump 0x1424c79c0-0x1424c7c00. */
    /* Pattern-pointer crash (device 2026-12-30, lib 7be3394,
     * presents7560 draw107478, after main menu): caller
     * 0x142a21909 calls 0x142a25660(rcx=0, rdx=0xc8c8..c8);
     * prior calls same caller rdx=0 succeed, crash call rdx is
     * a 0xc8 fill pattern and [rdx+8] faults rip 0x142a25675
     * rax=rcx=-1. Skip only non-canonical/pattern rdx, return
     * -1 (the value already in rax/rcx at fault). Bypass:
     * why caller passes pattern needs objdump
     * 0x142a21880-0x142a21940 + 0x142a25660-0x142a25700. */
    if (!strict_mode() && target == 0x142a25660ULL &&
        (g[2] == 0xc8c8c8c8c8c8c8c8ULL ||
         g[2] == 0x8080808080808080ULL ||
         (g[2] >> 48) == 0xc8c8ULL)) {
        static unsigned long g_a25660_guards;
        if (++g_a25660_guards <= 32 || (g_a25660_guards % 65536) == 0)
            fprintf(stderr,
                    "checkpoint sig11_guard_a25660 count=%lu rcx=0x%llx "
                    "rdx=0x%llx ret=0x%llx action=skip_return_-1\n",
                    g_a25660_guards, (unsigned long long)g[1],
                    (unsigned long long)g[2],
                    (unsigned long long)ret_addr);
        fflush(stderr);
        g[0] = ~0ULL; g[4] = entry_rsp + 8; g[16] = ret_addr;
        return;
    }
    if (target == 0x1424c79c0ULL) {
        /* Repeat-call evidence 2026-12-30 (lib 52d12a6): guard
         * fired 5x, then SAME obj 0x700d808240 desc 0x145828500
         * crashed rip 0x1424c7a6e rax=0 -- object mutated after
         * first skip (qwords[2]=0x57, qwords[10]=obj+8), so the
         * exact fresh shape missed the repeat call.
         * BUT ab44a6a skipping ALL tracked/mutated repeats caused
         * instant crash: early init callers (ret 0x1416cb15c-224)
         * execute c79c0 successfully to initialize the object;
         * skipping returned the uninitialized obj, caller loaded
         * [obj]=0x144520c18 (type descriptor, not vtable) and
         * dispatched slot[2]=UTF-16 string 0x680054004d0056.
         * Return semantics: skip_return_obj is only tolerated by
         * the fresh-shape callers proven in 52d12a6. So: skip
         * fresh shape only, let mutated/tracked repeats EXECUTE
         * (they init/succeed), except the proven menu-crash
         * caller ret in [0x1404f5000,0x1404f5100) where the
         * mutated repeat (q2=0x57) null-derefs. Bypass, not root:
         * lookup source still needs objdump 0x1424c79c0-7c00. */
        static unsigned long g_c79c0_logs, g_c79c0_guards, g_c79c0_repeats;
        static uint64_t g_c79c0_tracked[64][2];
        static unsigned g_c79c0_tracked_n;
        /* Hot lookup (~1000/frame gameplay): with skip OFF and
         * the sampled entry log not due, the qword scan +
         * tracked scan + unconditional fflush(stderr) below
         * were pure garbage. Count known-desc, execute. */
        static int c79c0_skip_on = -1;
        if (c79c0_skip_on < 0) {
            const char *e = getenv("DMC5RT_SKIP_C79C0");
            c79c0_skip_on = e && e[0] == '1';
        }
        int c79c0_early = 0;
        if (!c79c0_skip_on) {
            static unsigned long g_c79c0_known_fast;
            int known = g[2] == 0x145828500ULL ||
                        g[2] == 0x145464720ULL;
            if (known) g_c79c0_known_fast++;
            if (g_c79c0_logs >= 32 &&
                !(known && (g_c79c0_known_fast % 65536) == 0))
                c79c0_early = 1;
        }
        if (!c79c0_early) {
        uint64_t q[11] = {0};
        if (ptr_plausible(g[1]) && page_mapped(g[1]) &&
            page_mapped(g[1] + 80))
            for (int i = 0; i < 11; i++)
                memcpy(&q[i], (void *)(uintptr_t)(g[1] + i * 8), 8);
        int fresh = q[0] == 0x144520c18ULL;
        for (int i = 1; i < 10; i++) if (q[i]) fresh = 0;
        int mutated = q[0] == 0x144520c18ULL && !q[1];
        for (int i = 3; i < 10; i++) if (q[i]) mutated = 0;
        int known_desc = g[2] == 0x145828500ULL || g[2] == 0x145464720ULL;
        int tracked = 0;
        for (unsigned i = 0; i < g_c79c0_tracked_n && i < 64; i++)
            if (g_c79c0_tracked[i][0] == g[1] && g_c79c0_tracked[i][1] == g[2])
                tracked = 1;
        static unsigned long g_c79c0_known;
        if (known_desc) g_c79c0_known++;
        /* 2026-12-30 menu run: known-desc sampling every 256 still
         * flooded 5837 entry lines (352k menu-caller skips) and
         * buried the crash tail. First 32 total, then 1/65536. */
        if (g_c79c0_logs < 32 ||
            (known_desc && (g_c79c0_known % 65536) == 0))
            fprintf(stderr,
                    "checkpoint c79c0_entry #%lu count=%lu guards=%lu repeats=%lu "
                    "rcx=0x%llx rdx=0x%llx ret=0x%llx fresh=%d mutated=%d tracked=%d "
                    "qwords=%llx,%llx,%llx,%llx,%llx,%llx\n",
                    dispatch_no, ++g_c79c0_logs, g_c79c0_guards, g_c79c0_repeats,
                    (unsigned long long)g[1],
                    (unsigned long long)g[2],
                    (unsigned long long)ret_addr, fresh, mutated, tracked,
                    (unsigned long long)q[0], (unsigned long long)q[1],
                    (unsigned long long)q[2], (unsigned long long)q[3],
                    (unsigned long long)q[4], (unsigned long long)q[10]);
        int menu_caller = ret_addr >= 0x1404f5000ULL &&
                          ret_addr < 0x1404f5100ULL;
        /* Skipping c79c0 is a bypass, not a fix: OFF unless
         * DMC5RT_SKIP_C79C0=1, so the first real fault is visible. */
        if (c79c0_skip_on && known_desc && q[0] == 0x144520c18ULL &&
            (fresh || (menu_caller && (mutated || tracked)))) {
            if (tracked) {
                g_c79c0_repeats++;
                if (g_c79c0_repeats <= 32 || (g_c79c0_repeats % 65536) == 0)
                    fprintf(stderr,
                            "checkpoint sig11_guard_c79c0_repeat count=%lu obj=0x%llx "
                            "desc=0x%llx ret=0x%llx q2=0x%llx action=skip_return_obj\n",
                            g_c79c0_repeats, (unsigned long long)g[1],
                            (unsigned long long)g[2],
                            (unsigned long long)ret_addr,
                            (unsigned long long)q[2]);
            } else {
                g_c79c0_guards++;
                if (g_c79c0_tracked_n < 64) {
                    g_c79c0_tracked[g_c79c0_tracked_n][0] = g[1];
                    g_c79c0_tracked[g_c79c0_tracked_n][1] = g[2];
                    g_c79c0_tracked_n++;
                }
                fprintf(stderr,
                        "checkpoint sig11_guard_c79c0 count=%lu obj=0x%llx "
                        "desc=0x%llx ret=0x%llx mutated=%d tracked_n=%u action=skip_return_obj\n",
                        g_c79c0_guards, (unsigned long long)g[1],
                        (unsigned long long)g[2],
                        (unsigned long long)ret_addr, mutated, g_c79c0_tracked_n);
            }
            fflush(stderr);
            /* 2026-12-30 auto-assist crash (presents7140, New Game
             * menu reached, sig11 addr=0x8080808080808088 after
             * NEXT): menu caller ret 0x1404f5060 was skipped
             * 352,281 times returning the descriptor-typed obj;
             * qwords[2] cycles ASCII-range values per call, so this
             * is a hot lookup whose result the caller dereferences
             * -- returning obj feeds it the wrong type and the
             * unpopulated fields surface downstream as the 0x8080
             * pattern deref. Return a zeroed dummy entry instead:
             * caller reads empty fields, not descriptor data.
             * Fresh-shape callers keep obj (proven tolerated).
             * Bypass, not root: lookup source/objdump still owed. */
            static uint64_t g_c79c0_dummy[8192]; /* zeroed; 64KB so field reads past 512B stay mapped */
            g[0] = menu_caller ? (uint64_t)(uintptr_t)g_c79c0_dummy
                               : g[1];
            g[4] = entry_rsp + 8; g[16] = ret_addr;
            return;
        }
        }
    }
    uint64_t last_target = target;
    /* Arm sig11 recovery for guest targets only (imports/shims
     * faulting on pattern data are our bug, crash honestly). */
    struct recover_frame rf;
    /* Guest .text only: synthetic import/COM (0x7FF1...) targets
     * are host shim code; recovering their faults hid the null-pp
     * DXVK deref above as an infinite retry freeze (count 9-20,
     * same target/ret) instead of an honest crash with forensics. */
    /* Recovery is OFF unless DMC5RT_RECOVER=1: returning 0 from a
     * faulted guest function leaves half-updated objects and held
     * locks behind, so later crashes hide the first real fault. */
    static int recover_on = -1;
    if (recover_on < 0) {
        const char *e = getenv("DMC5RT_RECOVER");
        recover_on = e && e[0] == '1';
    }
    /* Scoped recovery always-on for the proven demon-animation
     * chain (device 2027-01-02, lib eceb7d8, DLC 31/31 loaded,
     * presents6960 shader4352): dispatch_recover ret
     * 0x1427b6b7d dummy + b69e0 nullret dummy, then outer caller
     * rip 0x1427b76b6 faulted addr=0xac00ff0000aaac
     * rbx=0xaaac00ff0000aaac rcx=0x146 r14=0x63 -- identical
     * addr/rip class as 2027-01-01 presents9960/10297 runs.
     * Dummy variants (zero/self/hybrid) all reached this fault,
     * so feeding the loop a dummy is not enough: arm sig11
     * recovery for dispatches into/out of 0x1427b6900-0x1427b7800
     * regardless of DMC5RT_RECOVER. Only fault_addr_recoverable
     * addresses recover (this addr is non-canonical); plausible
     * faults still crash honestly. Recovery returns the dummy
     * (below), not 0, since this caller dereferences returns.
     * Recovery, not root: objdump 0x1427b6900-0x1427b7800 owed. */
    /* Vergil DLC open chain (device 2027-01-02, lib e5d70da,
     * presents8580, DLC 31/31 exact_folder): app_fault sig=11
     * addr=0x0 in L_0001428BD1A0, ring chain 1428b8e80 ->
     * 1428bdb90 -> 1428bc010 -> 1428bb250 (rdi=0) -> 1428bd1a0.
     * Different chain from demon 1427b; same null-deref class.
     * Scoped recovery returns dummy. Recovery, not root:
     * objdump 0x1428bb000-0x1428be000 owed. */
    int scoped_recover = !strict_mode() && (
        (target >= 0x1427b6900ULL && target < 0x1427b7800ULL) ||
        (ret_addr >= 0x1427b6900ULL && ret_addr < 0x1427b7800ULL) ||
        (target >= 0x1428b000ULL && target < 0x1428c000ULL) ||
        (ret_addr >= 0x1428b000ULL && ret_addr < 0x1428c000ULL));
    int recoverable = ((recover_on && !strict_mode()) || scoped_recover) &&
                      target >= 0x140001000ULL &&
                      target < 0x144600000ULL;
    uint64_t lock_mark = (recoverable && recomp_lock_journal_mark)
                             ? recomp_lock_journal_mark() : 0;
    volatile int recovered = 0;
    if (recoverable) {
        install_recover_handler();
        rf.fault = 0; rf.target = target; rf.ret = ret_addr;
        rf.entry_rsp = entry_rsp; rf.tramp_top = g_tramp_top;
        rf.prev = g_recover_top;
        g_recover_top = &rf;
        if (sigsetjmp(rf.jb, !fast) != 0) recovered = 1;
    }
    if (!recovered) {
        if (!route_special(cpu, target))
            run_guest(resolve(target, kind), cpu, &last_target, entry_rsp);
    }
    if (recoverable) g_recover_top = rf.prev;
    if (recovered) {
        /* Abandoned host frames (run_guest/tramp) between here and
         * the fault: restore tramp chain, drop pending tail jump.
         * Captured continuations owned by abandoned frames are
         * pruned by run_guest's owner-alive check. */
        g_tramp_top = rf.tramp_top;
        g_tail_target = 0; g_tail_from_jmp = 0;
        unsigned long n =
            __atomic_add_fetch(&g_sig11_recoveries, 1, __ATOMIC_RELAXED);
        if (n <= 32 || (n % 65536) == 0)
            fprintf(stderr,
                    "checkpoint sig11_recover count=%lu target=0x%llx "
                    "ret=0x%llx fault=0x%llx rip=0x%llx host_tid=%ld "
                    "rcx=0x%llx rdx=0x%llx r8=0x%llx "
                    "action=%s\n",
                    n, (unsigned long long)target,
                    (unsigned long long)ret_addr,
                    (unsigned long long)rf.fault,
                    (unsigned long long)g[16], host_tid(),
                    (unsigned long long)entry_rcx,
                    (unsigned long long)entry_rdx,
                    (unsigned long long)entry_r8,
                    scoped_recover ? "scoped_return_dummy"
                                   : "return_0");
        fflush(stderr);
        if (recomp_lock_journal_rollback)
            recomp_lock_journal_rollback(lock_mark);
        if (n > (1UL << 20)) recomp_fatal("sig11_recover_cap");
        for (int i = 0; i < 8; i++) g[kSaved[i]] = saved[i];
        memcpy((char *)cpu + 184 + 6 * 16, saved_xmm, sizeof saved_xmm);
        g[0] = scoped_recover ? dispatch_dummy_addr() : 0;
        g[4] = entry_rsp + 8; g[16] = ret_addr;
        return;
    }
    /* Null-return deref (device 2027-01-01, lib a87514b,
     * gameplay presents7740 fps7.9): dispatch_recover already
     * returned the dummy at ret 0x1427b6b7d, then the same
     * caller called 0x1427b69e0(rcx=obj, rdx=r8=0x70182c4048,
     * r9=0x70182c6fa0) which returned rax=0 and the continuation
     * at 0x1427b69aa faulted [rax+8] addr=0x8 in L_0001427B6950.
     * Narrow site only: this exact target+ret returning null
     * gets the self-referential dummy; the other 69e0 caller
     * (ret 0x1427b7528, count args) is untouched. Recovery, not
     * root: why 69e0 returns null needs objdump
     * 0x1427b6900-0x1427b6c00. */
    if (!strict_mode() &&
        target == 0x1427b69e0ULL && ret_addr == 0x1427b69aaULL &&
        g[0] == 0) {
        static unsigned long g_b69e0_nullret;
        unsigned long n = __atomic_add_fetch(&g_b69e0_nullret, 1,
                                             __ATOMIC_RELAXED);
        if (n <= 32 || (n & 0xffffUL) == 0)
            fprintf(stderr,
                    "checkpoint sig11_guard_b69e0_nullret count=%lu "
                    "ret=0x%llx action=return_dummy\n",
                    n, (unsigned long long)ret_addr);
        if (n <= 32 || (n & 0xffffUL) == 0) fflush(stderr);
        g[0] = dispatch_dummy_addr();
    } else if (target == 0x1427b69e0ULL && g[0] == 0) {
        /* Same-class evidence: other 69e0 callers returning null
         * (e.g. ret 0x1427b7528) keep null -- dummy there is
         * unproven -- but log rate-limited so a future crash at
         * that continuation is attributable in one run. */
        static unsigned long g_b69e0_nullret_other;
        unsigned long n = __atomic_add_fetch(
            &g_b69e0_nullret_other, 1, __ATOMIC_RELAXED);
        if (n <= 8 || (n & 0xffffUL) == 0)
            fprintf(stderr,
                    "checkpoint b69e0_nullret_other count=%lu "
                    "ret=0x%llx action=keep_null\n",
                    n, (unsigned long long)ret_addr);
    }
    /* Lifted ret is `rsp += 8; return;` -- it does NOT set rip to
     * the popped return address (the caller sets rip=next after
     * dispatch). Requiring rip==ret_addr made this restore dead
     * code for every guest-to-guest call: device rerun dispatch
     * #68 rcx=0x40 again with no callee_saved_restore log. A
     * normal return is rsp popped by 8..0x88 (ret/ret-imm) and
     * rip not the exit sentinel; SEH move rsp to another
     * frame, outside that window. */
    int normal = ret_addr && g[16] != EXIT_SENTINEL &&
                 g[4] >= entry_rsp + 8 && g[4] <= entry_rsp + 8 + 0x80;
    /* rsp back at the ret slot = callee returned to caller level
     * without popping (fallthrough chunk, or explicit-stack
     * machine drained in a collapsed frame): pop it here. rip
     * need not equal last_target after captured continuations. */
    int fallthrough = ret_addr && g[4] == entry_rsp;
    if (recoverable && recomp_lock_journal_commit)
        recomp_lock_journal_commit(lock_mark);
    if (!normal && !fallthrough) return; /* SEH: regs are theirs */
    if (fallthrough) {
        g[4] = entry_rsp + 8;
        g[16] = ret_addr;
        if (g_callee_saved_restores < 32)
            fprintf(stderr,
                    "checkpoint fallthrough_return %s #%lu target=0x%llx "
                    "rsp popped, rip=0x%llx\n",
                    kind, dispatch_no, (unsigned long long)target,
                    (unsigned long long)ret_addr);
    }
    /* Null-return guard REMOVED 2026-12-29 (run_2_kky6, lib
     * 54fbc4b): sig11_guard_nullret fired 0 times, crash repeated
     * at same rip 0x1424c7a6e rax=0 -- subcall rax was non-null,
     * null comes from inline lookup after 0x1424c7a34. Guard was
     * in the wrong place; logger cap also exhausted early.
     * Stable restore: no per-call logger/guard here. */
    /* Normalize underflow guard (device #5341..#5372, same fault
     * every run): memmove call at 0x14253352f, next insn
     * mov [rsp+rbx+0x20],0 at 0x142533534. Empty input buffer makes
     * the length math produce rbx=-(rsp+0x20), rcx=0, r8=0, fault
     * writing the terminator at address 0. Registry/SetupDi sources
     * are now correct yet input stays empty, so guard here: log
     * args/buffer/caller stack, and when rbx is not a plausible
     * buffer index, set it to the real buffer length (filling a
     * synthetic driver-store path when empty, like the synthetic
     * SetupDi adapter) so the terminator lands inside the buffer. */
    if (ret_addr == 0x142533534ULL) {
        static unsigned long g_norm_logs;
        uint64_t buf = entry_rdx;
        if (g_norm_logs++ < 8) {
            fprintf(stderr,
                    "checkpoint normalize_guard #%lu rcx=0x%llx rdx=0x%llx "
                    "r8=0x%llx r9=0x%llx rbx=0x%llx rdi=0x%llx rsp=0x%llx\n",
                    dispatch_no, (unsigned long long)entry_rcx,
                    (unsigned long long)entry_rdx,
                    (unsigned long long)entry_r8,
                    (unsigned long long)entry_r9,
                    (unsigned long long)saved[0],
                    (unsigned long long)saved[3],
                    (unsigned long long)entry_rsp);
            log_narrow("normalize_buffer", buf);
            for (int i = 0; i < 16; i++) {
                uint64_t v = 0;
                memcpy(&v, (void *)(uintptr_t)(entry_rsp + i * 8), 8);
                fprintf(stderr,
                        "checkpoint normalize_caller_stack[%d]=0x%llx%s\n",
                        i, (unsigned long long)v,
                        target_plausible(v) ? " plausible" : "");
            }
        }
        if (saved[0] > 0x3ffULL && ptr_plausible(buf)) {
            size_t len = 0;
            while (len < 0x3ff &&
                   ((unsigned char *)(uintptr_t)buf)[len]) len++;
            if (!len) {
                static const char synth[] =
                    "C:/Windows/System32/DriverStore/FileRepository/"
                    "adreno825";
                memcpy((void *)(uintptr_t)buf, synth, sizeof synth);
                len = sizeof synth - 1;
            }
            fprintf(stderr,
                    "checkpoint normalize_underflow_fix rbx=0x%llx->%zu "
                    "buffer=\"%s\"\n",
                    (unsigned long long)saved[0], len,
                    (const char *)(uintptr_t)buf);
            saved[0] = len;
        }
        fflush(stderr);
    }
    for (int i = 0; i < 8; i++) {
        if (g[kSaved[i]] != saved[i]) {
            if (g_callee_saved_restores < 32)
                fprintf(stderr,
                        "checkpoint callee_saved_restore %s #%lu "
                        "target=0x%llx %s 0x%llx->0x%llx\n",
                        kind, dispatch_no, (unsigned long long)target,
                        kSavedName[i], (unsigned long long)g[kSaved[i]],
                        (unsigned long long)saved[i]);
            g_callee_saved_restores++;
            g[kSaved[i]] = saved[i];
        }
    }
    if (memcmp((char *)cpu + 184 + 6 * 16, saved_xmm, sizeof saved_xmm)) {
        if (g_callee_saved_restores < 32)
            fprintf(stderr,
                    "checkpoint callee_saved_restore %s #%lu "
                    "target=0x%llx xmm6-15 restored\n",
                    kind, dispatch_no, (unsigned long long)target);
        g_callee_saved_restores++;
        memcpy((char *)cpu + 184 + 6 * 16, saved_xmm, sizeof saved_xmm);
    }
}
void dispatch(void *cpu, uint64_t target) {
    ensure_tls_slot();
    if (guard_target(cpu, target, "dispatch")) return;
    { /* Shared-global write per dispatch bounced one cache line
       * across all guest threads; publish 1/1024 (heartbeat
       * value approximate, count already batched). */
      static __thread unsigned last_pub;
      if (!(++last_pub & 1023)) {
        g_last_dispatch = target; g_last_dispatch_no = g_dispatch_count;
      } }
    /* Explicit-stack collapse: at depth 256, capture continuations
     * and longjmp to a shallow frame instead of recursing host
     * frames forever (call-shape loop, device #12174243). */
    struct tramp_frame *top = g_tramp_top;
    uint64_t *g = (uint64_t *)cpu;
    if (top && top->cpu == cpu && top->depth >= 8192) { /* 64MB host stack: collapse rarely, not per loop iteration (stall harness_rc=124) */
        uint64_t rsp = g[4];
        uint64_t ret = 0;
        if (rsp > 0x10000 && page_mapped(rsp) && page_mapped(rsp + 7))
            memcpy(&ret, (void *)(uintptr_t)rsp, 8);
        if (ret && ret != EXIT_SENTINEL && target_plausible(ret)) {
            while (g_cont_n && g_cont[g_cont_n - 1].cpu == cpu &&
                   rsp > g_cont[g_cont_n - 1].call_rsp + 0x88)
                g_cont_n--; /* stale continuations, guest moved past */
            struct tramp_frame *resume = top;
            while (resume->prev && resume->prev->cpu == cpu &&
                   resume->depth > 1024)
                resume = resume->prev;
            /* Intermediate frames above resume, innermost first in
             * execution order after this call's continuation:
             * push outermost-intermediate first (LIFO stack). */
            unsigned n = 0;
            for (struct tramp_frame *f = top; f != resume; f = f->prev)
                n++;
            struct tramp_frame **frames =
                (struct tramp_frame **)malloc((n ? n : 1) * sizeof *frames);
            if (!frames) recomp_fatal("collapse_oom");
            unsigned i = 0;
            for (struct tramp_frame *f = top; f != resume; f = f->prev)
                frames[i++] = f; /* innermost .. outermost */
            for (unsigned k = n; k-- > 0;) {
                struct tramp_frame *f = frames[k];
                uint64_t fret = 0;
                if (f->entry_rsp > 0x10000)
                    memcpy(&fret, (void *)(uintptr_t)f->entry_rsp, 8);
                if (fret && fret != EXIT_SENTINEL &&
                    target_plausible(fret))
                    push_cont(cpu, fret, f->entry_rsp, 1, resume, 0); /* snapshot current regs: frame-entry snapshot resets loop counters (r12) -> livelock */
            }
            free(frames);
            push_cont(cpu, ret, rsp, 1, resume, 0);
            g_tail_target = target;
            g_tail_from_jmp = 0;
            unsigned long collapses =
                __sync_fetch_and_add(&g_stack_collapses, 1) + 1;
            if (collapses == 1 || collapses % 1000 == 0)
                fprintf(stderr,
                        "checkpoint stack_collapse collapses=%lu "
                        "depth=%u resume_depth=%u cont=%zu "
                        "target=0x%llx rsp=0x%llx\n",
                        collapses, top->depth, resume->depth,
                        g_cont_n, (unsigned long long)target,
                        (unsigned long long)rsp);
            g_tramp_top = resume;
            _longjmp(resume->jb, 1);
        }
    }
    call_target(cpu, target, "dispatch");
}
/* Call entry with a sentinel return address on the guest stack
 * (rsp at cpu+32); returns 1 if guest returned, 0 if it fell through. */
int recomp_run_entry(void *fn, void *cpu) {
    ensure_tls_slot();
    if (!g_main_tid) {
        g_main_tid = host_tid();
        fprintf(stderr, "checkpoint main_trace entry main_tid=%ld\n",
                g_main_tid);
    }
    uint64_t *rsp = (uint64_t *)((char *)cpu + 32);
    *rsp -= 8;
    *(uint64_t *)(uintptr_t)*rsp = EXIT_SENTINEL;
    g_entry_armed = 1;
    if (_setjmp(g_entry_jmp)) {
        /* Sentinel return unwound over every trampoline frame:
         * drop their (now dead) stack-allocated links. */
        g_entry_armed = 0;
        g_tramp_top = 0;
        g_tail_target = 0;
        g_cont_n = 0;
        return 1;
    }
    if (!g_tramp_top || g_tramp_top->cpu != cpu) g_cont_n = 0;
    run_guest((gen_fn)fn, cpu, 0, *rsp);
    g_entry_armed = 0;
    return 0;
}

void dispatch_jmp(void *cpu, uint64_t target) {
    g_cur_cpu = cpu;
    if (guard_target(cpu, target, "dispatch_jmp")) return;
    struct tramp_frame *top = g_tramp_top;
    if (!top || top->cpu != cpu) {
        /* No trampoline frame to return to: execute now (old path).
         * Tail target ret pops the original caller's return address,
         * so call_target's normal-return check still applies. */
        g_last_dispatch = target; g_last_dispatch_no = g_dispatch_count;
        call_target(cpu, target, "dispatch_jmp");
        return;
    }
    g_tail_target = target;
    g_tail_from_jmp = 1;
    /* Guest rsp above a frame's entry_rsp means that guest frame
     * was already popped (callee jumped to a caller continuation):
     * unwind host frames to the innermost frame still live in
     * guest terms, else each loop iteration leaks a call chain
     * (device dispatch #12194603, 64MB stack exhausted). */
    uint64_t rsp = ((uint64_t *)cpu)[4];
    struct tramp_frame *resume = top;
    while (resume->prev && resume->prev->cpu == cpu &&
           resume->entry_rsp < rsp)
        resume = resume->prev;
    if (resume == top)
        return; /* jump within current guest frame: record only,
                 * generated code returns to run_guest's loop */
    unsigned unwound = top->depth - resume->depth;
    unsigned long unwinds =
        __sync_fetch_and_add(&g_tail_unwinds, 1) + 1;
    if (unwinds == 1 || unwinds % 1000000 == 0)
        fprintf(stderr, "checkpoint tail_unwind unwinds=%lu "
                        "frames=%u target=0x%llx rsp=0x%llx\n",
                unwinds, unwound, (unsigned long long)target,
                (unsigned long long)rsp);
    g_tramp_top = resume;
    _longjmp(resume->jb, 1);
}

#ifdef __cplusplus
}
#endif
