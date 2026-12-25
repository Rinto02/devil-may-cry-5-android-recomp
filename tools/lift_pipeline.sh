#!/usr/bin/env bash
# Owner-local staged lift pipeline. Generated code stays on this device.
# Usage: bash tools/lift_pipeline.sh ./DevilMayCry5.exe
# Env: CHUNK=1000 MAX_CHUNKS=all WORKERS=8 CHUNK_TIMEOUT=600 LIFT_OUT=~/dmc5-lift-local
# Resume: rerun same command; finished stages/chunks are skipped.
set -uo pipefail
EXE="${1:?usage: lift_pipeline.sh <DevilMayCry5.exe>}"
[ -f "$EXE" ] || { echo "FAIL: exe not found: $EXE"; exit 1; }
EXPECT=1ba17bb03b4666be03e42fe04f214bea23898765a2d37934da73b045320ac6d5
if [ "${DMC5_LIFT_SKIP_SHA:-0}" != 1 ]; then
  GOT=$(sha256sum "$EXE" | awk '{print $1}')
  [ "$GOT" = "$EXPECT" ] || { echo "FAIL: SHA mismatch got=$GOT"; exit 1; }
  echo "SHA OK $GOT"
fi
OUT="${LIFT_OUT:-$HOME/dmc5-lift-local}"; mkdir -p "$OUT/generated" "$OUT/logs"
CHUNK="${CHUNK:-1000}"; MAX_CHUNKS="${MAX_CHUNKS:-100000}"; CHUNK_TIMEOUT="${CHUNK_TIMEOUT:-600}"; WORKERS="${WORKERS:-8}"
STOP_REASON=""
# Log-only status (owner order 2026-12-25: no RAM/thermal guard).
# Never stops the pipeline; RAM/temp are recorded for visibility only.
log_status() {
  local avail_kb avail_mb temp_mc=0 temp_zone=none z v
  avail_kb=$(awk '/MemAvailable/{print $2}' /proc/meminfo 2>/dev/null || echo 0)
  avail_mb=$(( ${avail_kb:-0} / 1024 ))
  for z in /sys/class/thermal/thermal_zone*/temp; do
    v=$(cat "$z" 2>/dev/null || echo 0)
    case "$v" in ''|*[!0-9-]*) continue;; esac
    if [ "$v" -lt 200 ] && [ "$v" -gt 0 ]; then v=$((v*1000)); fi
    if [ "$v" -gt "$temp_mc" ] && [ "$v" -lt 150000 ]; then
      temp_mc=$v; temp_zone=$(basename "$(dirname "$z")"); fi
  done
  echo "status: MemAvailable=${avail_mb}MB temp_max=${temp_mc}mC zone=$temp_zone (log only, no guard)" | tee -a "$OUT/logs/status.log"
  return 0
}
if [ ! -s "$OUT/insn-counts.json" ]; then
  echo "[stage 1/3] objdump counts..."
  objdump -d -M intel "$EXE" > "$OUT/objdump.txt" || { echo "FAIL: objdump"; exit 1; }
  python3 - "$OUT" <<'PY'
import json,re,sys
t=open(sys.argv[1]+'/objdump.txt',errors='ignore').read()
c={'vex_ymm_zmm':len(re.findall(r'\b(?:ymm|zmm)\d+',t)),
   'x87':len(re.findall(r'\b(?:fld|fstp?|fadd|fmul|fcom|fxch|fild)\b',t)),
   'gs_operands':t.count('gs:'),
   'lock_prefixed':len(re.findall(r'\block\b',t)),
   'indirect_call':len(re.findall(r'call\s+qword ptr \[',t))}
json.dump(c,open(sys.argv[1]+'/insn-counts.json','w'),indent=2); print(c)
PY
else echo "[stage 1/3] counts exist, skip"; fi
PC="${PCRECOMP_DIR:-$OUT/pcrecomp}"
if [ ! -d "$PC/.git" ] && [ -z "${PCRECOMP_DIR:-}" ]; then
  git clone https://github.com/sp00nznet/pcrecomp "$PC" || { echo "FAIL: pcrecomp clone"; exit 1; }
fi
if [ -d "$PC/.git" ]; then
  git -C "$PC" checkout --quiet 8988811 || { echo "FAIL: pcrecomp rev 8988811 checkout"; exit 1; }
fi
DIS=$(find "$PC" -name 'disasm64.py' | head -1); LIFT=$(find "$PC" -name 'lift64_cpu.py' | head -1)
[ -n "$DIS" ] && [ -n "$LIFT" ] || { echo "FAIL: pcrecomp tools not found under $PC"; exit 1; }
# Verified rev 8988811: disasm64.py IMAGE [-o catalog.json] [--funcs-txt funcs.txt]
# lift64_cpu.py PE FUNCS_TXT OUT_C [ADDR_HEX ...] (no flags)
if [ ! -s "$OUT/funcs.txt" ]; then
  log_status
  echo "[stage 2/3] disasm64 catalog (can take minutes)..."
  timeout "$CHUNK_TIMEOUT" python3 "$DIS" "$EXE" -o "$OUT/catalog.json" \
    --funcs-txt "$OUT/funcs.txt" > "$OUT/logs/disasm.log" 2>&1
  rc=$?; tail -5 "$OUT/logs/disasm.log" || true
  [ $rc -eq 0 ] && [ -s "$OUT/funcs.txt" ] || { echo "FAIL: disasm64 rc=$rc, see $OUT/logs/disasm.log"; exit 1; }
