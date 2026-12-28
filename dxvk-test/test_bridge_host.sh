#!/usr/bin/env bash
# Run the COM bridge against real DXVK on the build machine (headless).
set -euo pipefail
HERE=$(cd "$(dirname "$0")" && pwd); ROOT=$HERE/..; OUT=${1:-/tmp/dxvk-host}
[ -f "$OUT/libdxvk_d3d11.so" ] || "$HERE/build_dxvk.sh" host "$OUT"
D=$OUT/work/dxvk/include/native
cmake -S "$ROOT/runtime" -B "$OUT/rt" -DCMAKE_BUILD_TYPE=Release >/dev/null
cmake --build "$OUT/rt" -j"$(nproc)" >/dev/null
g++ -std=c++17 -I"$ROOT/runtime/include" -I"$D/windows" -I"$D/directx" -I"$HERE/src" \
  "$HERE/src/bridge_e2e.cpp" -L"$OUT/rt" -ldmc5rt -ldl -lpthread -o "$OUT/bridge_e2e"
cp "$OUT/libSDL3.so" "$OUT/libSDL3.so.0"
LD_LIBRARY_PATH="$OUT:$OUT/work/build/src/d3d11:$OUT/work/build/src/dxgi" \
  DMC5RT_DXVK=1 DMC5RT_DXVK_DIR="$OUT" DXVK_WSI_DRIVER=SDL3 DXVK_LOG_PATH="$OUT" \
  "$OUT/bridge_e2e"

# The APK probe library, built by the same script the phone uses and
# loaded through dlopen like the shell does.
APP_OUT="$OUT/app" LIFT_OUT="$OUT/app-work" CC=gcc CXX=g++ \
  bash "$ROOT/tools/build_app_lib.sh" --test
g++ -std=c++17 -I"$ROOT/runtime/include" "$HERE/src/app_lib_loader.cpp" -ldl -o "$OUT/app_lib_loader"
LD_LIBRARY_PATH="$OUT:$OUT/work/build/src/d3d11:$OUT/work/build/src/dxgi" \
  "$OUT/app_lib_loader" "$OUT/app/libdmc5apptest.so" "$OUT" 2>&1 | tee "$OUT/app_test.log" | grep apptest
grep -q 'apptest RESULT: PASS' "$OUT/app_test.log"
