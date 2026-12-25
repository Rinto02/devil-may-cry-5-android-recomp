#!/usr/bin/env bash
# Owner-local whole-image lift pipeline. Generated code stays on this device.
# Usage: bash tools/lift_pipeline.sh ./DevilMayCry5.exe
set -euo pipefail
EXE="${1:?usage: lift_pipeline.sh <DevilMayCry5.exe>}"
[ -f "$EXE" ] || { echo "FAIL: exe not found: $EXE"; exit 1; }
EXPECT=1ba17bb03b4666be03e42fe04f214bea23898765a2d37934da73b045320ac6d5
GOT=$(sha256sum "$EXE" | awk '{print $1}')
[ "$GOT" = "$EXPECT" ] || { echo "FAIL: SHA mismatch got=$GOT"; exit 1; }
echo "SHA OK $GOT"
OUT="${LIFT_OUT:-$HOME/dmc5-lift-local}"; mkdir -p "$OUT/generated"
# Instruction counts via objdump (Capstone-free; linear sweep, upper bound)
objdump -d -M intel "$EXE" > "$OUT/objdump.txt"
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
# pcrecomp (MIT) pinned; clone owner-local only, never commit generated output
PC="$OUT/pcrecomp"
[ -d "$PC/.git" ] || git clone https://github.com/sp00nznet/pcrecomp "$PC"
git -C "$PC" checkout --quiet 8988811 || { echo "FAIL: pcrecomp rev 8988811 checkout"; exit 1; }
DIS=$(find "$PC" -name 'disasm64.py' | head -1); LIFT=$(find "$PC" -name 'lift64_cpu.py' | head -1)
[ -n "$DIS" ] && [ -n "$LIFT" ] || { echo "FAIL: pcrecomp tools not found"; find "$PC" -name '*.py' | head -20; exit 1; }
python3 "$DIS" --help > "$OUT/disasm-help.txt" 2>&1 || true
python3 "$LIFT" --help > "$OUT/lift-help.txt" 2>&1 || true
echo "pcrecomp tools: $DIS $LIFT (help saved; run lift per help, output -> $OUT/generated)"
python3 "$(dirname "$0")/lift_summary.py" "$OUT/generated" "$OUT/lift-summary.json"
echo "DONE summary: $OUT/insn-counts.json $OUT/lift-summary.json (send ONLY these + help txts)"
