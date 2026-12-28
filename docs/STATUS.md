# Project status (2026-12-28)

The one place for current status. Other documents link here.

**The game does not boot yet.** No draw call, no game picture.

Latest APK run (2026-12-28 evening): real DXVK device and swapchain,
Presents reached, then loading stops (`reads=232`, `draw=0`). The old
"Wwise" crash was DirectInput and is fixed on the build machine.
Guest `xchg`/`lock` instructions were not atomic; fixed by
postprocess (needs a phone rebuild), a likely cause of the stall.

## Proven on the phone (REDMI Turbo 4 Pro, Adreno 825)

| Item | Evidence |
|---|---|
| Lift and ARM64 compile of the whole exe | 179/179 chunks, Gate B PASS |
| Game init in Termux: constructors, window, pak and patches, config | device logs |
| Steam local/offline gate | `steam_init ret=1 local_offline=1` |
| D3D11 device, swapchain, shader creation, clear, Present (fake COM, no picture) | `presents=20 shader=70 clear=50 draw=0` |
| Android shell window (Vulkan clear/present) | screenshots |
| DXVK D3D11 triangle on the stock driver (separate test app) | `RESULT: PASS` |

## Proven on the build machine only (not yet on the phone)

| Item | Test |
|---|---|
| COM bridge to real DXVK: draw, depth clear, Map, Present | `dxvk-test/test_bridge_host.sh` |
| APK loading a Termux-built library | same script (probe), `tests/test_app_lib_mock.sh` |
| Loading-stall fixes (events, waitables, fences) | host tests |
| Wwise pre-sink fixes and audio endpoint gaps | host tests |
| Memory check fix (fresh heap pages read as unmapped) | `tests/guest_vma_host_test.cpp` |
| Wait timeout read from the right register (WaitForMultiple, MsgWait), a possible cause of the stall | `tests/shim_batch3_host_test.cpp` |
| APK: LOG button stays visible, live status line, log export | mock test and CI only |

## Open problems

1. **Loading stall**: after 20 Presents the game stops reading files and
   waits; `draw=0`. Fixes are in, device rerun needed.
2. **Audio**: Wwise sink is never created. The Term guard is a bypass,
   not a fix. No audible sound.
3. **Picture**: Termux has no window, so DXVK can only present inside
   the APK. The game has not been run inside the APK.

## Next steps, in order

1. **Game rerun in Termux** with the newest code:

       git pull
       rm -rf ~/dmc5-lift-local/rt-obj
       ENTRY_CALL=1 bash tools/link_entry.sh 2>&1 | tee /sdcard/Download/dmc5-run.log

   Success looks like: `presents` above 20, `reads` above 232, or
   `draw` above 0. Send `dmc5-run.log`.
2. **APK probe** (no game files), `docs/APP-LIB.md` step 1. Success:
   colors on screen and `apptest RESULT: PASS`.
3. After both: **game inside the APK** with DXVK, `docs/APP-LIB.md`
   step 2. First target is the first `draw` and a first picture.
4. Then title screen, audio, controls, saves, gameplay, FPS and heat.

No date is promised.

## Build

One workflow (`.github/workflows/build.yml`), one APK:
`dmc5-recomp-apk`. It contains the shell and DXVK, no game code.
