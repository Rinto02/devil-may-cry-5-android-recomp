# DXVK triangle test

Separate from the game: does DXVK's D3D11 draw on an Android phone?

- `shim/sdl3_shim.c`: the SDL3 functions DXVK needs, on top of an `ANativeWindow`.
- `src/triangle.cpp`: clears, draws one triangle, reads a pixel back, presents.
- `test_host.sh`: same test on a Linux PC with a headless Vulkan surface.
- APK: GitHub Actions workflow "DXVK triangle test", artifact `dxvk-test-apk`.

Pass: orange triangle on blue and `RESULT: PASS` on screen. Tap the text to copy it.
