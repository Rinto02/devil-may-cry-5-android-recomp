# Phase B — exact Termux request (owner-local exe, metadata/assembly only)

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

Do NOT send the exe. Send only the four `.txt` outputs + the census
JSON + the sha256 line. Image base `0x140000000`; ranges below are
VA = base + RVA. End RVA is the next attributed .pdata function start
from the locally generated IAT map (untracked) — an upper bound, not a proven
function end; that is exactly what the disassembly will settle.

| # | Purpose | Start VA (RVA) | End VA (RVA) | Why this one |
|---|---|---|---|---|
| 1 | small leaf/call wrapper | `0x1400029bc` (`0x29bc`) | `0x1400029f8` (`0x29f8`) | 60 B bound, single import `LocalAlloc` |
| 2 | flags/branch + call | `0x140001030` (`0x1030`) | `0x140001110` (`0x1110`) | 224 B bound, single import `GetProcAddress` |
| 3 | memory + multi-call | `0x14027fd840` (`0x27fd840`) | `0x14027fd900` (`0x27fd900`) | 192 B bound, critical-section + `UnregisterDeviceNotification` |
| 4 | multi-import call path | `0x1402802900` (`0x2802900`) | `0x1402802a3f` (`0x2802a3f`) | 319 B bound, Raw Input registration caller |

## Commands (Termux, in the folder containing the exe)

```sh
EXE=./DevilMayCry5.exe
sha256sum "$EXE"
# expected: 1ba17bb03b4666be03e42fe04f214bea23898765a2d37934da73b045320ac6d5
# if it differs, STOP and send only the sha256 line.

objdump -d -M intel --start-address=0x1400029bc --stop-address=0x1400029f8 "$EXE" > fn1-29bc.txt
objdump -d -M intel --start-address=0x140001030 --stop-address=0x140001110 "$EXE" > fn2-1030.txt
objdump -d -M intel --start-address=0x14027fd840 --stop-address=0x14027fd900 "$EXE" > fn3-27fd840.txt
objdump -d -M intel --start-address=0x1402802900 --stop-address=0x1402802a3f "$EXE" > fn4-2802900.txt

# census re-run (repo checkout on the phone; metadata JSON only)
python3 tools/census.py --iat-refs "$EXE" > census-rerun.json
```

## Send back exactly

1. The `sha256sum` line.
2. `fn1-29bc.txt`, `fn2-1030.txt`, `fn3-27fd840.txt`, `fn4-2802900.txt`
   (full objdump output, unedited).
3. `census-rerun.json`.

With those, the next step is: pick the smallest clean function, lift
it, compile, and differential-test return/memory/flags — then the
M2 GO/HOLD re-decision. Until then Gate B stays HOLD (⬜ in PLAN.md).

### Where this stands (2026-12-26)

✅ Completed: ranges supplied, differential 46/46, **Gate B PASS**,
whole-image lift/compile done. Do not re-request these ranges.
Current gate is Wwise audio init. See status block above.
