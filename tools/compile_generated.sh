#!/usr/bin/env bash
# Owner-local compile integration: compile lifted chunks (ARM64 on
# Termux) and summarize. Generated code/objects/logs stay on device;
# send ONLY compile-summary.json. Resume: finished .o are skipped.
# Usage: bash tools/compile_generated.sh
# Env: LIFT_OUT=~/dmc5-lift-local WORKERS=8 CC=clang OPT=-O1
#      MAX_CHUNKS=all CHUNK_TIMEOUT=900 EXTRA_CFLAGS=
set -uo pipefail
OUT="${LIFT_OUT:-$HOME/dmc5-lift-local}"
GEN="$OUT/generated"; OBJ="$OUT/obj"; LOG="$OUT/compile-logs"
mkdir -p "$OBJ" "$LOG"
[ -d "$GEN" ] || { echo "FAIL: no generated dir $GEN (run lift first)"; exit 1; }
CC="${CC:-clang}"; command -v "$CC" >/dev/null || CC=cc
command -v "$CC" >/dev/null || { echo "FAIL: no clang/cc (pkg install clang)"; exit 1; }
WORKERS="${WORKERS:-8}"; OPT="${OPT:--O1}"; MAX_CHUNKS="${MAX_CHUNKS:-100000}"
CHUNK_TIMEOUT="${CHUNK_TIMEOUT:-900}"
ROOT="$(cd "$(dirname "$0")/.." && pwd)"
# Include dirs: runtime headers + any pcrecomp headers (owner-local).
INCLUDES="-I$ROOT/runtime/include -I$GEN -I$OUT"
if [ -d "$OUT/pcrecomp" ]; then
  while IFS= read -r d; do INCLUDES="$INCLUDES -I$d"; done <<EOF
$(find "$OUT/pcrecomp" -name '*.h' -exec dirname {} \; 2>/dev/null | sort -u | head -20)
EOF
fi
ls "$GEN"/chunk-*.c >/dev/null 2>&1 || { echo "FAIL: no chunk-*.c in $GEN"; exit 1; }
TOTAL=$(ls "$GEN"/chunk-*.c | wc -l)
PENDING="$LOG/pending.txt"; : > "$PENDING"; initial=0; queued=0
for cf in "$GEN"/chunk-*.c; do
  base=$(basename "$cf" .c)
  if [ -s "$OBJ/$base.o" ]; then initial=$((initial+1)); continue; fi
  if [ "$queued" -lt "$MAX_CHUNKS" ]; then echo "$cf" >> "$PENDING"; queued=$((queued+1)); fi
done
echo "compile: chunks $initial/$TOTAL done, $queued queued, workers=$WORKERS cc=$CC $OPT arch=$(uname -m)"
export OUT OBJ LOG CC OPT INCLUDES CHUNK_TIMEOUT TOTAL
export INITIAL="$initial" START_EPOCH=$(date +%s)
rm -f "$LOG"/chunk-*.fail
# -w: warnings are not the signal; errors are classified in summary.
# -ferror-limit keeps logs bounded. EXTRA_CFLAGS for owner overrides.
xargs -a "$PENDING" -P "$WORKERS" -I{} bash -c '
  cf="$1"; base=$(basename "$cf" .c)
  [ -s "$OBJ/$base.o" ] && exit 0
  # shellcheck disable=SC2086
  timeout "$CHUNK_TIMEOUT" "$CC" -c $OPT -w -ferror-limit=20 \
    $INCLUDES ${EXTRA_CFLAGS:-} "$cf" -o "$OBJ/$base.o.tmp" \
    > "$LOG/$base.log" 2>&1
  rc=$?
  if [ $rc -ne 0 ] || [ ! -s "$OBJ/$base.o.tmp" ]; then
    rm -f "$OBJ/$base.o.tmp"; echo "$rc" > "$LOG/$base.fail"
    echo "FAIL: compile $base rc=$rc (see $LOG/$base.log)"; exit 1
  fi
  mv "$OBJ/$base.o.tmp" "$OBJ/$base.o"
  done_n=$(ls "$OBJ"/chunk-*.o 2>/dev/null | wc -l)
  elapsed=$(( $(date +%s) - START_EPOCH )); [ "$elapsed" -lt 1 ] && elapsed=1
  run_n=$(( done_n - INITIAL )); [ "$run_n" -lt 1 ] && run_n=1
  eta=$(( elapsed * (TOTAL - done_n) / run_n ))
  echo "progress: compiled $done_n/$TOTAL eta=~${eta}s elapsed=${elapsed}s"
' _ {} || true
python3 - "$OUT" "$TOTAL" <<'PY'
import collections, glob, json, os, re, sys
out, total = sys.argv[1], int(sys.argv[2])
obj = glob.glob(os.path.join(out, 'obj', 'chunk-*.o'))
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
 'stop_reason': 'complete' if len(obj) == total else
                ('compile_fail' if fails else 'max_chunks_reached'),
}
json.dump(s, open(os.path.join(out, 'compile-summary.json'), 'w'), indent=2)
print(json.dumps(s, indent=2))
PY
echo "DONE send ONLY: $OUT/compile-summary.json"
echo "Resume/continue: rerun same command (compiled chunks skipped)"
