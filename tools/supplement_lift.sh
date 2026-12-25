#!/usr/bin/env bash
# Owner-local supplement lift: the disasm64 catalog excludes .pdata
# chained-chunk starts, but guest code dispatches to some of them
# (first hit: entry -> 0x144494c50, a .text CRT helper, not .bind /
# not an import thunk). Scan generated C for literal dispatch targets,
# diff against defined L_<va> symbols, lift+compile the missing ones
# as supp-XXXX chunks. Iterates (supp code may reference more).
# Usage: bash tools/supplement_lift.sh /sdcard/Download/DevilMayCry5.exe
set -uo pipefail
EXE="${1:?usage: supplement_lift.sh <DevilMayCry5.exe>}"
[ -f "$EXE" ] || { echo "FAIL: exe not found: $EXE"; exit 1; }
OUT="${LIFT_OUT:-$HOME/dmc5-lift-local}"
GEN="$OUT/generated"; OBJ="$OUT/obj"; LOG="$OUT/logs"
mkdir -p "$GEN" "$OBJ" "$LOG"
WORKERS="${WORKERS:-8}"; CHUNK="${CHUNK:-1000}"
CC="${CC:-clang}"; command -v "$CC" >/dev/null || CC=cc
ROOT="$(cd "$(dirname "$0")/.." && pwd)"
PC="${PCRECOMP_DIR:-$OUT/pcrecomp}"
LIFT=$(find "$PC" -name 'lift64_cpu.py' | head -1)
[ -n "$LIFT" ] || { echo "FAIL: lift64_cpu.py not found under $PC"; exit 1; }
[ -s "$OUT/funcs.txt" ] || { echo "FAIL: $OUT/funcs.txt missing (run lift_pipeline first)"; exit 1; }

for round in 1 2 3; do
  # Missing = literal dispatch targets in generated C with no L_ symbol.
  python3 - "$OUT" "$EXE" <<'PY'
import glob, json, os, re, struct, subprocess, sys
out, exe = sys.argv[1], sys.argv[2]
targets = set()
pat = re.compile(r'dispatch(?:_jmp)?\s*\([^)]*?(0x[0-9a-fA-F]+)')
for cf in glob.glob(os.path.join(out, 'generated', '*.c')):
    t = open(cf, errors='ignore').read()
    for m in pat.finditer(t):
        targets.add(int(m.group(1), 16))
# Explicit known first miss + owner extras.
targets.add(0x144494c50)
for x in os.environ.get('EXTRA_TARGETS', '').split():
    targets.add(int(x, 16))
defined = set()
nm = subprocess.run(['nm', '-g', '--defined-only'] +
                    sorted(glob.glob(os.path.join(out, 'obj', '*.o'))),
                    capture_output=True, text=True)
for line in nm.stdout.splitlines():
    m = re.search(r'\bL_([0-9a-fA-F]{12})\b', line)
    if m: defined.add(int(m.group(1), 16))
missing = sorted(t for t in targets
                 if t not in defined and 0x140001000 <= t < 0x145200000)
# Sizes from .pdata begin/end when present, else gap to next known start.
data = open(exe, 'rb').read()
nt = struct.unpack_from('<I', data, 0x3c)[0]
coff = nt + 4; nsec = struct.unpack_from('<H', data, coff + 2)[0]
opt = coff + 20; opt_size = struct.unpack_from('<H', data, coff + 16)[0]
base = struct.unpack_from('<Q', data, opt + 24)[0]
secs = []
for i in range(nsec):
    s = opt + opt_size + i * 40
    vs, va, rs, rp = struct.unpack_from('<IIII', data, s + 8)
    secs.append((va, vs, rp, rs))
def rva_off(rva):
    for va, vs, rp, rs in secs:
        if va <= rva < va + max(vs, rs): return rp + (rva - va)
    return None
