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

# Mid-function alias case (owner dispatch #19): bnd jae target
# 0x144491d82 inside defined 0x144491d40 must be lifted as a
# tail-entry alias L_000144491d82, not classified complete_with_mid.
TMP3=$(mktemp -d); trap 'rm -rf "$TMP" "$TMP2" "$TMP3"' EXIT
mkdir -p "$TMP3/obj" "$TMP3/generated" "$TMP3/pcrecomp/tools/lift" \
  "$TMP3/pcrecomp/runtime/recomp64_cpu"
cp "$TMP/pcrecomp/runtime/recomp64_cpu/cpu64.h" \
   "$TMP3/pcrecomp/runtime/recomp64_cpu/"
cp "$TMP/pcrecomp/tools/lift/lift64_cpu.py" "$TMP3/pcrecomp/tools/lift/"
cat > "$TMP3/generated/chunk-0000.c" <<'EOF3'
void dispatch(void *cpu, unsigned long long t);
void L_000144491d40(void *cpu) { dispatch(cpu, 0x144491d82ULL); }
void L_000144494c50(void *cpu) { (void)cpu; }
EOF3
printf '0x144491d40 100 sub_144491d40\n' > "$TMP3/funcs.txt"
cc -c -O0 -fPIC "$TMP3/generated/chunk-0000.c" -o "$TMP3/obj/chunk-0000.o"
# PE with one section + .pdata: containing fn RVA 0x4491d40 size 0x100.
python3 - "$TMP3/fake.exe" <<'PY'
import struct, sys
data = bytearray(0x2000); data[0:2] = b'MZ'
struct.pack_into('<I', data, 0x3c, 0x80); data[0x80:0x84] = b'PE\0\0'
struct.pack_into('<HHIIIHH', data, 0x84, 0x8664, 1, 0, 0, 0, 240, 0x22)
opt = 0x98
struct.pack_into('<H', data, opt, 0x20b)
struct.pack_into('<Q', data, opt + 24, 0x140000000)
# exception directory (index 3) -> RVA 0x1000, one 12-byte entry
struct.pack_into('<II', data, opt + 112 + 3 * 8, 0x1000, 12)
sec = opt + 240
data[sec:sec+8] = b'.rdata\0\0'
struct.pack_into('<IIII', data, sec + 8, 0x1000, 0x1000, 0x1000, 0x1000)
struct.pack_into('<III', data, 0x1000, 0x4491d40, 0x4491e40, 0)
open(sys.argv[1], 'wb').write(data)
PY
LIFT_OUT="$TMP3" PCRECOMP_DIR="$TMP3/pcrecomp" \
  bash tools/supplement_lift.sh "$TMP3/fake.exe" > "$TMP3/out.txt"
grep -q 'mid_function=1' "$TMP3/out.txt"
nm -g --defined-only "$TMP3"/obj/supp-*.o | grep -qi 'L_000144491d82'
python3 - "$TMP3/supp-summary.json" <<'PY'
import json, sys
s = json.load(open(sys.argv[1]))
assert s['missing'] == 0 and not s['mid_function'], s
assert s['stop_reason'] == 'complete', s
print('supplement mid-alias mock OK', s)
PY

# Batch-target case (device 2026-12-28): vtable qwords + address-taken
# constant pointing at leaf functions (no .pdata, no dispatch literal)
# must ALL lift in one supplement pass, not one per game restart.
TMP4=$(mktemp -d); trap 'rm -rf "$TMP" "$TMP2" "$TMP3" "$TMP4"' EXIT
mkdir -p "$TMP4/obj" "$TMP4/generated" "$TMP4/pcrecomp/tools/lift" \
  "$TMP4/pcrecomp/runtime/recomp64_cpu"
cp "$TMP/pcrecomp/runtime/recomp64_cpu/cpu64.h" \
   "$TMP4/pcrecomp/runtime/recomp64_cpu/"
