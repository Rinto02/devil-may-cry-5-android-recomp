# Devil May Cry 5 — Android Static Recompilation

A clean-room **runtime + tooling** project to run the PC (Windows x86_64)
version of Devil May Cry 5 on Android ARM64 by **static recompilation**:
the game's x86_64 code is translated ahead of time, on the player's own
machine, from the player's own legally owned copy, into native ARM64 code.
No emulation, no JIT, no shader Prepare step.

> **Status (2026-12-26): lift + compile complete, game init running on
> device to D3D11 swapchain/backbuffer; blocked at the Wwise audio
> init/Term gate. The game does not boot yet** — no shader, no first
> Present, no title screen. Full proven/remaining list below.
> This repository contains no game code, no generated code, no game files,
> no keys, and no assets. Generated code is produced locally by each player
> from their own copy and must never be committed here.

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

## Why static recompilation

- The Switch 2 route (Cherry Native) boots but GPU-hangs on the target
  phone (Adreno 825) and needs a 103,322-shader Prepare.
- PC translation layers (Box64/FEX + Wine) work but are emulation/JIT,
  which this project explicitly rejects.
- Static recompilation is the only route to a genuinely native ARM64
  build. The lift itself finished on the owner's phone in a day
  (2026-12-25); the remaining work is runtime/render/audio gates.
  No boot date is promised. See `PLAN.md`.

## How it works

1. Player supplies their own Steam PC copy (Denuvo was removed from DMC5
   PC in Feb 2020; Steam ownership still applies).
2. `tools/census.py` reads **metadata only** (hash, sections, import/API
   surface, .pdata function boundaries, instruction census) from the
   player's executable to pin the exact build — see `docs/CENSUS.md`.
   `tools/analyze_pe.py` is the smaller quick-look variant.
3. A lifter translates x86_64 functions to C/ARM64 locally on the
   phone (generated code stays on device, never committed). ✅ Done:
   179/179 chunks, 178,664 functions, ARM64 compile 179/179.
4. The hand-written runtime in `runtime/` provides the Win32/DX11
   surface the generated code calls (553/553 imports registered):
   window/input, files/saves, threads, timing are device-proven to
   the Wwise gate; DX11→Vulkan rendering and XAudio2/Wwise→AAudio
   audible output are ⬜ remaining.
5. Android shell in `android/` is D1/D3 device-proven (Vulkan
   clear/present). Packaging runtime + generated code into the
   single-game APK with launcher/touch/HUD is ⬜ remaining.

## Layout

- `PLAN.md` — milestones, kill criteria, timeline honesty
- `docs/ARCHITECTURE.md` — runtime design
- `docs/METADATA-CHECKLIST.md` — what we need from the player's copy
- `runtime/` — hand-written host runtime (C++17, CMake)
- `tools/` — metadata analyzer + clean-tree checker
- `android/` — APK packaging notes/script
- `.github/workflows/` — CI (ccache, stable signing via secrets)

## Legal / clean-tree rules

- Never commit: game executables/DLLs, generated code, game assets,
  shader caches, keys, firmware, saves, or dumps.
- CI runs `tools/check_clean_tree.py` and fails if any appear.
- Bring your own copy. This project ships no Capcom content.
- Not affiliated with Capcom.
