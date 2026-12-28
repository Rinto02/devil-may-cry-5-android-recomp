# DXVK triangle test

Separate from the game: does DXVK's D3D11 draw on an Android phone?

- `shim/sdl3_shim.c`: the SDL3 functions DXVK needs, on top of an `ANativeWindow`.
- `src/triangle.cpp`: clears, draws one triangle, reads a pixel back, presents.
- `test_host.sh`: same test on a Linux PC with a headless Vulkan surface.
- CI ("Build DMC5 Recomp") runs the host tests and bundles the same DXVK
  libs into the game APK, artifact `dmc5-recomp-apk`. The standalone
  triangle APK (`android/` here) passed on device and is no longer built.

Pass: orange triangle on blue and `RESULT: PASS` on screen. Tap the text to copy it.

## COM bridge end-to-end (build machine)

`dxvk-test/test_bridge_host.sh` drives the step 4 COM bridge with guest-style
Win64 calls against real DXVK (headless): device + swapchain, shaders, input
layout, vertex buffer, color/depth clear, draw, Map readback, Present.

Project status: [../docs/STATUS.md](../docs/STATUS.md).