else echo "[stage 2/3] funcs.txt exists, skip"; fi
TOTAL_FUNCS=$(wc -l < "$OUT/funcs.txt"); echo "catalog functions: $TOTAL_FUNCS"
echo "[stage 3/3] lift chunks of $CHUNK, workers=$WORKERS, max $MAX_CHUNKS this run..."
rm -f "$OUT"/chunk-*
split -l "$CHUNK" -d -a 4 "$OUT/funcs.txt" "$OUT/chunk-"
total_chunks=$(( (TOTAL_FUNCS + CHUNK - 1) / CHUNK ))
split_count=$(ls "$OUT"/chunk-* 2>/dev/null | wc -l)
echo "chunks_total=$total_chunks (split files=$split_count, chunk_size=$CHUNK, workers=$WORKERS)"
[ "$split_count" -eq "$total_chunks" ] || echo "WARN: split count != computed total"
log_status
# Pending = chunks without generated output (resume), capped by MAX_CHUNKS.
PENDING="$OUT/logs/pending.txt"; : > "$PENDING"
initial_done=0; queued=0
for cf in "$OUT"/chunk-*; do
  [ -f "$cf" ] || continue
  base=$(basename "$cf")
  if [ -s "$OUT/generated/$base.c" ]; then initial_done=$((initial_done+1)); continue; fi
  if [ "$queued" -lt "$MAX_CHUNKS" ]; then echo "$cf" >> "$PENDING"; queued=$((queued+1)); fi
done
echo "progress: chunks $initial_done/$total_chunks done, $queued queued this run (workers=$WORKERS)"
export OUT EXE LIFT CHUNK CHUNK_TIMEOUT
export TOTAL_CHUNKS="$total_chunks" INITIAL_DONE="$initial_done"
export START_EPOCH=$(date +%s)
rm -f "$OUT"/logs/chunk-*.fail
# Parallel chunk lift: each worker is one lift64_cpu invocation writing
# its own generated/<chunk>.c + log; failures leave a .fail marker and
# do not stop sibling chunks. Rerun resumes only missing chunks.
xargs -a "$PENDING" -P "$WORKERS" -I{} bash -c '
  cf="$1"; base=$(basename "$cf"); out_c="$OUT/generated/$base.c"
  [ -s "$out_c" ] && exit 0
  addrs=$(awk "{print \$1}" "$cf" | tr "\n" " ")
  echo "lift $base ($(wc -l < "$cf") funcs)..."
  # shellcheck disable=SC2086
  timeout "$CHUNK_TIMEOUT" python3 "$LIFT" "$EXE" "$OUT/funcs.txt" "$out_c" $addrs \
    > "$OUT/logs/$base.log" 2>&1
  rc=$?
  if [ $rc -ne 0 ] || [ ! -s "$out_c" ]; then
    echo "FAIL: lift $base rc=$rc, see $OUT/logs/$base.log"
    rm -f "$out_c"; echo "$rc" > "$OUT/logs/$base.fail"; exit 1
  fi
  done_files=$(ls "$OUT"/generated/chunk-*.c 2>/dev/null | wc -l)
  elapsed=$(( $(date +%s) - START_EPOCH )); [ "$elapsed" -lt 1 ] && elapsed=1
  done_run=$(( done_files - INITIAL_DONE )); [ "$done_run" -lt 1 ] && done_run=1
  rate=$(( done_run * CHUNK * 60 / elapsed ))
  remaining=$(( TOTAL_CHUNKS - done_files ))
  eta=$(( elapsed * remaining / done_run ))
  echo "progress: chunks $done_files/$TOTAL_CHUNKS rate=~${rate} func/min eta=~${eta}s elapsed=${elapsed}s"
' _ {} || true
done_total=$(ls "$OUT"/generated/chunk-*.c 2>/dev/null | wc -l)
failed=$(ls "$OUT"/logs/chunk-*.fail 2>/dev/null | wc -l)
elapsed_total=$(( $(date +%s) - START_EPOCH )); [ "$elapsed_total" -lt 1 ] && elapsed_total=1
done_run=$(( done_total - initial_done ))
if [ "$done_run" -gt 0 ]; then
  echo "rate: ~$(( done_run * CHUNK * 60 / elapsed_total )) func/min this run (${elapsed_total}s, workers=$WORKERS)"
fi
echo "chunks done $done_total/$total_chunks, catalog funcs $TOTAL_FUNCS"
if [ "$failed" -gt 0 ]; then
  STOP_REASON="lift_fail failed_chunks=$failed logs=$OUT/logs/*.fail"
elif [ "$done_total" -lt "$total_chunks" ]; then
  STOP_REASON="max_chunks_reached max=$MAX_CHUNKS"
fi
python3 "$(dirname "$0")/lift_summary.py" "$OUT/generated" "$OUT/lift-summary.json"
[ -z "$STOP_REASON" ] && STOP_REASON="complete"
python3 - "$OUT" "$done_total" "$total_chunks" "$TOTAL_FUNCS" "$STOP_REASON" "$CHUNK" <<'PY'
import json,sys
p=sys.argv[1]+'/lift-summary.json'; s=json.load(open(p))
s.update(chunks_done=int(sys.argv[2]),chunks_total=int(sys.argv[3]),
         catalog_functions=int(sys.argv[4]),stop_reason=sys.argv[5],
         chunk_size=int(sys.argv[6]))
json.dump(s,open(p,'w'),indent=2); print(json.dumps(s))
PY
echo "stop_reason: $STOP_REASON"
echo "DONE send ONLY: $OUT/insn-counts.json $OUT/lift-summary.json"
echo "Resume/continue: rerun same command (workers=$WORKERS, finished chunks skipped)"
case "$STOP_REASON" in lift_fail*) exit 3;; esac
