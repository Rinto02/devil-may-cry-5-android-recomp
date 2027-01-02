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
#      MAX_CHUNKS=all CHUNK_TIMEOUT=1800 (alias COMPILE_TIMEOUT)
#      EXTRA_CFLAGS=
# A chunk that times out (rc=124) or aborts (rc>=128, OOM) is split
# at L_ boundaries into 4 smaller TUs (split_supp_chunk.py, same as
# supplement), compiled serially; the original .c is quarantined
# and its stale .o removed so the lib guard never counts it.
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
WORKERS="${WORKERS:-8}"; MAX_CHUNKS="${MAX_CHUNKS:-100000}"
# Remember an explicit OPT: link_entry.sh calls this script without it
# and must not recompile an optimised build back to -O0.
if [ -n "${OPT:-}" ]; then printf '%s\n' "$OPT" > "$OUT/opt-level"
else OPT="$(cat "$OUT/opt-level" 2>/dev/null || echo -O0)"; fi
# COMPILE_TIMEOUT is the name the finish sheet / owner used on
# 2027-01-02; it was silently ignored (chunk-0107 died at the 900s
# default despite COMPILE_TIMEOUT=1800). Accept both, default 1800:
# the biggest chunks need >900s at -Os under worker contention.
CHUNK_TIMEOUT="${CHUNK_TIMEOUT:-${COMPILE_TIMEOUT:-1800}}"
# Optimised builds (OPT=-O1) need x86 semantics kept: no aliasing or
# overflow assumptions, no null-check removal (fault recovery needs
# the access), no fused multiply-add. Volatile guest accesses are
# patched into cpu64.h below.
if [ "$OPT" != "-O0" ]; then
  OPT="$OPT -fno-strict-aliasing -fwrapv -fno-delete-null-pointer-checks -ffp-contract=off"
fi
# Flags signature stamped per object; bump vN when compile semantics
# change so old objects invalidate instead of being silently reused.
# Size (2027-01-01, lib 950MB at -O3): generated C needs no unwind
# tables (siglongjmp recovery, no C++ exceptions in chunks) and
# per-function sections let the linker ICF-fold identical lifted
# functions and gc dead runtime sections. L_* stay exported for
# dlsym dispatch, so gc cannot drop guest functions. Changing
# these invalidates chunk objects: next compile_generated run is a
# full recompile, build_app_lib alone relinks existing objects.
# Native ELF TLS (TLSDESC) needs API 29+: Termux clang defaults to
# aarch64-unknown-linux-android24 (owner clang 21.1.8, phone SDK 37),
# so every thread_local -- guest TEB/TLS in generated code, COM/TLS
# counters in runtime -- compiled to a __emutls_get_address() call.
# Host-proven: android24/26/28 emit emutls calls, android29+ emits
# TLSDESC relocations (mrs tpidr + cached offset, no call). Only
# retarget when the compiler already targets Android (host CI stays
# native); DMC5_ANDROID_API=24 rolls back (full recompile either way).
ANDROID_API="${DMC5_ANDROID_API:-29}"
TARGET_CFLAGS=""
case "$("$CC" -dumpmachine 2>/dev/null)" in
  *android*) TARGET_CFLAGS="--target=aarch64-linux-android$ANDROID_API";;
