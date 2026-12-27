# Android shell

## Status update (2026-12-27)

Device-proven so far (owner phone, REDMI Turbo 4 Pro / Adreno 825):

- ✅ Whole-image lift **179/179 chunks, 178,664 functions, TODO 956,
  unresolved 0**; ARM64 compile **179/179**; **Gate B PASS** (lifter
  qualified — not a boot claim). Pre-closure lift of all .pdata starts:
  defined **364,214**, missing **0**.
- ✅ Entry/init: global constructors (`_initterm called=2183
  unresolved=0`), window, pak + patches through `patch_008` read,
  `dmc5config.ini` DX11 config, D3D11 device/swapchain/backbuffer RTV
  (`rtv_bb=1`). GetDisplayModeList 28-byte-stride heap corruption
  root-fixed. Message pump flows (`get=1248 dispatch=1248 paint=1`).
- ✅ Steam gate passed (2026-12-27): honest local/offline shim from the
  player's own copy (real `steam_api64.dll` exports read only, never
  executed/bundled), app id 601150, `steam_init ret=1 local_offline=1`,
  no online features, no network error.
- ✅ Android shell D1/D3 (Vulkan clear/present, shell only — **not** a
  game frame); DXVK triangle test PASS on device (standalone, not game
  rendering).

Host/CI-proven, device proof ⬜:

- ✅ Step 4 COM bridge to DXVK (opt-in `DMC5RT_DXVK=1`): guest COM
  wrappers forward to real DXVK D3D11/DXGI — factory/adapter/output/
  swapchain/device/child + context slots 3–147, WCHAR desc override,
  mock-backend host test. Game shader/Present through it ⬜.
- ✅ APK Prepare scaffolding: SAF game-folder pick, exe size/SHA-256
  pinned-build validation, cache-key/stale detection for
  `libdmc5gen.so`, save export/import bundle (CRC, backup-before-
  overwrite), AAudio output stream, touch buttons + remap, Raw Input
  device-arrival frontend. In-APK lift/compile stage and audible
  audio ⬜; folder validation is not a boot claim.

Current gate — ⏳ **Wwise audio init/Term**: Term destructors run with
the audio-device object never created (`fault_addr=0x0
rip=0x1427feb6b`, `term_field68=0`, no WASAPI/XAudio2 attempt yet;
XAudio2_9 LoadLibrary already succeeds). `shader=0 presents=0`.

Still remaining — ⬜ (device-only unless named):

- ⬜ Wwise init completion / WASAPI-XAudio2 device creation, audible
  audio output.
- ⬜ Shader creation, first Present, real game frame through DXVK,
  title screen (D5), save/load in game, gameplay (D6), stability
  (D7), FPS/heat. No boot/title/frame/FPS claim until device proof.
- ⬜ In-APK Prepare lift/compile producing `libdmc5gen.so` (Termux
  pipeline is the proven path today), final touch/HUD design.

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
gamepad and confirm `[input-v1] pad buttons=…` + `device type=2
present=1` lines, disconnect for `present=0`. Tap **Game folder**,
pick your own DMC5 folder, expect `[prepare-v1] state=need_prepare`
(valid folder, no cached lib yet) — `wrong_build` means the exe is
not the pinned build. Export then re-import saves, expect
`[save-v1] export ok` / `import ok`. Touch Y/X/B/A, expect
`[input-v1] touch button … effective=…`. None of this is a game
frame/boot claim.

## Signing

Debug builds use the standard debug key. CI builds debug + release;
the release APK is signed with a stable keystore from Actions secrets
(`DMC5_RECOMP_SIGN_KEYSTORE_B64` / `DMC5_RECOMP_SIGN_PASS`) **only if
those secrets exist**, otherwise CI logs it unsigned honestly and the
debug artifact is the installable one. Never commit a keystore.

### Where this stands (2026-12-27)

✅ D1/D3 device-proven (shell launches, Vulkan clear/present);
DXVK triangle PASS standalone on device.
✅ Host/CI: Prepare folder validation + cache-key/stale detection,
save bundle export/import, AAudio stream, touch buttons/remap, Raw
Input device-arrival frontend, DXVK host-window wiring.
⬜ Device proof of the above in the APK; in-APK lift/compile to
`libdmc5gen.so`, guest load, audible audio, game frame/title.
Current game progress is proven in Termux, not in the APK.
