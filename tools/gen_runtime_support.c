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
#ifdef __cplusplus
extern "C" {
#endif

int64_t g_image_delta = 0;

typedef void (*gen_fn)(void *cpu);
#define IMPORT_BASE 0x7f1000000000ULL
#define IMPORT_END  (IMPORT_BASE + 0x100000ULL)
#define EXIT_SENTINEL 0x7f2000000000ULL
extern void recomp_call_import(void *cpu, int index);
extern const char *recomp_import_label(int index);
static jmp_buf g_entry_jmp; static int g_entry_armed;
static unsigned long g_dispatch_count;
static uint64_t g_last_dispatch; static unsigned long g_last_dispatch_no;
uint64_t recomp_last_dispatch(void) { return g_last_dispatch; }
unsigned long recomp_last_dispatch_no(void) { return g_last_dispatch_no; }
static void *g_self_handle;

void recomp_set_self_handle(void *handle) { g_self_handle = handle; }

/* Own-library handle via dladdr on this function, cached. Works
 * even if the harness never registered a handle. */
static void *own_handle(void) {
    static void *cached; static int tried;
    if (!tried) {
        tried = 1;
        Dl_info info;
        if (dladdr((void *)own_handle, &info) && info.dli_fname)
            cached = dlopen(info.dli_fname, RTLD_NOLOAD | RTLD_GLOBAL);
    }
    return cached;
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
#define CACHE_BITS 14
#define CACHE_SIZE (1u << CACHE_BITS)
static uint64_t g_cache_key[CACHE_SIZE];
static gen_fn g_cache_fn[CACHE_SIZE];

static gen_fn resolve(uint64_t target, const char *kind) {
    unsigned slot = (unsigned)((target >> 4) * 2654435761u) &
                    (CACHE_SIZE - 1);
    if (g_cache_fn[slot] && g_cache_key[slot] == target) {
        g_dispatch_count++;
        return g_cache_fn[slot];
    }
    char name[32]; const char *via = "none";
    gen_fn fn = lookup(target, name, sizeof name, &via);
    if (g_dispatch_count < 256)
        fprintf(stderr, "checkpoint %s #%lu target=0x%llx %s=%s via=%s\n",
                kind, g_dispatch_count, (unsigned long long)target, name,
                fn ? "resolved" : "UNRESOLVED", via);
    g_dispatch_count++;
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
        fflush(stderr);
        abort();
    }
    g_cache_key[slot] = target;
    g_cache_fn[slot] = fn;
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
        g_dispatch_count++;
        recomp_call_import(cpu, index);
        return 1;
    }
    if (target == EXIT_SENTINEL && g_entry_armed) {
        fprintf(stderr, "checkpoint entry_returned via sentinel\n");
        fflush(stderr);
        longjmp(g_entry_jmp, 1);
    }
    return 0;
}
void dispatch(void *cpu, uint64_t target) {
    g_last_dispatch = target; g_last_dispatch_no = g_dispatch_count;
    /* cpu rip (offset 128) is only updated by generated code at call
     * sites, so a fault inside a shim reported a stale guest_rip
     * (device #92: rip=0x1424a4cf7, long before the istream import).
     * Stamp the dispatch target; the import adapter overwrites it
     * with the return address on normal shim return. */
    ((uint64_t *)cpu)[16] = target;
    if (route_special(cpu, target)) return;
    resolve(target, "dispatch")(cpu);
}
/* Call entry with a sentinel return address on the guest stack
 * (rsp at cpu+32); returns 1 if guest returned, 0 if it fell through. */
int recomp_run_entry(void *fn, void *cpu) {
    uint64_t *rsp = (uint64_t *)((char *)cpu + 32);
    *rsp -= 8;
    *(uint64_t *)(uintptr_t)*rsp = EXIT_SENTINEL;
    g_entry_armed = 1;
    if (setjmp(g_entry_jmp)) { g_entry_armed = 0; return 1; }
    ((gen_fn)fn)(cpu);
    g_entry_armed = 0;
    return 0;
}

void dispatch_jmp(void *cpu, uint64_t target) {
    g_last_dispatch = target; g_last_dispatch_no = g_dispatch_count;
    ((uint64_t *)cpu)[16] = target;
    if (route_special(cpu, target)) return;
    resolve(target, "dispatch_jmp")(cpu);
}

#ifdef __cplusplus
}
#endif
