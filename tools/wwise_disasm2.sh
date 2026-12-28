#!/usr/bin/env bash
# Second pass on YOUR OWN exe: where the audio device is created, and who
# calls the shutdown functions. Game-derived output: never commit it.
# Usage: bash tools/wwise_disasm2.sh [path/to/DevilMayCry5.exe]
set -euo pipefail
EXE="${1:-${EXE:-${GAME_DIR:-/sdcard/Download/Maglev/DevilMayCry5}/DevilMayCry5.exe}}"
OUT="${OUT:-/sdcard/Download/wwise-disasm2.txt}"
OBJDUMP="${OBJDUMP:-objdump}"
[ -f "$EXE" ] || { echo "exe not found: $EXE (pass the path as argument)"; exit 1; }
command -v "$OBJDUMP" >/dev/null || { echo "install first: pkg install binutils"; exit 1; }
command -v python3 >/dev/null || { echo "install first: pkg install python"; exit 1; }
# IAT slot address of ole32!CoCreateInstance, read from the PE import table
SLOT=$(python3 - "$EXE" <<'PY'
import struct, sys
f = open(sys.argv[1], 'rb')
def at(off, n):
    f.seek(off); return f.read(n)
pe = struct.unpack('<I', at(0x3c, 4))[0]
nsec = struct.unpack('<H', at(pe + 6, 2))[0]
optsz = struct.unpack('<H', at(pe + 20, 2))[0]
opt = pe + 24
base = struct.unpack('<Q', at(opt + 24, 8))[0]
imp = struct.unpack('<I', at(opt + 112 + 8, 4))[0]
secs = [struct.unpack('<IIII', at(opt + optsz + 40 * i + 8, 16)) for i in range(nsec)]
def off(rva):
    for vsize, va, rsize, raw in secs:
        if va <= rva < va + max(vsize, rsize):
            return raw + rva - va
    raise SystemExit('bad rva %x' % rva)
d = off(imp)
while True:
    oft, _, _, name, ft = struct.unpack('<IIIII', at(d, 20))
    if not name: break
    t, i = off(oft or ft), 0
    while True:
        v = struct.unpack('<Q', at(t + 8 * i, 8))[0]
        if not v: break
        if not v >> 63 and at(off(v) + 2, 17) == b'CoCreateInstance\0':
            print('%x' % (base + ft + 8 * i)); raise SystemExit
        i += 1
    d += 20
raise SystemExit('CoCreateInstance import not found')
PY
)
echo "CoCreateInstance slot: $SLOT (reading the whole exe, takes a few minutes)"
dis() { "$OBJDUMP" -d -M intel --no-show-raw-insn "$@" "$EXE"; }
{
  echo "===== range 0x1427fd000:0x1427feac0"
  dis --start-address=0x1427fd000 --stop-address=0x1427feac0
  echo "===== xrefs (CoCreateInstance slot $SLOT)"
  dis | awk -v slot="$SLOT" '
    function show(k,   i) {
      if (++n[k] > 60) return
      print "--- " k " " n[k]
      for (i = NR - 30; i <= NR; i++) if (i > 0) print ring[i % 31]
    }
    BEGIN { cc = "# (0x)?" slot "( |$)" }
    { ring[NR % 31] = $0 }
    $0 ~ cc { show("cocreate") }
    /(mov|or|and) +BYTE PTR \[[^]]*\+0x3cd\],/ { show("flagwrite") }
    /(call|jmp) +(0x)?1427f8(380|500|590)( |$)/ { show("shutdowncall") }
    END { for (k in n) print "total " k ": " n[k] }'
} > "$OUT"
grep '^total' "$OUT" || echo "no xrefs found"
echo "DONE: $OUT ($(wc -l < "$OUT") lines). Send this file."
