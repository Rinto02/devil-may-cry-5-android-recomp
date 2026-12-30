# Android shell

## Status

Current status and next steps: [STATUS.md](../docs/STATUS.md).

Sections below describe the shell; dated status notes are history.

## Current shell (2026-12-30)

The shell runs the game: it loads the Termux-built library
(`docs/APP-LIB.md`), offers a Driver System/Custom-zip picker (custom
Turnip required on Adreno 825 — stock driver renders black), immersive
fullscreen with notch/nav/status bars hidden, touch overlay + physical
gamepad input, LOG export and crash reporting. Boot/picture/save/input
are device-proven; main menu/gameplay/FPS are not (`docs/STATUS.md`).

## History: Phase C/E prep shell (dated record)

What existed then was a **diagnostic shell only**: a Java `MainActivity`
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
Touch/key forwarding targets hwnd 0 (thread queue) until the guest
window is integrated in the APK; gamepad state reaches the real
runtime `input_set_pad_state` path, labeled touch buttons reach
`input_set_touch_pad_state`, and keyboard/mouse/gamepad arrival/
removal reaches `raw_input_set_device_present` (transition-only).
Action bar: **Game folder** (SAF pick of the player's own folder →
exe size/SHA-256 pinned-build validation → `[prepare-v1] state=…`
verdict; `need_prepare` is honest — in-APK lift/compile is ⬜),
**Export/Import saves** (CRC bundle via SAF, backup-before-overwrite
on import). Private dir is set at startup (`saves/` + `prepare/`
under app files, AAudio opened, `[prepare-v1] private_dir set …`).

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

CI builds one APK (workflow "Build DMC5 Recomp", artifact
`dmc5-recomp-apk`): this shell with `libdxvk_d3d11.so`,
`libdxvk_dxgi.so` and `libSDL3.so` in jniLibs (legacy/extracted
packaging so dlopen-by-path works).
On surface creation `dxvk_shell_setup()` sets the host window +
`DMC5RT_DXVK=1`/`DMC5RT_DXVK_DIR=nativeLibraryDir`/
`DXVK_WSI_DRIVER=SDL3`/`DXVK_LOG_PATH=filesDir`, probes the backend,
and the clear loop does not take the surface. Status/log proof:
`[dxvk-shell-v1] mode=-1 enabled=1 libs=1 window=1 backend=1
clear_loop=0 reason=ready` + on-screen "DXVK bridge ready ...
Load libs + START, no frame yet". After START the status line shows
the live milestone parsed from the run log (presents/shader/draw)
and the LOG button stays top-right; see `docs/APP-LIB.md`. Absent/broken libs or no
window: `enabled=0 reason=libs_absent_forced|backend_load_failed|
no_host_window` + on-screen DXVK FAIL (honest fail, no fake frame).
Force/off: `adb shell am start -n dev.rinto02.dmc5recomp/.MainActivity
--ei dmc5rt_dxvk 1` (1=force, 0=off/clear diagnostic, -1=auto).
A local build without DXVK libs: auto mode logs
`reason=libs_absent_shell_only clear_loop=1` and runs the clear
diagnostic below. Game code is loaded from Termux-built libraries,
see `docs/APP-LIB.md`.

Device test: install the APK, launch, confirm the animated clear
color + status overlay, and capture logcat filtered on
`dmc5recomp-shell` (proof lines above) plus a screenshot. Rotate /
background / foreground to exercise swapchain recreation; connect a
gamepad and confirm `[input-v1] pad buttons=…` + `device type=2
present=1` lines, disconnect for `present=0`. Tap **Game folder**,
pick your own DMC5 folder, expect `[prepare-v1] state=need_prepare`
(valid folder, no cached lib yet) — `wrong_build` means the exe is
not the pinned build. Export then re-import saves, expect
`[save-v1] export ok` / `import ok`. Touch Y/X/B/A, expect
`[input-v1] touch button … effective=…`. None of this is a game
frame/boot claim.

## Signing

CI builds the release APK signed with a stable keystore from Actions
secrets (`DMC5_RECOMP_SIGN_KEYSTORE_B64` / `DMC5_RECOMP_SIGN_PASS`);
without them a push fails and a pull request only compile-checks.
Local debug builds use the standard debug key. Never commit a keystore.
