# Architecture

## Status

Current status and next steps: [STATUS.md](STATUS.md).

Sections below are a dated record.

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
