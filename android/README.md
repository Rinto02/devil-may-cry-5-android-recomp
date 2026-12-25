# Android shell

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
