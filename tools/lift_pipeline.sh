#!/usr/bin/env bash
# Owner-local staged lift pipeline. Generated code stays on this device.
# Usage: bash tools/lift_pipeline.sh ./DevilMayCry5.exe
# Env: CHUNK=1000 MAX_CHUNKS=10 CHUNK_TIMEOUT=600 LIFT_OUT=~/dmc5-lift-local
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
CHUNK="${CHUNK:-1000}"; MAX_CHUNKS="${MAX_CHUNKS:-10}"; CHUNK_TIMEOUT="${CHUNK_TIMEOUT:-600}"
STOP_REASON=""
guard() {
  local avail_kb avail_mb temp_mc=0 temp_zone=none z v
  avail_kb=$(awk '/MemAvailable/{print $2}' /proc/meminfo 2>/dev/null || echo 9999999)
  avail_mb=$(( ${avail_kb:-9999999} / 1024 ))
  for z in /sys/class/thermal/thermal_zone*/temp; do
    v=$(cat "$z" 2>/dev/null || echo 0)
    case "$v" in ''|*[!0-9-]*) continue;; esac
    if [ "$v" -lt 200 ] && [ "$v" -gt 0 ]; then v=$((v*1000)); fi
    if [ "$v" -gt "$temp_mc" ] && [ "$v" -lt 150000 ]; then
      temp_mc=$v; temp_zone=$(basename "$(dirname "$z")"); fi
  done
  echo "guard: MemAvailable=${avail_mb}MB (min ${MIN_FREE_MB:-800}MB) temp_max=${temp_mc}mC zone=$temp_zone (max 40000mC)" | tee -a "$OUT/logs/guard.log"
  if [ "$avail_mb" -lt "${MIN_FREE_MB:-800}" ]; then
    STOP_REASON="guard_ram avail_mb=$avail_mb min_mb=${MIN_FREE_MB:-800}"
    echo "STOP: $STOP_REASON. Close apps, rerun same command to resume."
    return 1; fi
  if [ "$temp_mc" -gt 40000 ]; then
    STOP_REASON="guard_thermal temp_mc=$temp_mc zone=$temp_zone max_mc=40000"
    echo "STOP: $STOP_REASON. Cool phone, rerun same command to resume."
    return 1; fi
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
  guard || exit 3
  echo "[stage 2/3] disasm64 catalog (can take minutes)..."
  timeout "$CHUNK_TIMEOUT" python3 "$DIS" "$EXE" -o "$OUT/catalog.json" \
    --funcs-txt "$OUT/funcs.txt" > "$OUT/logs/disasm.log" 2>&1
  rc=$?; tail -5 "$OUT/logs/disasm.log" || true
  [ $rc -eq 0 ] && [ -s "$OUT/funcs.txt" ] || { echo "FAIL: disasm64 rc=$rc, see $OUT/logs/disasm.log"; exit 1; }
else echo "[stage 2/3] funcs.txt exists, skip"; fi
TOTAL_FUNCS=$(wc -l < "$OUT/funcs.txt"); echo "catalog functions: $TOTAL_FUNCS"
echo "[stage 3/3] lift chunks of $CHUNK, max $MAX_CHUNKS this run..."
rm -f "$OUT"/chunk-*
split -l "$CHUNK" -d -a 4 "$OUT/funcs.txt" "$OUT/chunk-"
done_this_run=0; done_total=0
total_chunks=$(( (TOTAL_FUNCS + CHUNK - 1) / CHUNK ))
split_count=$(ls "$OUT"/chunk-* 2>/dev/null | wc -l)
echo "chunks_total=$total_chunks (split files=$split_count, chunk_size=$CHUNK)"
[ "$split_count" -eq "$total_chunks" ] || echo "WARN: split count != computed total"
for cf in "$OUT"/chunk-*; do
  [ -f "$cf" ] || continue
  base=$(basename "$cf"); out_c="$OUT/generated/$base.c"
  if [ -s "$out_c" ]; then done_total=$((done_total+1)); continue; fi
  if [ "$done_this_run" -ge "$MAX_CHUNKS" ]; then
    STOP_REASON="max_chunks_reached max=$MAX_CHUNKS"; break; fi
  guard || break
  addrs=$(awk '{print $1}' "$cf" | tr '\n' ' ')
  echo "lift $base ($(wc -l < "$cf") funcs)..."
  # shellcheck disable=SC2086
  timeout "$CHUNK_TIMEOUT" python3 "$LIFT" "$EXE" "$OUT/funcs.txt" "$out_c" $addrs \
    > "$OUT/logs/$base.log" 2>&1
  rc=$?
  if [ $rc -ne 0 ] || [ ! -s "$out_c" ]; then
    echo "FAIL: lift $base rc=$rc, see $OUT/logs/$base.log"; rm -f "$out_c"
    STOP_REASON="lift_fail chunk=$base rc=$rc log=$OUT/logs/$base.log"; break
  fi
  done_this_run=$((done_this_run+1)); done_total=$((done_total+1))
  echo "progress: chunks $done_total/$total_chunks (this run +$done_this_run)"
done
echo "chunks done $done_total/$total_chunks, catalog funcs $TOTAL_FUNCS"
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
echo "Resume/continue: rerun same command (MAX_CHUNKS=$MAX_CHUNKS per run)"
case "$STOP_REASON" in guard_*|lift_fail*) exit 3;; esac
