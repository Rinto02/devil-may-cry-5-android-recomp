# Plan — DMC5 PC → Android static recompilation

Honest framing: this is a **months-long** project with real kill risk.
RE Engine is a modern, heavy engine; no DMC5-class PC game has a proven
constant-60 static-recompilation Android port yet (Arkham City/Origins
recomp boots/gameplay without a 60 FPS claim; UT3 recomp measured
~27–43 FPS). First frame alone may take weeks. 60 FPS is a goal,
not a promise. Target phone: Adreno 825, passive cooling — heat is
the limiter, so cap-30 stability comes before cap-60.

## Target build (public info only)

- Devil May Cry 5, PC Steam, x86_64, DirectX 11 minimum (DXVK-class path,
  not VKD3D), ~35 GB install, 8 GB RAM minimum on PC.
- Denuvo removed Feb 2020. No kernel anti-cheat known for the campaign.
- Exact exe build/hash must be pinned from the player's own copy
  (metadata only, see `docs/METADATA-CHECKLIST.md`) before any lifting.
  A different patch version = different function map.

## Architecture

```
player's own DMC5.exe ──(local lifter, player's machine)──▶ generated/ (never committed)
                                                                    │
hand-written runtime (this repo) ── Win32/DX11/XAudio2 shims ──────┤
                                                                    ▼
                                              native ARM64 APK (own launcher/controls)
```

- **Lifter:** x86_64 → C (then clang → ARM64), function-at-a-time,
  with a guest register/memory model. Selected M2 candidate: `sp00nznet/pcrecomp` (MIT), using its
  `disasm64` → `lift64_cpu` → `generate64` path. Function-scoped
  x87/VEX coverage, EH, indirect-call closure and generated-C runtime
  compatibility remain unproven; see `docs/M2-REAL-EXE-ANALYSIS.md`.
- **Runtime shims (hand-written, this repo):**
  - Win32: threads, TLS, SEH/exceptions, timing, file I/O, registry stubs
  - DX11 → Vulkan translation for the exact call surface DMC5 uses
  - XAudio2 → AAudio; input: touch layout + gamepad; saves: private
    storage with explicit export only
  - SIMD: SSE/AVX semantics mapped to NEON in generated code helpers
- **Generated code never enters git.** CI builds only the runtime +
  a stub generated unit, proving the toolchain, signing and packaging.

## Milestones

| # | Milestone | Proof |
|---|-----------|-------|
| M0 | Repo, plan, runtime skeleton, CI green | this commit |
| M1 | Pin exact exe build; PE/API/.pdata/instruction census | build hash + PE/import/.pdata metadata pinned; Capstone instruction census still pending |
| M2 | Lifter evaluation on a small known function set | function-scoped lift compiles and differential test passes; currently HOLD |
| M3 | Runtime boots generated entry stub; first log lines | device log, no game code |
| M4 | **First frame** (clear/present via DX11→Vulkan shim) | screenshot + log |
| M5 | Title screen | screenshot + FPS HUD |
| M6 | Prologue gameplay, Nero lit, no black scene | screenshot + log + FPS |
| M7 | First combat stable 10 min, cap 30, heat-stable | FPS/temp log |
| M8 | Cap 60 test, save/load, audio, full touch layout | device evidence |

## Kill criteria

Stop and say so plainly if any of these hit:

1. The pinned exe uses protection/obfuscation that blocks lifting
   (self-modifying code, packed sections) with no clean workaround.
2. Indirect-branch/exception surface makes function discovery
   unrecoverable after M2 evaluation.
3. First frame not reached after the M2–M4 batch with no
   log-actionable cause.
4. Combat GPU-hangs on Adreno 825 at cap 30 like the Switch 2 route,
   after driver A/B (System vs Turnip).

## Rules

- Commits authored as Rinto02. CI: ccache, cache saved even on failure,
  only changed files rebuild, fail-fast dependency handling.
- Stable APK signing from Actions secrets only; never commit a keystore.
- No game files/generated code/caches in repo or APK. Player brings
  their own copy; generation happens on the player's machine.
- Every build labelled honestly: skeleton / diagnostic / first-frame /
  playable. No boot/FPS claim without device screenshot + log.

## Research findings (2026-12-23)

Precedent is real but smaller than DMC5: Arkham City/Origins and UT3
(32-bit x86, D3D9/UE3) statically recompiled to ARM64 Android with
Win32 hosts + DXVK/Turnip, BYO Steam files, generated code excluded;
Frostpunk and Danganronpa UDG are closer x86-64/D3D11 examples but
experimental/smaller. No DMC5-class (x86-64 RE Engine, ~132 MiB exe,
multithreaded) constant-60 precedent exists.

- **Lifter starting point: pcrecomp** (`sp00nznet/pcrecomp`) —
  `disasm64` (.pdata/Guard CF/relocations/SEH funclets/switch tables),
  `lift64_cpu` (x86-64→C, 16 GPR + 16 XMM, SSE2), `generate64`,
  guest C++ EH via `eh64.c`. Documented gaps: x87/MMX TODO;
  AVX/VEX/FMA coverage must be censused first.
- Ghidra/Binary Ninja: analysis aids only, decompiler output is not
  recompilable whole-game C. Remill/McSema/RetDec/revng: research or
  decompilation-oriented, not the main path. XenonRecomp lessons:
  lifter is half the project, runtime/HLE is the other half.
- **Force DX11** (`dmc5config.ini` TargetPlatform=DirectX11; DX12 is
  default on PC) and translate D3D11/DXGI via Android DXVK/Turnip.
- Denuvo removed 2020-02-06; Steam DRM/API stubs still needed,
  Cameo online disabled/stubbed. Verify pinned build for
  SteamStub-like sections, TLS callbacks, writable-executable sections.
- Biggest risks ranked: function discovery/indirect branches,
  SEH/C++ EH across guest frames, TLS/TEB (GS segment), AVX/FMA
  lifter coverage (force SSE-only CPU path if one exists),
  x86 TSO vs ARM64 memory ordering, Win32/DX11 surface size,
  generated-C build scale (chunked TUs, ccache, -O1 baseline).

Timeline honesty (one team, pcrecomp+DXVK reuse, Adreno-first):
binary census 1–2 weeks; lift+compile 3–6 weeks; Android runtime
skeleton 4–8 weeks; boot to menu 2–4 months; playable first mission
4–9 months; broadly stable 9–18 months. Mandatory AVX2 with no
fallback adds 2–4 months; anti-tamper/self-modifying code in the
pinned build = stop and reassess.

First gates before deep commitment: pin exact Steam build + hashes
(metadata only), PE census, instruction census (VEX/AVX/FMA/BMI/x87,
lock ops, gs: accesses, cpuid sites), pcrecomp lift dry run with
TODO counts, SSE-only CPU-path test, import census.