esac
SIZE_CFLAGS="-ffunction-sections -fdata-sections -fno-unwind-tables -fno-asynchronous-unwind-tables -fno-ident -fmerge-all-constants -fno-semantic-interposition"
FLAGS_SIG="v6 cc=$CC opt=$OPT -fPIC -g0 target=$TARGET_CFLAGS size=$SIZE_CFLAGS extra=${EXTRA_CFLAGS:-}"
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
# v1 broke every chunk (undeclared_identifier x3226, cpu64.h:236):
# re.subn treated the replacement's \\n as a real newline, splitting
# the macro across two lines; the orphan continuation line then
# cascaded into g_image_delta undeclared in every chunk. (Real
# cpu64.h also lacks stdio.h, cpu.h even stdlib.h.) v2 uses a
# lambda replacement (no escape processing), inserts the includes
# plus a guarded static-inline helper, and repairs headers already
# carrying the broken two-line v1 macro, orphan line included.
if [ -d "$OUT/pcrecomp" ]; then
python3 - "$OUT/pcrecomp" <<'PY2' || exit 1
import glob, os, re, shutil, sys
root = sys.argv[1]
MARKER = 'RECOMP_TODO_LOG_PATCH_V2'
NEW = ('/* RECOMP_TODO_LOG_PATCH_V2: log va+text, then abort. '
       'Includes are part of the patch: upstream headers do not '
       'pull in stdio.h (cpu.h not even stdlib.h). */\n'
       '#include <stdio.h>\n'
       '#include <stdlib.h>\n'
       '#ifndef RECOMP_TODO_ABORT_DEFINED\n'
       '#define RECOMP_TODO_ABORT_DEFINED\n'
       'static inline void recomp_todo_abort(unsigned long long va, '
       'const char *text) {\n'
       '    fprintf(stderr, "checkpoint FATAL RECOMP_TODO va=0x%llx '
       'text=%s\\n", va, text ? text : "?");\n'
       '    fflush(stderr);\n'
       '    abort();\n'
       '}\n'
       '#endif\n'
       '#define RECOMP_TODO(va, text) '
       'recomp_todo_abort((unsigned long long)(va), (text))')
for hdr in glob.glob(os.path.join(root, '**', '*.h'), recursive=True):
    text = open(hdr, errors='ignore').read()
    if '#define RECOMP_TODO' not in text:
        continue
    if MARKER in text:
        print('RECOMP_TODO log patch: already applied (%s)' % hdr)
        continue
    broken = 'RECOMP_TODO_LOG_PATCH' in text  # v1 two-line macro
    if broken:
        # Consume the orphan continuation line too (the part after
        # the split %s, ending in while (0)); replacing only the
        # #define line would leave it behind, still broken.
        pat = (r'#define RECOMP_TODO\([^)]*\)[^\n]*RECOMP_TODO_LOG_PATCH'
               r'[^\n]*\n[^\n]*while \(0\)')
    else:
        pat = r'#define RECOMP_TODO\([^)]*\)[^\n]*'
    new, n = re.subn(pat, lambda m: NEW, text, count=1)
    if n != 1 or '", (unsigned long long)(va)' in new:
        print('FAIL: RECOMP_TODO macro not matched in %s' % hdr); sys.exit(1)
    bak = hdr + '.orig'
    if not os.path.exists(bak): shutil.copy2(hdr, bak)
    open(hdr, 'w').write(new)
    print('RECOMP_TODO log patch: %s (%s)' %
          ('repaired v1' if broken else 'applied', hdr))
PY2
fi

# Optimised builds only: guest loads/stores must stay real accesses,
# or a spin wait on another thread's flag is hoisted out of its loop.
if [ "$OPT" != "-O0" ] && [ -d "$OUT/pcrecomp" ]; then
python3 - "$OUT/pcrecomp" <<'PY4' || exit 1
import glob, os, re, sys
pat = re.compile(r'^(static inline [^\n]*\b(?:rd|wr)(?:8|16|32|64)\s*\([^\n]*)$', re.M)
def vol(m):
    return re.sub(r'\*\((u?int(?:8|16|32|64)_t)\s*\*\)\(uintptr_t\)',
                  r'*(volatile \1 *)(uintptr_t)', m.group(1))
for hdr in glob.glob(os.path.join(sys.argv[1], '**', 'cpu64.h'), recursive=True):
    text = open(hdr, errors='ignore').read()
    new = pat.sub(vol, text)
    if new != text:
        open(hdr, 'w').write(new)
    print('cpu64.h volatile guest access: %d sites (%s)'
          % (new.count('*(volatile '), hdr))
