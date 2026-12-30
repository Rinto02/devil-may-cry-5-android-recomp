#!/usr/bin/env bash
# Build DXVK (pinned) plus the SDL3 window shim.
#   build_dxvk.sh host <outdir>
#   ANDROID_NDK=/path build_dxvk.sh android <outdir>
set -euo pipefail
MODE=$1; OUT=$(mkdir -p "$2" && cd "$2" && pwd); HERE=$(cd "$(dirname "$0")" && pwd)
# DXVK 3.2.1 removed: UAV counter double-increment bug (upstream
# issue #6126, D3D11 InterlockedAdd -> two OpAtomicAdd); v3.1.1 is
# the last version passing the reproducer. DXVK itself stays: it is
# the D3D11->Vulkan translator, removing it removes rendering.
# Previously pinned Sarek v3.0.2-mali-compat; upstream v3.1.1 now.
DXVK_REPO=https://github.com/doitsujin/dxvk
DXVK_REV=b1a1c99ab52b687cf950d62c88bc2fa316b41663
SDL_TAG=release-3.2.0
WORK=$OUT/work; mkdir -p "$WORK/pc"

if [ ! -d "$WORK/dxvk" ]; then
  git init -q "$WORK/dxvk"
  git -C "$WORK/dxvk" fetch -q --depth 1 $DXVK_REPO "$DXVK_REV"
  git -C "$WORK/dxvk" checkout -q FETCH_HEAD
  git -C "$WORK/dxvk" submodule update -q --init --recursive --depth 1
  # APKs only package unversioned lib*.so names.
  sed -i 's/"libSDL3.so.0"/"libSDL3.so"/' "$WORK/dxvk/src/wsi/sdl3/wsi_platform_sdl3.cpp"
fi
# Android rotation: DXVK hardcodes preTransform=IDENTITY, the panel's
# currentTransform is ROTATE_90 (natural portrait, landscape app), so
# every vkQueuePresentKHR returns VK_SUBOPTIMAL_KHR and the presenter
# recreated the swapchain per Present (28,687x in run_1_i61j, log
# 18MB). SUBOPTIMAL images are still presentable and recreation with
# the same IDENTITY preTransform can never fix it; treat SUBOPTIMAL
# as success (compositor still applies the transform), recreate only
# on real errors (OUT_OF_DATE etc). Zlib DXVK, patch ours.
python3 - "$WORK/dxvk/src/dxvk/dxvk_presenter.cpp" <<'PY'
import sys
p = sys.argv[1]; s = open(p).read()
if "dmc5rt-suboptimal" not in s:
    a = """    // This is a normal occurence, but may be useful for
    // debugging purposes in case WSI goes wrong somehow.
    if (m_acquireStatus != VK_SUCCESS && m_swapchain)"""
    b = """    // dmc5rt-suboptimal: acquired image is valid, do not recreate.
    if (m_acquireStatus == VK_SUBOPTIMAL_KHR)
      m_acquireStatus = VK_SUCCESS;
    if (m_acquireStatus != VK_SUCCESS && m_swapchain)"""
    assert a in s; s = s.replace(a, b)
    a = """    if (status != VK_SUCCESS) {
      Logger::info(str::format("Presenter: Got ", status, ", recreating swapchain"));

      m_dirtySwapchain = true;
    }"""
    b = """    if (status != VK_SUCCESS && status != VK_SUBOPTIMAL_KHR) {
      Logger::info(str::format("Presenter: Got ", status, ", recreating swapchain"));

      m_dirtySwapchain = true;
    }"""
    assert a in s; s = s.replace(a, b)
    a = "    if (status == VK_SUCCESS) {\n      PresenterSync& nextSync"
    b = "    if (status == VK_SUCCESS || status == VK_SUBOPTIMAL_KHR) {\n      PresenterSync& nextSync"
    assert a in s; s = s.replace(a, b)
    # Frame-target log flood (run_0_44ef: 15,371 lines): stale
    # timing reference makes every present log; throttle 1/10000.
    a = '      Logger::err(str::format("Presenter: Target frame time is, ", waitDurationMs, " into the future, skipping wait."));'
    b = '      { static uint32_t dmc5rt_ft_logs = 0; if ((dmc5rt_ft_logs++ % 10000) == 0) Logger::err(str::format("Presenter: Target frame time is, ", waitDurationMs, " into the future, skipping wait.")); }'
    if a in s:
        s = s.replace(a, b)
    else:
        print("dxvk frame-time throttle patch skipped: source has no matching log line")
    open(p, "w").write(s)
