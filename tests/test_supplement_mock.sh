#!/usr/bin/env bash
set -euo pipefail
TMP=$(mktemp -d); trap 'rm -rf "$TMP"' EXIT
mkdir -p "$TMP/obj" "$TMP/generated" "$TMP/pcrecomp/tools/lift" \
  "$TMP/pcrecomp/runtime/recomp64_cpu"
# Generated C includes cpu64.h by bare name (as real lift output
# does); supplement compile must add pcrecomp header dirs like
# compile_generated.sh or it fails 'cpu64.h file not found'.
printf '#define SUPP_CPU64_OK 1\n' > "$TMP/pcrecomp/runtime/recomp64_cpu/cpu64.h"
cat > "$TMP/generated/chunk-0000.c" <<'EOF2'
void dispatch(void *cpu, unsigned long long t);
void L_000144492134(void *cpu) { dispatch(cpu, 0x144494c50ULL); }
EOF2
printf '0x144492134 100 sub_144492134\n' > "$TMP/funcs.txt"
cc -c -O0 -fPIC "$TMP/generated/chunk-0000.c" -o "$TMP/obj/chunk-0000.o"
# Fake lifter: emits requested L_ symbols, each dispatching to the
# next in a chain, so closure needs >3 rounds (owner run still had
# 406 missing after 3). Chain ends at 0x140005000 (leaf).
cat > "$TMP/pcrecomp/tools/lift/lift64_cpu.py" <<'PY'
import sys
out, addrs = sys.argv[3], sys.argv[4:]
chain = {0x144494c50: 0x140001000, 0x140001000: 0x140002000,
         0x140002000: 0x140003000, 0x140003000: 0x140004000,
         0x140004000: 0x140005000}
with open(out, 'w') as f:
    f.write('#include "cpu64.h"\n')
    f.write('void dispatch(void *cpu, unsigned long long t);\n')
    for a in addrs:
        va = int(a, 16)
        nxt = chain.get(va)
        body = ('dispatch(cpu, 0x%xULL);' % nxt) if nxt else '(void)cpu;'
        f.write('void L_%012x(void *cpu) { int ok = SUPP_CPU64_OK; '
                '(void)ok; %s }\n' % (va, body))
PY
# Stale supp C from a shifted missing list must not satisfy the
# lift skip check (owner run: supp-0000/0001 existed with old set).
printf 'void stale_marker(void) {}\n' > "$TMP/generated/supp-r1-0000.c"
# Minimal PE for pdata size lookup (no exception dir).
python3 - "$TMP/fake.exe" <<'PY'
import struct, sys
data = bytearray(0x1000); data[0:2] = b'MZ'
struct.pack_into('<I', data, 0x3c, 0x80); data[0x80:0x84] = b'PE\0\0'
struct.pack_into('<HHIIIHH', data, 0x84, 0x8664, 0, 0, 0, 0, 240, 0x22)
struct.pack_into('<H', data, 0x98, 0x20b)
struct.pack_into('<Q', data, 0x98 + 24, 0x140000000)
open(sys.argv[1], 'wb').write(data)
PY
LIFT_OUT="$TMP" PCRECOMP_DIR="$TMP/pcrecomp" \
  bash tools/supplement_lift.sh "$TMP/fake.exe" > "$TMP/out.txt"
python3 - "$TMP/supp-summary.json" <<'PY'
import json, sys
s = json.load(open(sys.argv[1]))
assert s['missing'] == 0 and s['supp_objects'] >= 1, s
assert s['rounds_run'] >= 6, s
assert s['exact_144494c50_defined'] is True, s
assert s['stop_reason'] == 'complete', s
print('supplement mock OK', s)
PY
# Failure case: broken supp C must exit nonzero, print the compile
# log tail, and still write supp-summary.json with error kinds.
TMP2=$(mktemp -d); trap 'rm -rf "$TMP" "$TMP2"' EXIT
mkdir -p "$TMP2/obj" "$TMP2/generated" "$TMP2/pcrecomp/tools/lift"
cp "$TMP/generated/chunk-0000.c" "$TMP2/generated/"
cp "$TMP/obj/chunk-0000.o" "$TMP2/obj/"
cp "$TMP/funcs.txt" "$TMP/fake.exe" "$TMP2/"
cat > "$TMP2/pcrecomp/tools/lift/lift64_cpu.py" <<'PY'
import sys
out, addrs = sys.argv[3], sys.argv[4:]
with open(out, 'w') as f:
    f.write('#include "no_such_header_xyz.h"\n')
    for a in addrs:
        f.write('void L_%012x(void *cpu) { (void)cpu; }\n' % int(a, 16))
PY
if LIFT_OUT="$TMP2" PCRECOMP_DIR="$TMP2/pcrecomp" \
     bash tools/supplement_lift.sh "$TMP2/fake.exe" > "$TMP2/out.txt" 2>&1; then
  echo "FAIL: broken supplement compile unexpectedly succeeded"; exit 1
fi
grep -q 'no_such_header_xyz.h' "$TMP2/out.txt"
python3 - "$TMP2/supp-summary.json" <<'PY'
import json, sys
s = json.load(open(sys.argv[1]))
assert s['stop_reason'] == 'compile_fail', s
assert s['error_kinds'].get('missing_header', 0) >= 1, s
assert s['log_tails'], s
print('supplement fail-summary mock OK', s['error_kinds'])
PY