PY4
fi
ls "$GEN"/chunk-*.c >/dev/null 2>&1 || { echo "FAIL: no chunk-*.c in $GEN"; exit 1; }
# Postprocess exactly-translatable RECOMP_TODOs in place (bnd jcc ==
# plain jcc, div/idiv true 128-bit numerator via __int128, narrow
# div/idiv #DE guards, pmulld xmm reg+mem). Entry aborted at bnd
# jae 0x144491d68. Only changed chunks lose their flags stamp, so
# only they recompile. No flags-stamp bump needed: changed chunk
# text invalidates exactly its own stamp.
python3 "$ROOT/tools/postprocess_generated.py" "$GEN" "$OBJ" 'chunk-*.c' || exit 1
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
export OUT OBJ LOG CC OPT INCLUDES CHUNK_TIMEOUT TOTAL FLAGS_SIG SIZE_CFLAGS TARGET_CFLAGS ROOT
export INITIAL="$initial" START_EPOCH=$(date +%s)
rm -f "$LOG"/chunk-*.fail
# compile_one $1=c-file $2=base. Timeout (rc=124) / abort (rc>=128)
# on a huge TU repeats identically on retry (chunk-0107, 2027-01-02:
# 900s default because COMPILE_TIMEOUT was not the env name), so
# split at L_ boundaries into 4 parts like supplement_lift.sh,
# compile parts serially (recursing if a part still times out),
# quarantine the original .c and drop its stale .o/.flags so the
# build_app_lib guard counts only the stamped parts.
compile_one() {
  # shellcheck disable=SC2086
  timeout "$CHUNK_TIMEOUT" "$CC" -c $OPT -fPIC -g0 -w -ferror-limit=20 $TARGET_CFLAGS \
    $SIZE_CFLAGS $INCLUDES ${EXTRA_CFLAGS:-} "$1" -o "$OBJ/$2.o.tmp" \
    > "$LOG/$2.log" 2>&1
  rc=$?
  if [ $rc -eq 124 ] || [ $rc -ge 128 ]; then
    parts=$(python3 "$ROOT/tools/split_supp_chunk.py" "$1" 4) || parts=""
    if [ -n "$parts" ]; then
      echo "compile split $2 rc=$rc timeout=${CHUNK_TIMEOUT}s; split into $(echo "$parts" | wc -l) parts"
      mkdir -p "$OUT/quarantine"
      mv "$1" "$OUT/quarantine/" 2>/dev/null || true
      rm -f "$OBJ/$2.o.tmp" "$OBJ/$2.o" "$OBJ/$2.o.flags"
      ok=1
      for pf in $parts; do
        pb=$(basename "$pf" .c)
        if [ -s "$OBJ/$pb.o" ] && [ "$(cat "$OBJ/$pb.o.flags" 2>/dev/null)" = "$FLAGS_SIG" ]; then
          echo "compiled $pb (already stamped)"; continue
        fi
        compile_one "$pf" "$pb" || ok=0
      done
      [ $ok -eq 1 ] && return 0
      return 1
    fi
  fi
  if [ $rc -ne 0 ] || [ ! -s "$OBJ/$2.o.tmp" ]; then
    rm -f "$OBJ/$2.o.tmp"
    echo "FAIL: compile $2 rc=$rc (see $LOG/$2.log)"
    return $rc
  fi
  mv "$OBJ/$2.o.tmp" "$OBJ/$2.o"
  printf "%s\n" "$FLAGS_SIG" > "$OBJ/$2.o.flags.tmp"
  mv "$OBJ/$2.o.flags.tmp" "$OBJ/$2.o.flags"
  echo "compiled $2"
  return 0
}
export -f compile_one
# Fail-fast probe: compile the first pending chunk alone before
# fanning out. A header/patch break (v1 TODO macro) otherwise fails
# all 179 chunks identically and buries the one real error. A probe
# timeout/abort splits instead of failing fast (not a header break).
if [ "$queued" -gt 0 ]; then
  probe=$(head -n 1 "$PENDING"); pbase=$(basename "$probe" .c)
  echo "compile probe: $pbase first (fail-fast before $queued chunks, timeout=${CHUNK_TIMEOUT}s)"
  compile_one "$probe" "$pbase"; prc=$?
  if [ $prc -ne 0 ]; then
    echo "$prc" > "$LOG/$pbase.fail"
    echo "FAIL: compile probe $pbase rc=$prc"
    head -n 20 "$LOG/$pbase.log" 2>/dev/null
    echo "======================================================"
    echo "VERDICT compile stop=fail_fast probe=$pbase rc=$prc compiled=$initial/$TOTAL queued=$queued (rest not attempted)"
    echo "DONE (terminal output above is enough; full log: $LOG/$pbase.log)"
    exit 1
  fi
  echo "compile probe: $pbase ok, fanning out workers=$WORKERS"
