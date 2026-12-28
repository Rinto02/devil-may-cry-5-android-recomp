#!/usr/bin/env bash
# Dump the Wwise init/teardown code of YOUR OWN exe for analysis.
# Output is game-derived: share it privately, never commit it.
# Usage: bash tools/wwise_disasm.sh [path/to/DevilMayCry5.exe]
set -euo pipefail
EXE="${1:-${EXE:-${GAME_DIR:-/sdcard/Download/Maglev/DevilMayCry5}/DevilMayCry5.exe}}"
OUT="${OUT:-/sdcard/Download/wwise-disasm.txt}"
OBJDUMP="${OBJDUMP:-objdump}"
[ -f "$EXE" ] || { echo "exe not found: $EXE (pass the path as argument)"; exit 1; }
command -v "$OBJDUMP" >/dev/null || { echo "install first: pkg install binutils"; exit 1; }
dis() { "$OBJDUMP" -d -M intel --no-show-raw-insn "$@" "$EXE"; }
{
  # code around init (0x1427f8380), Term (0x1427f8500) and device teardown
  for r in 0x1427f7000:0x1427f8700 0x1427feac0:0x142800000; do
    echo "===== range $r"
    dis --start-address="${r%:*}" --stop-address="${r#*:}"
  done
  # whole exe: who writes the init flag, who touches the sink object,
  # who calls init/Term. 12 lines of context before each hit.
  echo "===== xrefs"
  dis | awk '
    { ring[NR % 13] = $0 }
    /\+0x3cd\]|# (0x)?147d7c8c0|# (0x)?147e678[6-9a-d][0-9a-f]|(call|jmp) +(0x)?1427f8(380|500)( |$)/ {
      if (++hits <= 200) {
        print "--- hit " hits
        for (i = NR - 12; i <= NR; i++) if (i > last && i > 0) print ring[i % 13]
        last = NR
      }
    }
    END { print "total hits: " hits + 0 }'
} > "$OUT"
echo "DONE: $OUT ($(wc -l < "$OUT") lines). Send this file."
