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
  with a guest register/memory model. Candidates to evaluate in M1:
  Remill/McSema-style lifting, Ghidra-assisted function discovery,
  revng, RetDec; lessons from XenonRecomp (PPC→C, hand-written runtime)
  and the Arkham/UT3 PC recomp projects.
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
| M1 | Pin exact exe build; metadata + import surface report | analyzer JSON from player's copy |
| M2 | Lifter evaluation on a small known function set | translated fn passes host test |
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
