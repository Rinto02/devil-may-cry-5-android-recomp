# DXVK triangle test

Separate from the game: does DXVK's D3D11 draw on an Android phone?

- `shim/sdl3_shim.c`: the SDL3 functions DXVK needs, on top of an `ANativeWindow`.
- `src/triangle.cpp`: clears, draws one triangle, reads a pixel back, presents.
- `test_host.sh`: same test on a Linux PC with a headless Vulkan surface.
- APK: GitHub Actions workflow "DXVK triangle test", artifact `dxvk-test-apk`.
- Same workflow also bundles the same DXVK libs into the game shell
  (`android/`), artifact `dmc5-recomp-dxvk-shell-apk` (contents
  verified in CI). Shell sets host window + `DMC5RT_DXVK=1` via
  `dxvk_shell_setup()`; game code not integrated yet, so it proves
  bundling + bridge-ready/fail status only. See `android/README.md`.

Pass: orange triangle on blue and `RESULT: PASS` on screen. Tap the text to copy it.

## COM bridge end-to-end (build machine)

`dxvk-test/test_bridge_host.sh` drives the step 4 COM bridge with guest-style
Win64 calls against real DXVK (headless): device + swapchain, shaders, input
layout, vertex buffer, color/depth clear, draw, Map readback, Present.
