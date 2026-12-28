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
nm -D --defined-only "$TMP/app/libdmc5game.so" | grep ' dmc5_app_run$' >/dev/null
python3 -c 'import ctypes,sys; ctypes.CDLL(sys.argv[1], mode=2).dmc5_app_run' "$TMP/app/libdmc5game.so"
echo "app lib mock: OK"
