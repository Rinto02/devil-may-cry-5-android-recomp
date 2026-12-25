#!/usr/bin/env bash
# Synthetic mock: 2 good chunks + 1 bad chunk, no game files.
set -uo pipefail
ROOT="$(cd "$(dirname "$0")/.." && pwd)"
T=$(mktemp -d); trap 'rm -rf "$T"' EXIT
mkdir -p "$T/out/generated"
printf 'int func_a(void){return 1;} /* RECOMP_TODO x87 */\n' > "$T/out/generated/chunk-0000.c"
printf 'int func_b(void){return 2;}\n' > "$T/out/generated/chunk-0001.c"
printf 'int func_c(void){return undeclared_thing;}\n' > "$T/out/generated/chunk-0002.c"
LIFT_OUT="$T/out" WORKERS=2 bash "$ROOT/tools/compile_generated.sh" > "$T/run1.log" 2>&1
python3 - "$T/out/compile-summary.json" <<'PY'
import json,sys
s=json.load(open(sys.argv[1]))
assert s['chunks_total']==3 and s['chunks_compiled']==2, s
assert s['chunks_failed']==1 and s['stop_reason']=='compile_fail', s
assert s['todo_count']>=1 and s['error_kinds'], s
print('compile mock: ok', s)
PY
# Resume: good chunks skipped, bad chunk retried and still fails.
LIFT_OUT="$T/out" WORKERS=2 bash "$ROOT/tools/compile_generated.sh" > "$T/run2.log" 2>&1
grep -q 'chunks 2/3 done, 1 queued' "$T/run2.log"
echo "compile mock resume: ok"
