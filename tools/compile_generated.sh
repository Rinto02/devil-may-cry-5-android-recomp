#!/usr/bin/env bash
# Owner-local compile integration: compile lifted chunks (ARM64 on
# Termux) and summarize. Generated code/objects/logs stay on device;
# send ONLY compile-summary.json. Objects are -fPIC (shared-lib link;
# non-PIC emutls TEB relocations fail ld.lld). Resume: a chunk is
# skipped only if its .o carries a matching flags stamp
# (obj/chunk-XXXX.o.flags); stale pre-PIC objects are recompiled
# in place, so a flags change invalidates exactly the old objects.
# Usage: bash tools/compile_generated.sh
# Env: LIFT_OUT=~/dmc5-lift-local WORKERS=8 CC=clang OPT=-O0
#      MAX_CHUNKS=all CHUNK_TIMEOUT=900 EXTRA_CFLAGS=
# Before compiling, the owner-local pcrecomp cpu64.h is patched in
# place (backup cpu64.h.orig, idempotent): its x86-64 inline asm
# gs: TEB access (movq %gs:(...)) cannot assemble on ARM64, so
# rd_gs*/wr_gs* become accesses into a per-thread guest TEB block
# (self pointer at +0x30, TLS slot array pointer at +0x58).
set -uo pipefail
OUT="${LIFT_OUT:-$HOME/dmc5-lift-local}"
GEN="$OUT/generated"; OBJ="$OUT/obj"; LOG="$OUT/compile-logs"
mkdir -p "$OBJ" "$LOG"
[ -d "$GEN" ] || { echo "FAIL: no generated dir $GEN (run lift first)"; exit 1; }
CC="${CC:-clang}"; command -v "$CC" >/dev/null || CC=cc
command -v "$CC" >/dev/null || { echo "FAIL: no clang/cc (pkg install clang)"; exit 1; }
WORKERS="${WORKERS:-8}"; OPT="${OPT:--O0}"; MAX_CHUNKS="${MAX_CHUNKS:-100000}"
CHUNK_TIMEOUT="${CHUNK_TIMEOUT:-900}"
# Flags signature stamped per object; bump vN when compile semantics
# change so old objects invalidate instead of being silently reused.
FLAGS_SIG="v3 cc=$CC opt=$OPT -fPIC -g0 extra=${EXTRA_CFLAGS:-}"
ROOT="$(cd "$(dirname "$0")/.." && pwd)"
# Include dirs: runtime headers + any pcrecomp headers (owner-local).
INCLUDES="-I$ROOT/runtime/include -I$GEN -I$OUT"
if [ -d "$OUT/pcrecomp" ]; then
  while IFS= read -r d; do [ -n "$d" ] && INCLUDES="$INCLUDES -I$d"; done <<EOF
$(find "$OUT/pcrecomp" -name '*.h' -exec dirname {} \; 2>/dev/null | sort -u | head -20)
EOF
fi
# Patch owner-local pcrecomp cpu64.h: x86 gs: asm -> guest TEB.
# Idempotent (marker), original kept as cpu64.h.orig, never deleted.
if [ -d "$OUT/pcrecomp" ]; then
python3 - "$OUT/pcrecomp" <<'PY' || exit 1
import glob, os, re, shutil, sys
root = sys.argv[1]
MARKER = 'RECOMP_GUEST_TEB_PATCH'
REPL = '''/* RECOMP_GUEST_TEB_PATCH: guest TEB instead of x86 gs: asm.
 * The lifter emits rd_gs/wr_gs helpers for TEB accesses (stack limits,
 * TLS array at +0x58, self pointer at +0x30, last-error at +0x68).
 * On ARM64 there is no gs segment, so back those accesses with a
 * zeroed per-thread guest TEB block. Weak thread-local definitions
 * merge across chunk TUs at link time, so every chunk of a thread
 * sees the same TEB and TLS slots. */
__attribute__((weak)) _Thread_local uint64_t recomp_guest_teb[0x400];
__attribute__((weak)) _Thread_local uint64_t recomp_guest_tls[1088];
static inline uint8_t *recomp_teb_base(void) {
    if (!recomp_guest_teb[0x30 / 8]) {
        recomp_guest_teb[0x30 / 8] =
            (uint64_t)(uintptr_t)recomp_guest_teb;
        recomp_guest_teb[0x58 / 8] =
            (uint64_t)(uintptr_t)recomp_guest_tls;
    }
    return (uint8_t *)recomp_guest_teb;
}
static inline uint64_t rd_gs64(uint64_t off) {
    uint64_t v;
    if (off + 8 > sizeof(recomp_guest_teb)) abort();
    memcpy(&v, recomp_teb_base() + off, 8);
    return v;
}
static inline uint32_t rd_gs32(uint64_t off) {
    uint32_t v;
    if (off + 4 > sizeof(recomp_guest_teb)) abort();
    memcpy(&v, recomp_teb_base() + off, 4);
    return v;
}
static inline void wr_gs64(uint64_t off, uint64_t v) {
    if (off + 8 > sizeof(recomp_guest_teb)) abort();
    memcpy(recomp_teb_base() + off, &v, 8);
}
static inline void wr_gs32(uint64_t off, uint32_t v) {
    if (off + 4 > sizeof(recomp_guest_teb)) abort();
    memcpy(recomp_teb_base() + off, &v, 4);
}'''
# \{\n anchors to the multi-line asm variants, not the MSVC
# single-line __readgsqword ones above them.
pat = re.compile(
    r'static inline uint64_t rd_gs64\(uint64_t off\) \{\n.*?'
    r'static inline void wr_gs32\(uint64_t off, uint32_t v\) \{\n.*?\n\}',
    re.S)