exc_rva, exc_sz = struct.unpack_from('<II', data, opt + 112 + 3 * 8)
sizes = {}
o = rva_off(exc_rva)
if o is not None:
    for i in range(exc_sz // 12):
        b, e, _u = struct.unpack_from('<III', data, o + 12 * i)
        if b and e > b: sizes[base + b] = e - b
known = sorted(defined | set(sizes))
import bisect
lines = []
for t in missing:
    sz = sizes.get(t)
    if not sz:
        i = bisect.bisect_right(known, t)
        sz = (known[i] - t) if i < len(known) else 0x1000
        sz = max(16, min(sz, 0x10000))
    lines.append('0x%X %x sub_%X' % (t, sz, t))
open(os.path.join(out, 'supp-missing.txt'), 'w').write(
    '\n'.join(lines) + ('\n' if lines else ''))
# funcs-supp.txt = catalog + missing (lifter boundary table).
cat = open(os.path.join(out, 'funcs.txt')).read()
open(os.path.join(out, 'funcs-supp.txt'), 'w').write(
    cat + ('\n'.join(lines) + '\n' if lines else ''))
json.dump({'round_targets': len(targets), 'defined': len(defined),
           'missing': len(missing),
           'missing_sample': [hex(t) for t in missing[:20]]},
          open(os.path.join(out, 'supp-scan.json'), 'w'), indent=2)
print('supp scan: targets=%d defined=%d missing=%d' %
      (len(targets), len(defined), len(missing)))
PY
  MISSING=$(wc -l < "$OUT/supp-missing.txt")
  echo "supplement round $round: missing=$MISSING"
  [ "$MISSING" -eq 0 ] && break
  rm -f "$OUT"/suppchunk-*
  split -l "$CHUNK" -d -a 4 "$OUT/supp-missing.txt" "$OUT/suppchunk-"
  export OUT EXE LIFT
  ls "$OUT"/suppchunk-* | xargs -P "$WORKERS" -I{} bash -c '
    cf="$1"; base="supp-$(basename "$cf" | sed "s/suppchunk-//")"
    out_c="$OUT/generated/$base.c"
    [ -s "$out_c" ] && [ -s "$OUT/obj/$base.o" ] && exit 0
    addrs=$(awk "{print \$1}" "$cf" | tr "\n" " ")
    timeout 600 python3 "$LIFT" "$EXE" "$OUT/funcs-supp.txt" "$out_c" $addrs \
      > "$OUT/logs/$base.log" 2>&1 || { echo "FAIL lift $base"; exit 1; }
    echo "lifted $base"
  ' _ {} || { echo "FAIL: supplement lift round $round"; exit 1; }
  # Compile supp chunks -O0 -fPIC (cpu64.h already TEB-patched).
  ls "$GEN"/supp-*.c | xargs -P "$WORKERS" -I{} bash -c '
    cf="$1"; base=$(basename "$cf" .c)
    [ -s "$OUT/obj/$base.o" ] && exit 0
    '"$CC"' -c -O0 -fPIC -g0 -w -ferror-limit=5 \
      -I"'"$ROOT"'/runtime/include" -I"$OUT/generated" -I"$OUT" \
      "$cf" -o "$OUT/obj/$base.o" > "$OUT/logs/$base-compile.log" 2>&1 \
      || { echo "FAIL compile $base (see logs/$base-compile.log)"; exit 1; }
    printf "v2 cc=%s opt=-O0 -fPIC -g0 extra=\n" "'"$CC"'" > "$OUT/obj/$base.o.flags"
    echo "compiled $base"
  ' _ {} || { echo "FAIL: supplement compile round $round"; exit 1; }
done
python3 - "$OUT" <<'PY'
import glob, json, os, sys
out = sys.argv[1]
s = json.load(open(os.path.join(out, 'supp-scan.json')))
s['supp_objects'] = len(glob.glob(os.path.join(out, 'obj', 'supp-*.o')))
s['stop_reason'] = 'complete' if s['missing'] == 0 else 'missing_remain'
json.dump(s, open(os.path.join(out, 'supp-summary.json'), 'w'), indent=2)
print(json.dumps(s, indent=2))
PY
echo "DONE send ONLY: $OUT/supp-summary.json"
echo "Next: ENTRY_CALL=1 EXE=$EXE bash tools/link_entry.sh"