cp "$TMP/pcrecomp/tools/lift/lift64_cpu.py" "$TMP4/pcrecomp/tools/lift/"
cat > "$TMP4/generated/chunk-0000.c" <<'EOF4'
void dispatch(void *cpu, unsigned long long t);
void L_000144494c50(void *cpu) { (void)cpu; }
unsigned long long cb = 0x140001300ULL;
EOF4
printf '0x144494c50 100 sub_144494c50\n' > "$TMP4/funcs.txt"
cc -c -O0 -fPIC "$TMP4/generated/chunk-0000.c" -o "$TMP4/obj/chunk-0000.o"
python3 - "$TMP4/fake.exe" <<'PY'
import struct, sys
data = bytearray(0x3000); data[0:2] = b'MZ'
struct.pack_into('<I', data, 0x3c, 0x80); data[0x80:0x84] = b'PE\0\0'
struct.pack_into('<HHIIIHH', data, 0x84, 0x8664, 2, 0, 0, 0, 240, 0x22)
opt = 0x98
struct.pack_into('<H', data, opt, 0x20b)
struct.pack_into('<Q', data, opt + 24, 0x140000000)
sec = opt + 240
data[sec:sec+8] = b'.text\0\0\0'
struct.pack_into('<IIII', data, sec + 8, 0x1000, 0x1000, 0x1000, 0x1000)
struct.pack_into('<I', data, sec + 36, 0x60000020)  # CODE|EXECUTE|READ
sec += 40
data[sec:sec+8] = b'.rdata\0\0'
struct.pack_into('<IIII', data, sec + 8, 0x1000, 0x2000, 0x1000, 0x2000)
struct.pack_into('<I', data, sec + 36, 0x40000040)  # INITIALIZED|READ
# vtable: two leaf-fn pointers + one data pointer (must be ignored)
struct.pack_into('<QQQ', data, 0x2000, 0x140001100, 0x140001200, 0x140002100)
open(sys.argv[1], 'wb').write(data)
PY
LIFT_OUT="$TMP4" PCRECOMP_DIR="$TMP4/pcrecomp" \
  bash tools/supplement_lift.sh "$TMP4/fake.exe" > "$TMP4/out.txt"
grep -q 'batch_targets=3' "$TMP4/out.txt" || { cat "$TMP4/out.txt"; exit 1; }
for sym in L_000140001100 L_000140001200 L_000140001300; do
  nm -g --defined-only "$TMP4"/obj/supp-*.o | grep -qi "$sym"
done
python3 - "$TMP4/supp-summary.json" <<'PY'
import json, sys
s = json.load(open(sys.argv[1]))
assert s['missing'] == 0 and s['stop_reason'] == 'complete', s
print('supplement batch-target mock OK', s)
PY

# Stale duplicate + compile-abort split (device 2026-12-28):
# crash-batch supp-r1-0213.c duplicates hashed chunk symbols ->
# quarantine, not duplicate-symbol link death. A supp chunk whose
# compile aborts (rc=134 OOM) splits into parts that compile.
TMP5=$(mktemp -d); trap 'rm -rf "$TMP" "$TMP2" "$TMP3" "$TMP4" "$TMP5"' EXIT
mkdir -p "$TMP5/obj" "$TMP5/generated" "$TMP5/pcrecomp/tools/lift" \
  "$TMP5/pcrecomp/runtime/recomp64_cpu"
cp "$TMP/pcrecomp/runtime/recomp64_cpu/cpu64.h" \
   "$TMP5/pcrecomp/runtime/recomp64_cpu/"
cp "$TMP/pcrecomp/tools/lift/lift64_cpu.py" "$TMP5/pcrecomp/tools/lift/"
cp "$TMP/generated/chunk-0000.c" "$TMP5/generated/"
cp "$TMP/obj/chunk-0000.o" "$TMP5/obj/"
cp "$TMP/funcs.txt" "$TMP/fake.exe" "$TMP5/"
# Hashed chunk: 8 functions incl. the dispatched target.
python3 - "$TMP5/generated/supp-r1-0000-aaaaaaaa.c" <<'PY'
import sys
with open(sys.argv[1], 'w') as f:
    f.write('#include "cpu64.h"\n')
    f.write('void L_000144494c50(void *cpu) { (void)cpu; }\n')
    for i in range(7):
        f.write('void L_000140001%03x(void *cpu) { (void)cpu; }\n' % (0x100 + i))
PY
# Stale crash chunk duplicating one symbol.
printf 'void L_000144494c50(void *cpu) { (void)cpu; }\n' \
  > "$TMP5/generated/supp-r1-0213.c"
# Fake compiler: abort (OOM) on TUs with >2 L_ functions.
cat > "$TMP5/fakecc" <<'EOF2'
#!/usr/bin/env bash
for a in "$@"; do case "$a" in *.c)
  n=$(grep -c '^void L_' "$a")
  [ "$n" -gt 2 ] && { echo Aborted >&2; exit 134; }