fi
# -w: warnings are not the signal; errors are classified in summary.
# -ferror-limit keeps logs bounded. EXTRA_CFLAGS for owner overrides.
xargs -a "$PENDING" -P "$WORKERS" -I{} bash -c '
  cf="$1"; base=$(basename "$cf" .c)
  [ -f "$cf" ] || exit 0
  if [ -s "$OBJ/$base.o" ] && [ "$(cat "$OBJ/$base.o.flags" 2>/dev/null)" = "$FLAGS_SIG" ]; then
    exit 0
  fi
  compile_one "$cf" "$base"; rc=$?
  if [ $rc -ne 0 ]; then echo "$rc" > "$LOG/$base.fail"; exit 1; fi
  done_n=$(grep -l -x -F "$FLAGS_SIG" "$OBJ"/chunk-*.o.flags 2>/dev/null | wc -l)
  total_now=$(ls "$OUT"/generated/chunk-*.c 2>/dev/null | wc -l)
  elapsed=$(( $(date +%s) - START_EPOCH )); [ "$elapsed" -lt 1 ] && elapsed=1
  run_n=$(( done_n - INITIAL )); [ "$run_n" -lt 1 ] && run_n=1
  eta=$(( elapsed * (total_now - done_n) / run_n )); [ "$eta" -lt 0 ] && eta=0
  echo "progress: compiled $done_n/$total_now eta=~${eta}s elapsed=${elapsed}s"
' _ {} || true
python3 - "$OUT" "$TOTAL" "$FLAGS_SIG" <<'PY'
import collections, glob, json, os, re, sys
out, total, flags_sig = sys.argv[1], int(sys.argv[2]), sys.argv[3]
# A split chunk changes the file count mid-run (1 quarantined,
# 4 parts added); recount so complete is judged against reality.
total = len(glob.glob(os.path.join(out, 'generated', 'chunk-*.c'))) or total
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
# Guard RECOMP_TODOs inserted by postprocess (div/idiv #DE checks)
# are implemented semantics, not untranslated TODOs; counting them
# inflated todo_count 464 -> 4072 on device. Count only real ones.
GUARD = re.compile(r'RECOMP_TODO\([^)]*"(?:i?div\d*: )?(?:divide by zero|quotient overflow)"\)')
todo_guard = 0
for cf in glob.glob(os.path.join(out, 'generated', 'chunk-*.c')):
    t = open(cf, errors='ignore').read()
    todo_guard += len(GUARD.findall(t))
    t = GUARD.sub('', t)
    todo_total += t.count('RECOMP_TODO') + len(re.findall(r'\bTODO\b', t))
    for m in re.findall(r'RECOMP_TODO[^\n]{0,60}', t):
        key = re.sub(r'[^A-Za-z_ ]', '', m).strip()[:40] or 'RECOMP_TODO'
        todo_kinds[key] += 1
s = {
 'chunks_total': total,
 'chunks_compiled': len(obj),
 'chunks_failed': len(fails),
 'todo_count': todo_total,
 'todo_guard_count': todo_guard,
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
