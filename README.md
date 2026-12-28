# Devil May Cry 5 — Android Static Recompilation

A clean-room **runtime + tooling** project to run the PC (Windows x86_64)
version of Devil May Cry 5 on Android ARM64 by **static recompilation**:
the game's x86_64 code is translated ahead of time, on the player's own
machine, from the player's own legally owned copy, into native ARM64 code.
No emulation, no JIT, no shader Prepare step.

> **Status (2026-12-28): lift + compile complete, game init running on
> device to shader creation (70), clear (50) and Present (20). The
> game does not boot yet** — no draw, no real D3D11→Vulkan frame, no
> title screen. DXVK COM bridge merged to main, host/CI-proven.
> Full proven/remaining list below.
> This repository contains no game code, no generated code, no game files,
> no keys, and no assets. Generated code is produced locally by each player
> from their own copy and must never be committed here.

## Status update (2026-12-28)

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

Wwise Term is bypassed by guard `c70ea32` (device 2026-12-27,
`wwise_term_guard count=1`) — **not a Wwise fix**: sink init was
never attempted, real sink-init fix in progress, audible audio ⬜.
✅ Shader creation (70), input layout (4), clear (50), **Present
(20)** device 2026-12-28; draw/OM/viewport/IA still 0.

Host/CI-proven, device proof ⬜:

- ✅ Step 4 COM bridge to DXVK (opt-in `DMC5RT_DXVK=1`, merged from
  `dxvk-test` 2026-12-28): guest COM wrappers forward to real DXVK
  D3D11/DXGI — factory/adapter/output/swapchain/device/child +
  context slots 3–147, WCHAR desc override, mock-backend host test.
  Game shader/Present through it ⬜.
- ✅ APK Prepare scaffolding: SAF game-folder pick, exe size/SHA-256
  pinned-build validation, cache-key/stale detection for
  `libdmc5gen.so`, save export/import bundle (CRC, backup-before-
  overwrite), AAudio output stream, touch buttons + remap, Raw Input
  device-arrival frontend. In-APK lift/compile stage and audible
  audio ⬜; folder validation is not a boot claim.

Current gates — ⏳ **draw/loading stall** (`presents=20 shader=70
draw=0`, waiters parked) and ⏳ **Wwise real sink init** (Term guard
is a bypass, not a fix; no WASAPI/XAudio2 attempt yet).

Still remaining — ⬜ (device-only unless named):

- ⬜ Wwise init completion / WASAPI-XAudio2 device creation, audible
  audio output (AAudio).
- ⬜ Draw (`draw=0`), OM render targets / viewport / IA set (all 0),
  real game frame through DXVK, first game frame.
- ⬜ Title screen (D5), save/load, gameplay (D6), stability (D7),
  FPS/heat. No boot/title/frame/FPS claim until device proof.
- ⬜ In-APK Prepare lift/compile producing `libdmc5gen.so` (Termux
  pipeline is the proven path today), final touch/HUD design.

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
   window/input, files/saves, threads, timing, Steam local/offline
   are device-proven through Present. DX11→Vulkan is bridged to
   DXVK host/CI-side (device game frame ⬜); AAudio output stream
   exists, audible output ⬜ until Wwise reaches device creation.
5. Android shell in `android/` is D1/D3 device-proven (Vulkan
   clear/present) with Prepare folder validation, save export/import,
   touch buttons and device-arrival wiring host/CI-proven (device
   ⬜). In-APK lift/compile to `libdmc5gen.so` and final launcher/
   HUD design are ⬜ remaining.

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
