# Devil May Cry 5 — Android Static Recompilation

A clean-room **runtime + tooling** project to run the PC (Windows x86_64)
version of Devil May Cry 5 on Android ARM64 by **static recompilation**:
the game's x86_64 code is translated ahead of time, on the player's own
machine, from the player's own legally owned copy, into native ARM64 code.
No emulation, no JIT, no shader Prepare step.

> **Status: plan + skeleton only. The game does not boot yet.**
> This repository contains no game code, no generated code, no game files,
> no keys, and no assets. Generated code is produced locally by each player
> from their own copy and must never be committed here.

## Why static recompilation

- The Switch 2 route (Cherry Native) boots but GPU-hangs on the target
  phone (Adreno 825) and needs a 103,322-shader Prepare.
- PC translation layers (Box64/FEX + Wine) work but are emulation/JIT,
  which this project explicitly rejects.
- Static recompilation is the only route to a genuinely native ARM64
  build. It is also the slowest: **months, not days.** See `PLAN.md`.

## How it will work

1. Player supplies their own Steam PC copy (Denuvo was removed from DMC5
   PC in Feb 2020; Steam ownership still applies).
2. `tools/census.py` reads **metadata only** (hash, sections, import/API
   surface, .pdata function boundaries, instruction census) from the
   player's executable to pin the exact build — see `docs/CENSUS.md`.
   `tools/analyze_pe.py` is the smaller quick-look variant.
3. A lifter translates x86_64 functions to C/ARM64 in `generated/`
   (git-ignored, never committed).
4. The hand-written runtime in `runtime/` provides the Win32/DX11 surface
   the generated code calls: window/input, DX11→Vulkan, XAudio2→AAudio,
   files/saves, threads, timing.
5. Android shell in `android/` packages runtime + the player's generated
   code into a single-game APK with its own launcher and touch controls.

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
