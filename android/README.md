# Android shell

## Status update (2026-12-26)

Device-proven so far (owner phone, REDMI Turbo 4 Pro / Adreno 825):

- ✅ Whole-image lift **179/179 chunks, 178,664 functions, TODO 956,
  unresolved 0**; ARM64 compile **179/179**; **Gate B PASS** (lifter
  qualified — not a boot claim). Auto-closure lift runs locally in
  Termux for indirect/mid-function targets (defined up to **181,678**).
- ✅ Entry/init: global constructors run (`_initterm called=2183
  unresolved=0`), guest window created (1922x1114), game folder tracked,
  `re_chunk_000.pak` (33,451,416,458 bytes) + patch files through
  `patch_008` read (`patch_009` absent, expected), `dmc5config.ini`
  read with `TargetPlatform=DirectX11`.
- ✅ D3D11 setup: `D3D11CreateDevice` OK (feature level `0xb000`),
  `IDXGIDevice1` QI + `SetMaximumFrameLatency=1`, GetParent/adapter/
  output/display-mode path, **swapchain created**, backbuffer
  `GetBuffer` (1920x1080, format 28) and backbuffer RTV (`rtv_bb=1`).
  Counters at the gate: `rtv=30 dsv=128 buffer=114 texture=12
  view=797 state=30 create_fail=0`. Dispatch has passed **13.19M**.
- ✅ Android shell D1/D3: APK launches, Vulkan clear/present loop
  presents on device (shell only, **not** a game frame).

Current gate — ⏳ **Wwise audio init/Term**:

- Audio shutdown (AK Term destructors) runs while the audio-device
  object was never created: fault `rip=0x1427feb6b rcx=0`, field
  `[this+0x68]` null. Init flag sets (`wwise_watch flag=1`) but
  `term_field68=0`; **no WASAPI/XAudio2 attempt is ever made**
  (`endpoint=0 activate_ok=0 init=0 xaudio2=0`). WMI, sync,
  scheduler/config and affinity/priority are proven side paths.
  Init and Term tasks run concurrently; main thread parks in
  `GetMessageW`/`Sleep`, `shutdown_total=0`. Message-pump batch
  `c42ea82` + host-fault-capture batch `a51bc69` are in; next rerun
  captured `host_fault sig11` in thread-exit teardown
  (`pump post=2 get=1 dispatch=1`) — teardown fix (harness waits
  for guest threads + `_exit`, dead-owner queue/timer/window purge,
  forensics dead-CPU guard) and printf log throttling are in this
  batch, device verdict pending.

Still remaining — ⬜:

- ⬜ Wwise init completion / WASAPI-XAudio2 device creation, audible
  audio output (AAudio).
- ⬜ Shader creation (`shader=0`), input layout / OM render targets /
  viewport / draw / clear / flush (all 0), **first Present**
  (`presents=0`), real D3D11→Vulkan rendering (dxvk-native is the
  candidate, not integrated), first game frame.
- ⬜ Title screen (D5), save/load, gameplay (D6), stability (D7).
- ⬜ APK integration: on-phone Prepare from the player's own folder
  caching `libdmc5gen.so` (planned, not implemented), touch/HUD,
  FPS/heat tuning. No boot/title/frame/FPS claim until device proof.

Sections below are the dated record at the time of writing; where a
status claim below conflicts with the block above, the block above
is current. Nothing below was deleted.

Single-game APK: own label "Devil May Cry 5", own icon/launcher,
touch controls + gamepad, private saves, diagnostic log export.

## Status (Phase C/E prep, honest stub)

What exists now is a **diagnostic shell only**: a Java `MainActivity`
(lifecycle/surface/touch/gamepad/keyboard events, status overlay) plus a
native Vulkan clear/present loop (`app/src/main/cpp/native_main.cpp`) that
creates instance/surface/swapchain on the `ANativeWindow` and presents an
animated clear color, logging present accounting every 60 presents:

```
[vk-clear-v1] device=<name> api=<x.y.z> driver=0x… vendor=0x… queueFamily=<n>
[vk-clear-v1] swapchain extent=<W>x<H> format=<n> presentMode=<n> images=<n> recreations=<n>
[vk-clear-v1] presents=<n> dropped=<n> skipped=<n> recreations=<n> extent=<W>x<H> color=0xAARRGGBB
```