for hdr in glob.glob(os.path.join(root, '**', 'cpu64.h'), recursive=True):
    text = open(hdr, errors='ignore').read()
    if MARKER in text:
        print('cpu64.h guest-TEB patch: already applied (%s)' % hdr)
        continue
    if '%%gs:' not in text:
        continue
    new, n = pat.subn(lambda m: REPL, text, count=1)
    if n != 1 or '%%gs:' in new:
        print('FAIL: cpu64.h gs: asm pattern not matched in %s' % hdr)
        sys.exit(1)
    bak = hdr + '.orig'
    if not os.path.exists(bak):
        shutil.copy2(hdr, bak)
    with open(hdr, 'w') as f:
        f.write(new)
    print('cpu64.h guest-TEB patch: applied (%s, backup %s)' % (hdr, bak))
PY
fi

# Patch RECOMP_TODO macro: silent abort() hid the entry blocker
# (dispatch #18 then rc=134, no reason). Log va+text first.
if [ -d "$OUT/pcrecomp" ]; then
python3 - "$OUT/pcrecomp" <<'PY2' || exit 1
import glob, os, re, shutil, sys
root = sys.argv[1]
MARKER = 'RECOMP_TODO_LOG_PATCH'
NEW = ('#define RECOMP_TODO(va, text) do { /* RECOMP_TODO_LOG_PATCH */ '
       'fprintf(stderr, "checkpoint FATAL RECOMP_TODO va=0x%llx text=%s\\n", '
       '(unsigned long long)(va), (text)); fflush(stderr); abort(); } while (0)')
for hdr in glob.glob(os.path.join(root, '**', '*.h'), recursive=True):
    text = open(hdr, errors='ignore').read()
    if MARKER in text or '#define RECOMP_TODO' not in text:
        continue
    new, n = re.subn(r'#define RECOMP_TODO\([^)]*\)[^\n]*', NEW, text, count=1)
    if n != 1:
        print('FAIL: RECOMP_TODO macro not matched in %s' % hdr); sys.exit(1)
    bak = hdr + '.orig'
    if not os.path.exists(bak): shutil.copy2(hdr, bak)
    open(hdr, 'w').write(new)
    print('RECOMP_TODO log patch: applied (%s)' % hdr)
PY2
fi
ls "$GEN"/chunk-*.c >/dev/null 2>&1 || { echo "FAIL: no chunk-*.c in $GEN"; exit 1; }
TOTAL=$(ls "$GEN"/chunk-*.c | wc -l)
PENDING="$LOG/pending.txt"; : > "$PENDING"; initial=0; queued=0; stale=0
for cf in "$GEN"/chunk-*.c; do
  base=$(basename "$cf" .c)
  if [ -s "$OBJ/$base.o" ] && [ "$(cat "$OBJ/$base.o.flags" 2>/dev/null)" = "$FLAGS_SIG" ]; then
    initial=$((initial+1)); continue
  fi
  [ -s "$OBJ/$base.o" ] && stale=$((stale+1))
  if [ "$queued" -lt "$MAX_CHUNKS" ]; then echo "$cf" >> "$PENDING"; queued=$((queued+1)); fi