;; esac; done
args=(); for a in "$@"; do case "$a" in -ferror-limit=*) ;; *) args+=("$a");; esac; done; exec cc "${args[@]}"
EOF2
chmod +x "$TMP5/fakecc"
LIFT_OUT="$TMP5" PCRECOMP_DIR="$TMP5/pcrecomp" CC="$TMP5/fakecc" \
  bash tools/supplement_lift.sh "$TMP5/fake.exe" > "$TMP5/out.txt" 2>&1 || \
  { cat "$TMP5/out.txt"; exit 1; }
grep -q 'quarantine stale duplicate supp-r1-0213' "$TMP5/out.txt"
grep -q 'compile abort supp-r1-0000-aaaaaaaa rc=134; split' "$TMP5/out.txt"
test -f "$TMP5/quarantine/supp-r1-0213.c"
ls "$TMP5"/obj/supp-r1-0000-aaaaaaaa-p*.o >/dev/null
grep -qi L_000144494c50 <<< "$(nm -g --defined-only "$TMP5"/obj/supp-*.o)"
python3 - "$TMP5/supp-summary.json" <<'PY'
import json, sys
s = json.load(open(sys.argv[1]))
assert s['missing'] == 0 and s['stop_reason'] == 'complete', s
print('supplement stale-duplicate+abort-split mock OK', s)
PY

# APK run.log harvest (device 2026-12-28): unresolved computed jump
# 0x14438aabc existed only in the APK run.log, never in entry.log or
# as a dispatch literal. APP_LOG must harvest it and lift the
# mid-function tail alias in the same supplement pass.
TMP6=$(mktemp -d); trap 'rm -rf "$TMP" "$TMP2" "$TMP3" "$TMP4" "$TMP5" "$TMP6"' EXIT
mkdir -p "$TMP6/obj" "$TMP6/generated" "$TMP6/pcrecomp/tools/lift" \
  "$TMP6/pcrecomp/runtime/recomp64_cpu" "$TMP6/app"
cp "$TMP/pcrecomp/runtime/recomp64_cpu/cpu64.h" \
   "$TMP6/pcrecomp/runtime/recomp64_cpu/"
cp "$TMP/pcrecomp/tools/lift/lift64_cpu.py" "$TMP6/pcrecomp/tools/lift/"
cp "$TMP3/fake.exe" "$TMP6/"
cat > "$TMP6/generated/chunk-0000.c" <<'EOF6'
void L_000144491d40(void *cpu) { (void)cpu; }
void L_000144494c50(void *cpu) { (void)cpu; }
EOF6
printf '0x144491d40 100 sub_144491d40\n' > "$TMP6/funcs.txt"
cc -c -O0 -fPIC "$TMP6/generated/chunk-0000.c" -o "$TMP6/obj/chunk-0000.o"
printf 'checkpoint FATAL unresolved dispatch_jmp target=0x144491d82 name=L_000144491d82\n' \
  > "$TMP6/app/run.log"
LIFT_OUT="$TMP6" PCRECOMP_DIR="$TMP6/pcrecomp" APP_LOG="$TMP6/app/run.log" \
  bash tools/supplement_lift.sh "$TMP6/fake.exe" > "$TMP6/out.txt" 2>&1 || \
  { cat "$TMP6/out.txt"; exit 1; }
grep -q 'mid_function=1' "$TMP6/out.txt"
nm -g --defined-only "$TMP6"/obj/supp-*.o | grep -qi 'L_000144491d82'
echo "supplement app-log harvest mock OK"

# Switch-case batch (device 2026-12-28): latest FATAL is one jump-table
# case; sibling cases in the same containing function must lift in the
# SAME pass, not one crash per case. Jump table = dword RVAs in .rdata.
TMP7=$(mktemp -d); trap 'rm -rf "$TMP" "$TMP2" "$TMP3" "$TMP4" "$TMP5" "$TMP6" "$TMP7"' EXIT
mkdir -p "$TMP7/obj" "$TMP7/generated" "$TMP7/pcrecomp/tools/lift" \
  "$TMP7/pcrecomp/runtime/recomp64_cpu" "$TMP7/app"
cp "$TMP/pcrecomp/runtime/recomp64_cpu/cpu64.h" \
   "$TMP7/pcrecomp/runtime/recomp64_cpu/"