print("dxvk presenter suboptimal patch ok")
PY
# Resume black screen (2026-12-30 run_8_ih4a): recents return,
# bg_resume_resize hr=0, presents/draw continue, bb_pixel full,
# buttons work, screen black. Presenter recreated the swapchain
# but only destroyed the VkSurface after caps returned
# SURFACE_LOST; the new Android surface/window pair must be
# forced explicitly. Export an invalidate setter the runtime
# calls on resume: next acquire destroys swapchain AND surface,
# createSurface() then runs through the SDL shim on the NEW
# ANativeWindow, and the swapchain/backbuffer rebind on it.
python3 - "$WORK/dxvk/src/dxvk/dxvk_presenter.cpp" <<'PY'
import sys
p = sys.argv[1]; s = open(p).read()
if "dmc5rt_dxvk_invalidate_surface" not in s:
    a = "#include <algorithm>\n"
    b = "#include <algorithm>\n#include <atomic>\n"
    assert a in s; s = s.replace(a, b, 1)
    a = "namespace dxvk {\n"
    b = """namespace dxvk {

  static std::atomic<bool> g_dmc5rt_invalidate_surface{false};
"""
    assert a in s; s = s.replace(a, b, 1)
    a = """  void Presenter::updateSwapChain() {
    if (m_dirtySurface || m_dirtySwapchain) {"""
    b = """  void Presenter::updateSwapChain() {
    if (g_dmc5rt_invalidate_surface.exchange(false)) {
      Logger::info("dmc5rt: invalidate surface (resume, new window)");
      m_dirtySurface = true;
    }
    if (m_dirtySurface || m_dirtySwapchain) {"""
    assert a in s; s = s.replace(a, b, 1)
    s += """
extern "C" __attribute__((visibility("default")))
void dmc5rt_dxvk_invalidate_surface() {
  dxvk::g_dmc5rt_invalidate_surface.store(true);
}
"""
    open(p, "w").write(s)
print("dxvk presenter invalidate-surface patch ok")
PY
# Stock Adreno black screen: even a plain texture copy fails to
# compile (-13), so the cause is not shader logic. DXVK adds float
# control modes to every shader; DMC5RT_SPIRV_PLAIN=1 leaves them out.
python3 - "$WORK/dxvk/src/dxvk/dxvk_device.cpp" <<'PY'
import sys
p = sys.argv[1]; s = open(p).read()
if "DMC5RT_SPIRV_PLAIN" not in s:
    a = """    if (canUseDescriptorHeap())
      m_shaderOptions.spirv.set(DxvkShaderSpirvFlag::SupportsDescriptorHeap);"""
    b = """    if (env::getEnvVar("DMC5RT_SPIRV_PLAIN") == "1") {
      m_shaderOptions.spirv.clr(
        DxvkShaderSpirvFlag::SupportsSzInfNanPreserve16,
        DxvkShaderSpirvFlag::SupportsSzInfNanPreserve32,
        DxvkShaderSpirvFlag::SupportsSzInfNanPreserve64,
        DxvkShaderSpirvFlag::SupportsRte16,
        DxvkShaderSpirvFlag::SupportsRte32,
        DxvkShaderSpirvFlag::SupportsRte64,
        DxvkShaderSpirvFlag::SupportsRtz16,
        DxvkShaderSpirvFlag::SupportsRtz32,
        DxvkShaderSpirvFlag::SupportsRtz64,
        DxvkShaderSpirvFlag::SupportsDenormFlush16,
        DxvkShaderSpirvFlag::SupportsDenormFlush32,
        DxvkShaderSpirvFlag::SupportsDenormFlush64,
        DxvkShaderSpirvFlag::SupportsDenormPreserve16,
        DxvkShaderSpirvFlag::SupportsDenormPreserve32,
        DxvkShaderSpirvFlag::SupportsDenormPreserve64,
        DxvkShaderSpirvFlag::SupportsFloatControls2);
      Logger::info("dmc5rt: plain SPIR-V (no float control modes)");
    }

""" + a
    assert a in s; s = s.replace(a, b, 1)
    open(p, "w").write(s)
print("dxvk plain spirv patch ok")
PY
# Custom GPU driver (Turnip): DXVK loader only dlopens system
# libvulkan.so, which on stock Adreno 825 fails 17 pipeline
# compiles (-13) and black-screens DMC5. Export a setter so the
# shell (libadrenotools) can hand DXVK the custom driver's
# vkGetInstanceProcAddr before device creation. Zlib DXVK, patch ours.
python3 - "$WORK/dxvk/src/vulkan/vulkan_loader.cpp" <<'PYEOF'
import sys
p = sys.argv[1]; s = open(p).read()
if "dmc5rt_dxvk_set_instance_proc_addr" not in s:
    a = "namespace dxvk::vk {"
    b = """namespace dxvk::vk {

  static PFN_vkGetInstanceProcAddr g_dmc5rt_gipa_override = nullptr;
"""
    assert a in s; s = s.replace(a, b, 1)
    a = """  static std::pair<HMODULE, PFN_vkGetInstanceProcAddr> loadVulkanLibrary() {"""
    b = """  static std::pair<HMODULE, PFN_vkGetInstanceProcAddr> loadVulkanLibrary() {
    if (g_dmc5rt_gipa_override) {
      Logger::info("Vulkan: using dmc5rt custom-driver vkGetInstanceProcAddr");
      return std::make_pair(nullptr, g_dmc5rt_gipa_override);
    }"""
    assert a in s; s = s.replace(a, b, 1)
    s += """
extern "C" __attribute__((visibility("default")))
void dmc5rt_dxvk_set_instance_proc_addr(void* entry) {
  dxvk::vk::g_dmc5rt_gipa_override =
    reinterpret_cast<PFN_vkGetInstanceProcAddr>(entry);
}
"""
    open(p, "w").write(s)
