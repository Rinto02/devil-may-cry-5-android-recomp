# Architecture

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
4. **DX11 → Vulkan.** Hand-written translation for the used subset:
   device/context, buffers/textures, shaders (DXBC → SPIR-V via a
   translator at generation time on the player's machine, cached
   locally — never shipped), render targets, present. This replaces
   the 103k-shader Prepare: PC DXBC translation is per-shader,
   on-demand, and cached in the player's own storage.
5. **Audio/input/saves.** XAudio2 → AAudio ring; touch layout
   (Y melee / X shoot / B jump / A evade, RB lock-on, RT Devil
   Trigger, LB Breaker, LT Exceed, d-pad styles) + gamepad;
   saves in private storage, export only on explicit user action.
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

### Where this stands (2026-12-26)

Pieces 1–3 exist and are device-proven to the Wwise gate (lift,
guest model, Win32/COM shim surface 553/553 registered). Piece 4 is
partial: D3D11 device/swapchain/backbuffer objects exist, shader
translation and real Vulkan rendering do not yet. Piece 5 is
partial: WASAPI/XAudio2 objects + PCM ring exist host-side, audible
AAudio output and touch/HUD are not done. Piece 6 shell is D1/D3
proven; game integration is not. See status block above.
