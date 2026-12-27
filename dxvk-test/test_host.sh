#!/usr/bin/env bash
# Draw the triangle on the build machine's Vulkan driver (headless surface).
set -euo pipefail
HERE=$(cd "$(dirname "$0")" && pwd); OUT=${1:-/tmp/dxvk-host}
"$HERE/build_dxvk.sh" host "$OUT"
D=$OUT/work/dxvk/include/native
g++ -std=c++17 -I"$D/windows" -I"$D/directx" "$HERE/src/triangle.cpp" "$HERE/src/host_main.cpp" \
  -L"$OUT/work/build/src/d3d11" -L"$OUT/work/build/src/dxgi" -ldxvk_d3d11 -ldxvk_dxgi -o "$OUT/triangle"
cp "$OUT/libSDL3.so" "$OUT/libSDL3.so.0"
LD_LIBRARY_PATH="$OUT:$OUT/work/build/src/d3d11:$OUT/work/build/src/dxgi" \
  DXVK_WSI_DRIVER=SDL3 DXVK_LOG_PATH="$OUT" "$OUT/triangle"
