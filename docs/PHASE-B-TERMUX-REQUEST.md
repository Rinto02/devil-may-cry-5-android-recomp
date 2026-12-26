# Phase B — exact Termux request (owner-local exe, metadata/assembly only)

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
