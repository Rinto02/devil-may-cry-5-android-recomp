#!/usr/bin/env bash
# Synthetic mock: 2 good chunks + 1 bad chunk + 1 chunk using a fake
# pcrecomp cpu64.h with x86 gs: inline asm (must be guest-TEB patched
# by the script, backup kept, idempotent). No game files.
set -euo pipefail
ROOT="$(cd "$(dirname "$0")/.." && pwd)"
T=$(mktemp -d); trap 'rm -rf "$T"' EXIT
mkdir -p "$T/out/generated" "$T/out/pcrecomp/runtime/recomp64_cpu"
printf 'int func_a(void){return 1;} /* RECOMP_TODO x87 */\n' > "$T/out/generated/chunk-0000.c"
printf 'int func_b(void){return 2;}\n' > "$T/out/generated/chunk-0001.c"
printf 'int func_c(void){return undeclared_thing;}\n' > "$T/out/generated/chunk-0002.c"
cat > "$T/out/pcrecomp/runtime/recomp64_cpu/cpu64.h" <<'EOF'
#ifndef CPU64_H
#define CPU64_H
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#if defined(_MSC_VER)
static inline uint64_t rd_gs64(uint64_t off) { return __readgsqword((unsigned long)off); }
static inline uint32_t rd_gs32(uint64_t off) { return __readgsdword((unsigned long)off); }
static inline void wr_gs64(uint64_t off, uint64_t v) { __writegsqword((unsigned long)off, v); }
static inline void wr_gs32(uint64_t off, uint32_t v) { __writegsdword((unsigned long)off, v); }
#else
static inline uint64_t rd_gs64(uint64_t off) {
    uint64_t v; __asm__ __volatile__("movq %%gs:(%1), %0" : "=r"(v) : "r"(off)); return v;
}
static inline uint32_t rd_gs32(uint64_t off) {
    uint32_t v; __asm__ __volatile__("movl %%gs:(%1), %0" : "=r"(v) : "r"(off)); return v;
}
static inline void wr_gs64(uint64_t off, uint64_t v) {
    __asm__ __volatile__("movq %0, %%gs:(%1)" :: "r"(v), "r"(off));
}
static inline void wr_gs32(uint64_t off, uint32_t v) {
    __asm__ __volatile__("movl %0, %%gs:(%1)" :: "r"(v), "r"(off));
}
#endif
#endif
EOF
printf '#include "cpu64.h"\nuint64_t func_d(void){ wr_gs64(0x68, 7); return rd_gs64(0x68) + rd_gs32(0x68); }\n' \
  > "$T/out/generated/chunk-0003.c"
LIFT_OUT="$T/out" WORKERS=2 bash "$ROOT/tools/compile_generated.sh" > "$T/run1.log" 2>&1
grep -q 'guest-TEB patch: applied' "$T/run1.log"
grep -q 'cc=.* -O0 -fPIC ' "$T/run1.log"
grep -q -- '-fPIC' "$T/out/obj/chunk-0000.o.flags"
HDR="$T/out/pcrecomp/runtime/recomp64_cpu/cpu64.h"
[ -f "$HDR.orig" ] && grep -q '%%gs:' "$HDR.orig"
grep -q 'RECOMP_GUEST_TEB_PATCH' "$HDR" && ! grep -q '%%gs:' "$HDR"
python3 - "$T/out/compile-summary.json" <<'PY'
import json,sys
s=json.load(open(sys.argv[1]))
assert s['chunks_total']==4 and s['chunks_compiled']==3, s
assert s['chunks_failed']==1 and s['stop_reason']=='compile_fail', s
assert s['todo_count']>=1 and s['error_kinds'], s
print('compile mock: ok', s)
PY
# Guest TEB semantics: self ptr, TLS array ptr, write/read round-trip.
cat > "$T/teb_main.c" <<'EOF'
#include "cpu64.h"
#include <stdio.h>
int main(void) {
    if (rd_gs64(0x30) == 0) return 1;          /* TEB self pointer */
    if (rd_gs64(0x58) == 0) return 2;          /* TLS slot array */
    wr_gs64(0x68, 0xdeadbeefu);                /* last-error field */
    if (rd_gs64(0x68) != 0xdeadbeefu) return 3;
    wr_gs32(0x68, 42);
    if (rd_gs32(0x68) != 42) return 4;
    uint64_t *tls = (uint64_t *)(uintptr_t)rd_gs64(0x58);
    tls[3] = 99;
    if (((uint64_t *)(uintptr_t)rd_gs64(0x58))[3] != 99) return 5;
    puts("guest TEB: ok");
    return 0;
}
EOF
cc -O0 -g0 -I"$T/out/pcrecomp/runtime/recomp64_cpu" "$T/teb_main.c" -o "$T/teb_main"
"$T/teb_main"
# Resume + idempotent patch: good chunks skipped, bad retried,
# header not re-patched, backup untouched.
cp "$HDR" "$T/hdr.after1"; cp "$HDR.orig" "$T/hdr.orig.after1"
LIFT_OUT="$T/out" WORKERS=2 bash "$ROOT/tools/compile_generated.sh" > "$T/run2.log" 2>&1
grep -q 'chunks 3/4 done, 1 queued' "$T/run2.log"
grep -q 'guest-TEB patch: already applied' "$T/run2.log"
cmp "$HDR" "$T/hdr.after1" && cmp "$HDR.orig" "$T/hdr.orig.after1"
echo "compile mock resume+idempotent: ok"
# Stale-flag invalidation: a pre-PIC object (stamp removed, as on
# device before -fPIC) must recompile in place, not resume-skip;
# summary must not count it until restamped.
rm "$T/out/obj/chunk-0001.o.flags"
LIFT_OUT="$T/out" WORKERS=2 bash "$ROOT/tools/compile_generated.sh" > "$T/run3.log" 2>&1
grep -q 'chunks 2/4 done, 2 queued (1 stale-flag' "$T/run3.log"
grep -q -- '-fPIC' "$T/out/obj/chunk-0001.o.flags"
python3 - "$T/out/compile-summary.json" <<'PY'
import json,sys
s=json.load(open(sys.argv[1]))
assert s['chunks_compiled']==3 and '-fPIC' in s['flags_signature'], s
print('compile mock stale-invalidation: ok', s['flags_signature'])
PY