If Vulkan is unavailable the shell still launches, shows the reason on
screen, and logs `[vk-clear-v1] FALLBACK no Vulkan clear loop: <reason>`.
Clear-color/present accounting logic lives in
`runtime/include/dmc5rt/vulkan_clear.h` + `runtime/src/vulkan_clear.cpp`
(host-tested by `tests/vulkan_clear_host_test.cpp`). This is **not** a
D3D11 implementation, **not** a game frame, and proves nothing about DMC5
boot. The icon is a placeholder vector; final own artwork is pending.
Touch/key forwarding targets hwnd 0 and logs `forwarded_to_runtime=0`
until a virtual window exists; gamepad state already reaches the real
runtime `input_set_pad_state` path.

## Build

Gradle project (`settings.gradle`, `app/build.gradle`): AGP 8.5.2,
Gradle 8.7, compileSdk/targetSdk 34, minSdk 26, NDK 26.3.11579264,
`arm64-v8a` only, applicationId `dev.rinto02.dmc5recomp`. Native build is
CMake (`app/src/main/cpp/CMakeLists.txt`), which also builds `runtime/`.

Requirements: JDK 17, Android SDK (platform 34, build-tools, CMake 3.22.1)
and NDK 26.3.11579264, with `ANDROID_HOME`/`local.properties` pointing at
the SDK. The Gradle wrapper jar is not committed yet; generate it once
with a system Gradle (`gradle wrapper --gradle-version 8.7` in this
directory) or let CI provide Gradle, then:

```
./gradlew :app:assembleDebug
# APK: app/build/outputs/apk/debug/app-debug.apk
```

DXVK shell APK: the `dxvk-test` workflow (branches `dxvk-test`,
`dxvk-step-integration`) builds DXVK once and bundles
`libdxvk_d3d11.so`/`libdxvk_dxgi.so`/`libSDL3.so` into this shell's
jniLibs (legacy/extracted packaging so dlopen-by-path works),
artifact `dmc5-recomp-dxvk-shell-apk`, APK contents verified in CI.
On surface creation `dxvk_shell_setup()` sets the host window +
`DMC5RT_DXVK=1`/`DMC5RT_DXVK_DIR=nativeLibraryDir`/
`DXVK_WSI_DRIVER=SDL3`/`DXVK_LOG_PATH=filesDir`, probes the backend,
and the clear loop does not take the surface. Status/log proof:
`[dxvk-shell-v1] mode=-1 enabled=1 libs=1 window=1 backend=1
clear_loop=0 reason=ready` + on-screen "DXVK bridge ready ... game
code not integrated yet, no frame". Absent/broken libs or no
window: `enabled=0 reason=libs_absent_forced|backend_load_failed|
no_host_window` + on-screen DXVK FAIL (honest fail, no fake frame).
Force/off: `adb shell am start -n dev.rinto02.dmc5recomp/.MainActivity
--ei dmc5rt_dxvk 1` (1=force, 0=off/clear diagnostic, -1=auto).
The `build.yml` shell APK has no DXVK libs: auto mode logs
`reason=libs_absent_shell_only clear_loop=1` and runs the clear
diagnostic below. Game code is not integrated into either APK yet.

Device test: install the debug APK, launch, confirm the animated clear
color + status overlay, and capture logcat filtered on
`dmc5recomp-shell` (proof lines above) plus a screenshot. Rotate /
background / foreground to exercise swapchain recreation; connect a
gamepad and confirm `[input-v1] pad buttons=…` lines.

## Signing

Debug builds use the standard debug key. CI signs release APKs with a
stable keystore from Actions secrets
(`DMC5_RECOMP_SIGN_KEYSTORE_B64` / `DMC5_RECOMP_SIGN_PASS`) so updates
install in place. Never commit a keystore.

### Where this stands (2026-12-26)

✅ D1/D3 device-proven (shell launches, Vulkan clear/present).
⬜ Game integration into the APK (generated-code Prepare/load,
touch/HUD wiring to the guest, audible audio) is not done; current
game progress is proven in Termux, not in the APK. See status block
above.
