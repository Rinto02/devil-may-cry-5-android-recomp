#!/usr/bin/env bash
# Build a library the APK can load (on the phone, in Termux).
#   bash tools/build_app_lib.sh --test   # probe, needs no game files
#   bash tools/build_app_lib.sh          # game; run link_entry.sh first
# Output (default /sdcard/Download/dmc5-app): the library plus Termux's
# libc++_shared.so. Both are picked in the app with "Load libs".
set -euo pipefail
ROOT="$(cd "$(dirname "$0")/.." && pwd)"
OUT="${LIFT_OUT:-$HOME/dmc5-lift-local}"
DEST="${APP_OUT:-/sdcard/Download/dmc5-app}"
CC="${CC:-clang}"; CXX="${CXX:-clang++}"
ENTRY_RVA="${ENTRY_RVA:-4492134}"
TEST=0; [ "${1:-}" = "--test" ] && TEST=1
WORK="$OUT/app-obj"; mkdir -p "$WORK" "$DEST"

RT="log guest win32_shim msvcp_shim win32_window shim_batch3 shim_batch4
    win32_raw_input input audio save gen_loader dx11_vulkan"
srcs=""; for n in $RT; do srcs="$srcs $ROOT/runtime/src/$n.cpp"; done
defs=""
if [ "$TEST" = 1 ]; then
  NAME=libdmc5apptest.so
  srcs="$srcs $ROOT/tools/app_test_entry.cpp"
else
  NAME=libdmc5game.so
  shopt -s nullglob
  objs=("$OUT"/obj/chunk-*.o "$OUT"/obj/supp-*.o)
  shopt -u nullglob
  [ "${#objs[@]}" -gt 0 ] || { echo "FAIL: no objects in $OUT/obj (run link_entry.sh first)"; exit 1; }
  sym=$(nm -g --defined-only "${objs[@]}" | grep -oiE "L_[0-9a-f]*$ENTRY_RVA\$" | sed -n 1p || true)
  [ -n "$sym" ] || { echo "FAIL: entry symbol for rva $ENTRY_RVA not found"; exit 1; }
  defs="-DDMC5_ENTRY_SYMBOL=\"$sym\""
  srcs="$srcs $ROOT/tools/app_entry.cpp $ROOT/tools/gen_runtime_support.c
        $ROOT/tools/gen_image_map.c $ROOT/tools/gen_import_adapter.cpp"
  echo "app_lib: entry=$sym objects=${#objs[@]}"
fi

rt_objs=()
for f in $srcs; do
  o="$WORK/$(basename "$f").o"; rt_objs+=("$o")
  case "$f" in *.c) comp=$CC; std=-std=c11;; *) comp=$CXX; std=-std=c++17;; esac
  echo "app_lib: compile $(basename "$f")"
  "$comp" -c -fPIC -O2 -g0 -w $std -I"$ROOT/runtime/include" $defs "$f" -o "$o"
done
[ "$TEST" = 1 ] && objs=()

LIBS="-lm -ldl"
# Termux/Android: log.cpp needs liblog.
[ -n "${PREFIX:-}" ] && LIBS="-llog $LIBS"
linked=0
for extra in "-latomic" ""; do
  if "$CXX" -shared -fPIC -Wl,-Bsymbolic -Wl,-z,defs ${objs[@]+"${objs[@]}"} "${rt_objs[@]}" \
       -o "$WORK/$NAME" $LIBS -lpthread $extra 2>"$WORK/link.log"; then linked=1; break; fi
done
[ "$linked" = 1 ] || { echo "FAIL: link"; tail -20 "$WORK/link.log"; exit 1; }
cp "$WORK/$NAME" "$DEST/$NAME"
if [ -n "${PREFIX:-}" ] && [ -f "$PREFIX/lib/libc++_shared.so" ]; then
  cp "$PREFIX/lib/libc++_shared.so" "$DEST/"
fi
command -v readelf >/dev/null && readelf -d "$DEST/$NAME" | grep NEEDED || true
echo "app_lib: OK $DEST/$NAME"
