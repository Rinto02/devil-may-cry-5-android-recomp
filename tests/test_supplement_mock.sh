#!/usr/bin/env bash
set -euo pipefail
TMP=$(mktemp -d); trap 'rm -rf "$TMP"' EXIT
mkdir -p "$TMP/obj" "$TMP/generated" "$TMP/pcrecomp/tools/lift"
cat > "$TMP/generated/chunk-0000.c" <<'EOF2'
void dispatch(void *cpu, unsigned long long t);
void L_000144492134(void *cpu) { dispatch(cpu, 0x144494c50ULL); }
EOF2
printf '0x144492134 100 sub_144492134\n' > "$TMP/funcs.txt"
cc -c -O0 -fPIC "$TMP/generated/chunk-0000.c" -o "$TMP/obj/chunk-0000.o"
# Fake lifter: emits the requested L_ symbols.
cat > "$TMP/pcrecomp/tools/lift/lift64_cpu.py" <<'PY'
import sys
out, addrs = sys.argv[3], sys.argv[4:]
with open(out, 'w') as f:
    for a in addrs:
        f.write('void L_%012x(void *cpu) { (void)cpu; }\n' % int(a, 16))
PY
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
print('supplement mock OK', s)
PY
