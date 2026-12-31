#!/usr/bin/env bash
# tools/build_app_lib.sh game mode with a stand-in lifted object: the
# library links with no undefined symbols, loads, and exports the ABI.
set -euo pipefail
ROOT="$(cd "$(dirname "$0")/.." && pwd)"
TMP=$(mktemp -d); trap 'rm -rf "$TMP"' EXIT
mkdir -p "$TMP/obj"
cat > "$TMP/chunk.c" <<'EOF2'
void L_000144492134(void *cpu) { ((unsigned long long *)cpu)[4] += 8; }
EOF2
CC="${CC:-cc}" CXX="${CXX:-c++}"
"$CC" -c -fPIC "$TMP/chunk.c" -o "$TMP/obj/chunk-0000.o"
CC="$CC" CXX="$CXX" LIFT_OUT="$TMP" APP_OUT="$TMP/app" \
  bash "$ROOT/tools/build_app_lib.sh" >"$TMP/build.log" 2>&1 || { cat "$TMP/build.log"; exit 1; }
grep -q 'entry=L_000144492134 objects=1' "$TMP/build.log"
grep -q 'app_lib: stamp=git-' "$TMP/build.log"
strings "$TMP/app/libdmc5game.so" | grep 'checkpoint lib_build stamp=%s' >/dev/null
nm -D --defined-only "$TMP/app/libdmc5game.so" | grep ' dmc5_app_run$' >/dev/null
python3 -c 'import ctypes,sys; ctypes.CDLL(sys.argv[1], mode=2).dmc5_app_run' "$TMP/app/libdmc5game.so"
echo "app lib mock: OK"

# Harvest (device 2026-12-28): APK run.log unresolved target already
# defined -> build proceeds; undefined + no exe -> FAIL naming the
# target instead of silently relinking a lib that dies FATAL again.
mkdir -p "$TMP/app"
printf 'checkpoint FATAL unresolved dispatch_jmp target=0x144492134\n' \
  > "$TMP/app/run.log"
CC="$CC" CXX="$CXX" LIFT_OUT="$TMP" APP_OUT="$TMP/app" \
  bash "$ROOT/tools/build_app_lib.sh" >"$TMP/build2.log" 2>&1 || \
  { cat "$TMP/build2.log"; exit 1; }
grep -q 'harvested latest unresolved target: 0x144492134' "$TMP/build2.log"
grep -q 'already defined' "$TMP/build2.log"
printf 'checkpoint FATAL unresolved dispatch_jmp target=0x14438aabc\n' \
  > "$TMP/app/run.log"
if CC="$CC" CXX="$CXX" LIFT_OUT="$TMP" APP_OUT="$TMP/app" \
     GAME_DIR="$TMP/no-game" \
     bash "$ROOT/tools/build_app_lib.sh" >"$TMP/build3.log" 2>&1; then
  echo "FAIL: undefined unresolved target without exe built anyway"; exit 1
fi
grep -q '0x14438aabc need supplement lift but exe not found' "$TMP/build3.log"
echo "app lib harvest mock: OK"

# Latest-only + defined-verify (device 2026-12-28): run.log held 170
# historical targets, supplement reported missing=0 defined=513167,
# yet lib build FAILed "supplement did not define" 52 old targets.
# Two bugs: harvest accumulated every old target, and the defined
# check `printf | grep -q` under pipefail died SIGPIPE on the huge
# symbol list, so defined looked missing. Now: only the last FATAL
# in run.log gates, stale unresolved-targets.txt is overwritten,
# and a defined target early in a >pipe-buffer symbol list counts.
python3 - "$TMP/chunk.c" <<'PY'
import sys
lines = ['void L_000144492134(void *cpu) { (void)cpu; }',
         'void L_000140000001(void *cpu) { (void)cpu; }']
lines += ['void L_%012x(void *cpu) { (void)cpu; }' % (0x140001000 + i * 16)
          for i in range(12000)]
open(sys.argv[1], 'w').write('\n'.join(lines) + '\n')
PY
"$CC" -c -fPIC "$TMP/chunk.c" -o "$TMP/obj/chunk-0000.o"
printf '0x14438aabc\n0x1424b7400\n' > "$TMP/unresolved-targets.txt"
printf 'checkpoint FATAL unresolved dispatch_jmp target=0x14438aabc\ncheckpoint FATAL unresolved dispatch_jmp target=0x140000001\n' \
  > "$TMP/app/run.log"
CC="$CC" CXX="$CXX" LIFT_OUT="$TMP" APP_OUT="$TMP/app" \
  GAME_DIR="$TMP/no-game" \
  bash "$ROOT/tools/build_app_lib.sh" >"$TMP/build4.log" 2>&1 || \
  { cat "$TMP/build4.log"; exit 1; }
grep -q 'harvested latest unresolved target: 0x140000001' "$TMP/build4.log"
grep -q 'already defined' "$TMP/build4.log"
[ "$(cat "$TMP/unresolved-targets.txt")" = "0x140000001" ]
echo "app lib latest-only harvest mock: OK"
