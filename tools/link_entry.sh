#!/usr/bin/env bash
# Owner-local link + entry checkpoint: link compiled lifted objects
# into a shared lib, census symbols/undefined, locate entry-RVA
# symbol, optionally call it under timeout. Summary ONLY sent back;
# generated code/objects/lib stay on device.
# Usage: bash tools/link_entry.sh   (ENTRY_CALL=1 to attempt call)
set -uo pipefail
OUT="${LIFT_OUT:-$HOME/dmc5-lift-local}"
OBJ="$OUT/obj"; GEN="$OUT/generated"; LOG="$OUT/link-logs"
mkdir -p "$LOG"
ls "$OBJ"/chunk-*.o >/dev/null 2>&1 || { echo "FAIL: no objects in $OBJ (compile first)"; exit 1; }
CC="${CC:-clang}"; command -v "$CC" >/dev/null || CC=cc
ENTRY_RVA="${ENTRY_RVA:-4492134}"
echo "link: objects=$(ls "$OBJ"/chunk-*.o | wc -l) cc=$CC entry_rva=0x$ENTRY_RVA"
# Symbol census (names only, no game code leaves device in summary
# beyond counts + entry candidate + top undefined names).
nm -g --defined-only "$OBJ"/chunk-*.o > "$LOG/defined.txt" 2>/dev/null || true
nm -u "$OBJ"/chunk-*.o > "$LOG/undefined.txt" 2>/dev/null || true
# Link shared lib; undefined imports allowed at this checkpoint so
# the undefined census, not a link abort, is the signal.
"$CC" -shared -fPIC -O0 -g0 -w "$OBJ"/chunk-*.o \
  -o "$OUT/libdmc5gen.so" -lm > "$LOG/link.log" 2>&1
LINK_RC=$?
echo "link rc=$LINK_RC $([ $LINK_RC -eq 0 ] && echo OK || echo FAIL) lib=$OUT/libdmc5gen.so"
# Harness: dlopen, find entry candidate, optional guarded call.
cat > "$LOG/harness.c" <<'EOF'
#define _GNU_SOURCE
#include <dlfcn.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
int main(int argc, char **argv) {
    void *h = dlopen(argv[1], RTLD_NOW | RTLD_GLOBAL);
    printf("checkpoint dlopen=%s err=%s\n", h ? "ok" : "fail",
           h ? "-" : dlerror());
    if (!h) return 2;
    void *fn = NULL; const char *found = NULL;
    for (int i = 2; i < argc && !fn; i++) {
        fn = dlsym(h, argv[i]);
        if (fn) found = argv[i];
    }
    printf("checkpoint entry_symbol=%s addr=%p\n",
           found ? found : "none", fn);
    if (fn && getenv("ENTRY_CALL")) {
        static unsigned char cpu[65536];
        printf("checkpoint entry_call=attempt zeroed-cpu-buffer\n");
        fflush(stdout);
        ((void (*)(void *))fn)(cpu);
        printf("checkpoint entry_call=returned\n");
    } else {
        printf("checkpoint entry_call=skipped (ENTRY_CALL=1 to attempt)\n");
    }
    return 0;
}
EOF
"$CC" -O0 -g0 -w "$LOG/harness.c" -o "$LOG/harness" -ldl 2>"$LOG/harness-build.log"
HARNESS_RC=skip
if [ $LINK_RC -eq 0 ] && [ -x "$LOG/harness" ]; then
  CANDS=$(grep -oiE "[A-Za-z_][A-Za-z0-9_]*$ENTRY_RVA[A-Za-z0-9_]*" "$LOG/defined.txt" | sort -u | head -5)
  echo "entry candidates: ${CANDS:-none}"
  timeout 15 "$LOG/harness" "$OUT/libdmc5gen.so" $CANDS > "$LOG/entry.log" 2>&1
  HARNESS_RC=$?
  cat "$LOG/entry.log"
fi
python3 - "$OUT" "$LINK_RC" "$HARNESS_RC" "$ENTRY_RVA" <<'PY'
import collections, glob, json, os, re, sys
out, link_rc, harness_rc, entry_rva = sys.argv[1], int(sys.argv[2]), sys.argv[3], sys.argv[4]
log = os.path.join(out, 'link-logs')
def read(p):
    try: return open(p, errors='ignore').read()
    except OSError: return ''
defined = re.findall(r'\b[TDBR]\s+(\S+)', read(os.path.join(log,'defined.txt')))
undef = re.findall(r'\bU\s+(\S+)', read(os.path.join(log,'undefined.txt')))
undef_top = collections.Counter(undef)
entry_cands = sorted({s for s in defined if entry_rva.lower() in s.lower()})[:5]
# TODO triage: kinds in generated + lifter macro definition (pcrecomp
# MIT header line only, not game code) so helper patch can be written.
todo = collections.Counter()
for cf in glob.glob(os.path.join(out,'generated','chunk-*.c')):
    t = read(cf)
    for k in ('div','idiv','pmulld','x87','vex','gs'):
        todo[k] += len(re.findall(r'RECOMP_TODO[^\n]*\b'+k+r'\b', t))
macro_def = ''
for hdr in glob.glob(os.path.join(out,'pcrecomp','**','*.h'), recursive=True):
    for line in read(hdr).splitlines():
        if '#define RECOMP_TODO' in line:
            macro_def = line.strip()[:200]; break
    if macro_def: break
s = {
 'objects': len(glob.glob(os.path.join(out,'obj','chunk-*.o'))),
 'defined_symbols': len(set(defined)),
 'undefined_unique': len(undef_top),
 'undefined_top': dict(undef_top.most_common(30)),
 'entry_rva': '0x'+entry_rva,
 'entry_candidates': entry_cands,
 'link_rc': link_rc,
 'harness_rc': harness_rc,
 'entry_log': read(os.path.join(log,'entry.log')).splitlines()[:10],
 'todo_kinds': dict(todo),
 'todo_macro_def': macro_def,
 'stop_reason': 'link_ok' if link_rc == 0 else 'link_fail',
}
json.dump(s, open(os.path.join(out,'link-summary.json'),'w'), indent=2)
print(json.dumps(s, indent=2))
PY
echo "DONE send ONLY: $OUT/link-summary.json"
