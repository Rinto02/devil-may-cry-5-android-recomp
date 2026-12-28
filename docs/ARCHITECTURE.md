# Architecture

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

## Pieces

1. **Lifter (local, player's machine).** Translates x86_64 functions
   from the player's own exe to C in `generated/`. Function discovery
   is the hard part: indirect branches, jump tables, SEH unwind data
   (`.pdata`/`.xdata` helps — x64 exception tables enumerate functions),
   TLS callbacks, and RE Engine's own job system.
2. **Guest model.** Generated code runs against a flat guest memory
   image + register file helpers (`runtime/include/dmc5rt/guest.h`),
   XenonRecomp-style: recompiled functions are plain C functions taking
   a context pointer; calls to imports dispatch to runtime shims.
3. **Win32 shim.** Only the surface DMC5 actually imports (pinned in
   M1): kernel32 threads/sync/timing/files, user32 window/input stubs,
   advapi32 registry stubs, ws2_32 minimal.
4. **DX11 → Vulkan.** Guest COM wrappers bridge to DXVK-native
   D3D11/DXGI (opt-in, host/CI-proven, device game frame ⬜):
   device/context slots 3–147, resources/views/shaders/states,
   present. DXVK owns DXBC → SPIR-V translation + shader cache in
   the player's own storage — never shipped.
5. **Audio/input/saves.** XAudio2/WASAPI → PCM ring → AAudio stream
   (audible ⬜ until Wwise gate); touch layout (Y melee / X shoot /
   B jump / A evade, RB lock-on, RT Devil Trigger, LB Breaker, LT
   Exceed, d-pad styles) + gamepad + remap; saves in private
   storage, CRC bundle export/import only on explicit user action.
6. **Android shell.** Single-game APK, own label/icon/launcher,
   stable signing, no library/store UI.

## Known hard problems (ranked)

1. Function discovery completeness (indirect calls, vtables, callbacks)
2. SEH/C++ exceptions across generated frames
3. AVX/SSE semantics + x87/SSE rounding edge cases in RE Engine math
4. DX11 shader translation correctness (DXBC → SPIR-V) + Adreno quirks
5. Threading/timing fidelity (job system, frame pacing, heat)
6. Steam local/offline client (own copy; stats/achievements/remote
   storage persist locally, server features fail honestly offline)

## Non-goals

- No emulation/JIT fallback. If static recompilation fails a kill
  criterion in `PLAN.md`, the project stops and says so.
- No shipped generated code, shader caches, or game data — ever.

### Where this stands (2026-12-27)

Pieces 1–3 exist and are device-proven to the Wwise gate (lift,
guest model, Win32/COM shim surface 553/553, Steam local/offline,
pump flowing). Piece 4: DXVK COM bridge host/CI-proven incl. context
slots 3–147; game shader/Present/frame on device ⬜. Piece 5: AAudio
stream + touch/remap + save bundle host/CI-proven; audible output
and in-game save/load ⬜. Piece 6 shell D1/D3 proven with Prepare
folder validation; in-APK lift/compile ⬜. See status block above.
