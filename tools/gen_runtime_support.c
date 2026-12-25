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

int64_t g_image_delta = 0;

typedef void (*gen_fn)(void *cpu);
static unsigned long g_dispatch_count;

static gen_fn resolve(uint64_t target, const char *kind) {
    char name[32];
    snprintf(name, sizeof name, "L_%012llx", (unsigned long long)target);
    gen_fn fn = (gen_fn)dlsym(RTLD_DEFAULT, name);
    if (g_dispatch_count < 64)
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

void dispatch(void *cpu, uint64_t target) {
    resolve(target, "dispatch")(cpu);
}

void dispatch_jmp(void *cpu, uint64_t target) {
    resolve(target, "dispatch_jmp")(cpu);
}