done
echo "compile: chunks $initial/$TOTAL done, $queued queued ($stale stale-flag objects to recompile), workers=$WORKERS cc=$CC $OPT -fPIC arch=$(uname -m)"
export OUT OBJ LOG CC OPT INCLUDES CHUNK_TIMEOUT TOTAL FLAGS_SIG
export INITIAL="$initial" START_EPOCH=$(date +%s)
rm -f "$LOG"/chunk-*.fail
# -w: warnings are not the signal; errors are classified in summary.
# -ferror-limit keeps logs bounded. EXTRA_CFLAGS for owner overrides.
xargs -a "$PENDING" -P "$WORKERS" -I{} bash -c '
  cf="$1"; base=$(basename "$cf" .c)
  if [ -s "$OBJ/$base.o" ] && [ "$(cat "$OBJ/$base.o.flags" 2>/dev/null)" = "$FLAGS_SIG" ]; then
    exit 0
  fi
  # shellcheck disable=SC2086
  timeout "$CHUNK_TIMEOUT" "$CC" -c $OPT -fPIC -g0 -w -ferror-limit=20 \
    $INCLUDES ${EXTRA_CFLAGS:-} "$cf" -o "$OBJ/$base.o.tmp" \
    > "$LOG/$base.log" 2>&1
  rc=$?
  if [ $rc -ne 0 ] || [ ! -s "$OBJ/$base.o.tmp" ]; then
    rm -f "$OBJ/$base.o.tmp"; echo "$rc" > "$LOG/$base.fail"
    echo "FAIL: compile $base rc=$rc (see $LOG/$base.log)"; exit 1
  fi
  mv "$OBJ/$base.o.tmp" "$OBJ/$base.o"
  printf "%s\n" "$FLAGS_SIG" > "$OBJ/$base.o.flags.tmp"
  mv "$OBJ/$base.o.flags.tmp" "$OBJ/$base.o.flags"
  done_n=$(grep -l -x -F "$FLAGS_SIG" "$OBJ"/chunk-*.o.flags 2>/dev/null | wc -l)
  elapsed=$(( $(date +%s) - START_EPOCH )); [ "$elapsed" -lt 1 ] && elapsed=1
  run_n=$(( done_n - INITIAL )); [ "$run_n" -lt 1 ] && run_n=1
  eta=$(( elapsed * (TOTAL - done_n) / run_n ))
  echo "progress: compiled $done_n/$TOTAL eta=~${eta}s elapsed=${elapsed}s"
' _ {} || true
python3 - "$OUT" "$TOTAL" "$FLAGS_SIG" <<'PY'
import collections, glob, json, os, re, sys
out, total, flags_sig = sys.argv[1], int(sys.argv[2]), sys.argv[3]
# Only objects stamped with the current flags count as compiled;
# stale-flag .o still on disk must not inflate the total.
obj = []
for op in glob.glob(os.path.join(out, 'obj', 'chunk-*.o')):
    try:
        stamp = open(op + '.flags').read().strip()
    except OSError:
        stamp = ''
    if stamp == flags_sig and os.path.getsize(op) > 0:
        obj.append(op)
fails = glob.glob(os.path.join(out, 'compile-logs', 'chunk-*.fail'))
kinds = collections.Counter(); todo_kinds = collections.Counter()
todo_total = 0
pat = [
 ('undeclared_identifier', r'undeclared identifier|use of undeclared'),
 ('unknown_type', r'unknown type name'),
 ('implicit_function', r'implicit declaration of function'),
 ('conflicting_types', r'conflicting types'),
 ('missing_header', r'file not found'),
 ('todo_macro', r'RECOMP_TODO|TODO'),
 ('syntax', r'expected .* before|expected expression|expected .;'),
 ('incompatible_pointer', r'incompatible pointer'),
 ('too_few_many_args', r'too (?:few|many) arguments'),
 ('inline_asm', r'unknown token in expression|invalid operand'),
 ('other_error', r'error:'),
]
for lp in glob.glob(os.path.join(out, 'compile-logs', 'chunk-*.log')):
    t = open(lp, errors='ignore').read()
    for line in t.splitlines():
        if 'error:' not in line and 'fatal error' not in line:
            continue
        for name, rx in pat:
            if re.search(rx, line):
                kinds[name] += 1
                break
for cf in glob.glob(os.path.join(out, 'generated', 'chunk-*.c')):
    t = open(cf, errors='ignore').read()
    todo_total += t.count('RECOMP_TODO') + len(re.findall(r'\bTODO\b', t))
    for m in re.findall(r'RECOMP_TODO[^\n]{0,60}', t):
        key = re.sub(r'[^A-Za-z_ ]', '', m).strip()[:40] or 'RECOMP_TODO'
        todo_kinds[key] += 1
s = {
 'chunks_total': total,
 'chunks_compiled': len(obj),
 'chunks_failed': len(fails),
 'todo_count': todo_total,
 'todo_kinds_top': dict(todo_kinds.most_common(20)),
 'error_kinds': dict(kinds.most_common()),
 'flags_signature': flags_sig,
 'stop_reason': 'complete' if len(obj) == total else
                ('compile_fail' if fails else 'max_chunks_reached'),
}
json.dump(s, open(os.path.join(out, 'compile-summary.json'), 'w'), indent=2)
print(json.dumps(s, indent=2))
PY
echo "DONE send ONLY: $OUT/compile-summary.json"
echo "Resume/continue: rerun same command (valid -fPIC chunks skipped, stale recompiled)"