print("dxvk custom-driver gipa patch ok")
PYEOF
# Version scripts hide everything not listed: export the setter.
for sym in "$WORK/dxvk/src/d3d11/d3d11.sym" "$WORK/dxvk/src/dxgi/dxgi.sym"; do
  grep -q dmc5rt_dxvk_set_instance_proc_addr "$sym" || \
    sed -i 's/^    D3D11CreateDevice;/    D3D11CreateDevice;\n    dmc5rt_dxvk_set_instance_proc_addr;/' "$sym"
  grep -q dmc5rt_dxvk_set_instance_proc_addr "$sym" || \
    sed -i 's/^    CreateDXGIFactory;/    CreateDXGIFactory;\n    dmc5rt_dxvk_set_instance_proc_addr;/' "$sym"
  grep -q dmc5rt_dxvk_set_instance_proc_addr "$sym" || { echo "FAIL cannot export setter in $sym"; cat "$sym"; exit 1; }
  grep -q dmc5rt_dxvk_invalidate_surface "$sym" || \
    sed -i 's/^    dmc5rt_dxvk_set_instance_proc_addr;/    dmc5rt_dxvk_set_instance_proc_addr;\n    dmc5rt_dxvk_invalidate_surface;/' "$sym"
  grep -q dmc5rt_dxvk_invalidate_surface "$sym" || { echo "FAIL cannot export invalidate in $sym"; cat "$sym"; exit 1; }
done
# SDL3 headers only: the library itself is replaced by shim/sdl3_shim.c.
[ -d "$WORK/SDL" ] || git clone -q --depth 1 -b "$SDL_TAG" https://github.com/libsdl-org/SDL "$WORK/SDL"
cat > "$WORK/pc/sdl3.pc" <<PC
Name: sdl3
Description: SDL3 headers for DXVK
Version: 3.2.0
Cflags: -I$WORK/SDL/include
PC

MESON_ARGS=(-Denable_d3d8=false -Denable_d3d9=false -Denable_d3d10=false
  -Dnative_sdl3=enabled -Dnative_sdl2=disabled -Dnative_glfw=disabled
  --buildtype=release)
if [ "$MODE" = android ]; then
  TC=$ANDROID_NDK/toolchains/llvm/prebuilt/linux-x86_64/bin
  CC=$TC/aarch64-linux-android29-clang; CXX=$TC/aarch64-linux-android29-clang++
  cat > "$WORK/cross.txt" <<CR
[binaries]
c = '$CC'
cpp = '$CXX'
ar = '$TC/llvm-ar'
strip = '$TC/llvm-strip'
pkg-config = 'pkg-config'
[host_machine]
system = 'android'
cpu_family = 'aarch64'
cpu = 'aarch64'
endian = 'little'
CR
  MESON_ARGS+=(--cross-file "$WORK/cross.txt")
  export PKG_CONFIG_LIBDIR=$WORK/pc
  SHIM_LIBS="-lvulkan -landroid"
else
  CC=${CC:-cc}; export PKG_CONFIG_PATH=$WORK/pc
  SHIM_LIBS="-lvulkan"
fi
[ -f "$WORK/build/build.ninja" ] || meson setup "${MESON_ARGS[@]}" "$WORK/build" "$WORK/dxvk"
ninja -C "$WORK/build"
"$CC" -shared -fPIC -O2 -fvisibility=hidden -I"$WORK/SDL/include" \
  -Wl,-soname,libSDL3.so "$HERE/shim/sdl3_shim.c" -o "$OUT/libSDL3.so" $SHIM_LIBS
cp -L "$WORK/build/src/d3d11/libdxvk_d3d11.so" "$OUT/libdxvk_d3d11.so"
cp -L "$WORK/build/src/dxgi/libdxvk_dxgi.so" "$OUT/libdxvk_dxgi.so"
for lib in libdxvk_d3d11.so libdxvk_dxgi.so; do
  nm -D "$OUT/$lib" 2>/dev/null | grep -q dmc5rt_dxvk_set_instance_proc_addr \
    || { echo "FAIL $lib missing dmc5rt_dxvk_set_instance_proc_addr"; exit 1; }
  nm -D "$OUT/$lib" 2>/dev/null | grep -q dmc5rt_dxvk_invalidate_surface \
    || { echo "FAIL $lib missing dmc5rt_dxvk_invalidate_surface"; exit 1; }
done
echo "built: $(ls "$OUT"/*.so | xargs -n1 basename | tr '\n' ' ')"
