/* Runtime support for lifted generated code (owner-local link).
 * Provides the three symbols the lifter leaves undefined:
 *   g_image_delta - live_base - PE ImageBase; 0 until the guest
 *                   image is mapped at its preferred base.
 *   dispatch      - call to a guest VA: resolve L_<va> in the
 *                   generated shared lib and call it.
 *   dispatch_jmp  - tail jump to a guest VA: same resolution.
 * Unresolved target (import IAT slot value, vtable entry, ...) is
 * logged with its VA and aborts honestly - never a guessed return.
 * First 64 dispatches are logged as the entry checkpoint trace. */
#define _GNU_SOURCE
#include <dlfcn.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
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
static jmp_buf g_entry_jmp; static int g_entry_armed;
static unsigned long g_dispatch_count;

static gen_fn resolve(uint64_t target, const char *kind) {
    char name[32];
    snprintf(name, sizeof name, "L_%012llx", (unsigned long long)target);
    gen_fn fn = (gen_fn)dlsym(RTLD_DEFAULT, name);
    if (g_dispatch_count < 256)
        fprintf(stderr, "checkpoint %s #%lu target=0x%llx %s=%s\n", kind,
                g_dispatch_count, (unsigned long long)target, name,
                fn ? "resolved" : "UNRESOLVED");
    g_dispatch_count++;
    if (!fn) {
        fprintf(stderr,
                "checkpoint FATAL unresolved %s target=0x%llx "
                "(import/vtable binding not yet wired)\n",
                kind, (unsigned long long)target);
        fflush(stderr);
        abort();
    }
    return fn;
}

static int route_special(void *cpu, uint64_t target) {
    if (target >= IMPORT_BASE && target < IMPORT_END) {
        recomp_call_import(cpu, (int)((target - IMPORT_BASE) / 16));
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
    if (route_special(cpu, target)) return;
    resolve(target, "dispatch_jmp")(cpu);
}

#ifdef __cplusplus
}
#endif