cp "$TMP/pcrecomp/tools/lift/lift64_cpu.py" "$TMP7/pcrecomp/tools/lift/"
cp "$TMP6/generated/chunk-0000.c" "$TMP7/generated/"
cp "$TMP6/funcs.txt" "$TMP7/"
cc -c -O0 -fPIC "$TMP7/generated/chunk-0000.c" -o "$TMP7/obj/chunk-0000.o"
python3 - "$TMP3/fake.exe" "$TMP7/fake.exe" <<'PY'
import struct, sys
data = bytearray(open(sys.argv[1], 'rb').read())
# .rdata jump table at file 0x1100: three case RVAs inside the fn
# (0x4491d40..0x4491e40) + one outside (must be ignored).
struct.pack_into('<IIII', data, 0x1100,
                 0x4491d82, 0x4491d90, 0x4491da0, 0x4492000)
open(sys.argv[2], 'wb').write(data)
PY
printf 'checkpoint FATAL unresolved dispatch_jmp target=0x144491d82 name=L_000144491d82\n' \
  > "$TMP7/app/run.log"
LIFT_OUT="$TMP7" PCRECOMP_DIR="$TMP7/pcrecomp" APP_LOG="$TMP7/app/run.log" \
  bash tools/supplement_lift.sh "$TMP7/fake.exe" > "$TMP7/out.txt" 2>&1 || \
  { cat "$TMP7/out.txt"; exit 1; }
grep -q 'switch_batch' "$TMP7/out.txt" || { cat "$TMP7/out.txt"; exit 1; }
for sym in L_000144491d82 L_000144491d90 L_000144491da0; do
  nm -g --defined-only "$TMP7"/obj/supp-*.o | grep -qi "$sym" || \
    { echo "FAIL switch batch missing $sym"; cat "$TMP7/out.txt"; exit 1; }
done
echo "supplement switch-batch mock OK"

# Seed batch (device 2026-12-29): prev target lifted, loading
# advanced, NEW target crashed. Supplement must seed from
# run.log.prev (run.log FATAL-free after relaunch) AND caller
# stack, expanding switch cases in the same pass.
TMP8=$(mktemp -d); trap 'rm -rf "$TMP" "$TMP2" "$TMP3" "$TMP4" "$TMP5" "$TMP6" "$TMP7" "$TMP8"' EXIT
mkdir -p "$TMP8/obj" "$TMP8/generated" "$TMP8/pcrecomp/tools/lift" \
  "$TMP8/pcrecomp/runtime/recomp64_cpu" "$TMP8/app"
cp "$TMP/pcrecomp/runtime/recomp64_cpu/cpu64.h" \
   "$TMP8/pcrecomp/runtime/recomp64_cpu/"
cp "$TMP/pcrecomp/tools/lift/lift64_cpu.py" "$TMP8/pcrecomp/tools/lift/"
cp "$TMP7/fake.exe" "$TMP8/"
cp "$TMP6/generated/chunk-0000.c" "$TMP8/generated/"
cp "$TMP6/funcs.txt" "$TMP8/"
cc -c -O0 -fPIC "$TMP8/generated/chunk-0000.c" -o "$TMP8/obj/chunk-0000.o"
printf 'checkpoint lifecycle onResume\n' > "$TMP8/app/run.log"
printf 'checkpoint FATAL unresolved dispatch_jmp target=0x144491d82 name=L_000144491d82\ncheckpoint unresolved_stack rsp=0x0: [0]=0x144491d50*\n' \
  > "$TMP8/app/run.log.prev"
LIFT_OUT="$TMP8" PCRECOMP_DIR="$TMP8/pcrecomp" APP_LOG="$TMP8/app/run.log" \
  bash tools/supplement_lift.sh "$TMP8/fake.exe" > "$TMP8/out.txt" 2>&1 || \
  { cat "$TMP8/out.txt"; exit 1; }
grep -q 'unresolved seeds=' "$TMP8/out.txt" || { cat "$TMP8/out.txt"; exit 1; }
for sym in L_000144491d82 L_000144491d90 L_000144491da0; do
  nm -g --defined-only "$TMP8"/obj/supp-*.o | grep -qi "$sym" || \
    { echo "FAIL seed-batch missing $sym"; cat "$TMP8/out.txt"; exit 1; }
done
echo "supplement seed-batch prev+stack mock OK"
