#!/usr/bin/env bash
set -euo pipefail
TMP=$(mktemp -d); trap 'rm -rf "$TMP"' EXIT
mkdir -p "$TMP/obj" "$TMP/generated" "$TMP/pcrecomp"
cat > "$TMP/generated/chunk-0000.c" <<'EOF2'
#define RECOMP_TODO(x) ((void)0)
__attribute__((weak)) int helper_ext(void);
void dispatch(void *cpu, unsigned long long target);
void L_000144494c50(void *cpu) { (void)cpu; }
void sub_144492134(void *cpu) {
  RECOMP_TODO(div);
  dispatch(cpu, 0x144494c50ULL); /* supplement symbol via self handle */
  dispatch(cpu, 0x7f1000000000ULL); /* synthetic import slot 0 */
  dispatch(cpu, 0x7f2000000000ULL); /* exit sentinel */
}
int use_it(void) { return helper_ext(); }
EOF2
printf '#define RECOMP_TODO(x) ((void)0)\n' > "$TMP/pcrecomp/cpu64.h"
cc -c -O0 -fPIC "$TMP/generated/chunk-0000.c" -o "$TMP/obj/chunk-0000.o"
printf 'v3 cc=cc opt=-O0 -fPIC -g0 extra=\n' > "$TMP/obj/chunk-0000.o.flags"
# Synthetic PE32+ with one import (KERNEL32!GetCurrentProcessId).
python3 - "$TMP/fake.exe" <<'PY'
import struct, sys
data = bytearray(0x3000)
data[0:2] = b'MZ'
struct.pack_into('<I', data, 0x3c, 0x80)
nt = 0x80
data[nt:nt+4] = b'PE\0\0'
coff = nt + 4
struct.pack_into('<HHIIIHH', data, coff, 0x8664, 2, 0, 0, 0, 240, 0x22)
opt = coff + 20
struct.pack_into('<H', data, opt, 0x20b)
struct.pack_into('<Q', data, opt + 24, 0x140000000)
struct.pack_into('<I', data, opt + 56, 0x3000)   # size_of_image
struct.pack_into('<I', data, opt + 60, 0x400)    # size_of_headers
struct.pack_into('<I', data, opt + 108, 16)      # num dirs
struct.pack_into('<II', data, opt + 112 + 8, 0x2100, 40)  # import dir
sec = opt + 240
for i, (name, va) in enumerate([(b'.text', 0x1000), (b'.rdata', 0x2000)]):
    s = sec + i * 40
    data[s:s+len(name)] = name
    struct.pack_into('<IIII', data, s + 8, 0x1000, va, 0x1000, va)
# import descriptor at RVA 0x2100: OFT=0x2200 Name=0x2300 FT=0x2000
struct.pack_into('<IIIII', data, 0x2100, 0x2200, 0, 0, 0x2300, 0x2000)
struct.pack_into('<Q', data, 0x2200, 0x2400)     # INT -> hint/name
struct.pack_into('<Q', data, 0x2000, 0x2400)     # IAT
data[0x2300:0x230d] = b'KERNEL32.dll\0'
data[0x2402:0x2417] = b'GetCurrentProcessId\0'
open(sys.argv[1], 'wb').write(data)
PY
ENTRY_CALL=1 EXE="$TMP/fake.exe" LIFT_OUT="$TMP" bash tools/link_entry.sh > "$TMP/out.txt"
! grep -q 'WARNING:.*lack -fPIC' "$TMP/out.txt"
python3 - "$TMP/link-summary.json" <<'PY'
import json, sys
s = json.load(open(sys.argv[1]))
assert s['link_rc'] == 0, s
# -llog attempts must fall through on host (no liblog) to a working
# combo; on Termux the -llog combo wins for __android_log_print.
assert 'link_extra_libs' in s and 'link_log_tail' in s, s
assert s['harness_rc'] == '0', s
log = '\n'.join(s['entry_log'])
assert 'image_map=ok' in log and 'bound_shims=1' in log, log
assert 'import #0' in log and 'GetCurrentProcessId' in log, log
assert 'entry_call=returned' in log, log
assert 'self_handle=registered' in log, log
assert 'probe L_000144494c50 handle=ok' in log, log
assert 'L_000144494c50=resolved via=self_handle' in log, log
assert s['exact_144494c50_defined'] is True, s
assert s['entry_candidates'], s
assert 'entry_log_tail' in s and 'abort_reason' in s, s
print('link_entry mock OK', s['entry_candidates'])
PY

grep -q 'VERDICT link_rc=0' "$TMP/out.txt"
grep -q 'entry trace tail' "$TMP/out.txt"
