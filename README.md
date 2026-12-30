# Devil May Cry 5 — Android Static Recompilation

A clean-room **runtime + tooling** project to run the PC (Windows x86_64)
version of Devil May Cry 5 on Android ARM64 by **static recompilation**:
the game's x86_64 code is translated ahead of time, on the player's own
machine, from the player's own legally owned copy, into native ARM64 code.
No emulation, no JIT, no shader Prepare step.

> **Status (2026-12-30): the game BOOTS with a real picture** on the
> owner's REDMI Turbo 4 Pro (Adreno 825) using a user-picked custom
> Turnip driver: shader prewarm 3,650, presents 5,040, draw 44,145,
> backbuffer fully non-black, audible sound, save data created, touch +
> gamepad input working, fullscreen. It has advanced past the save
> dialog and **reached the main menu** (New Game / auto-assist screen,
> presents 7,140, draw 125,176, DXVK 3.1.1 + custom Turnip), then
> crashed pressing NEXT into gameplay (sig11 pattern
> `0x8080808080808088`). **Main menu (D5) proven; gameplay (D6) and
> FPS are NOT proven yet.** Details: [docs/STATUS.md](docs/STATUS.md).

![Boot proof 2026-12-30](docs/assets/boot-2026-12-30.jpg)

*2026-12-30, REDMI Turbo 4 Pro (Adreno 825), custom Turnip driver:
the game rendering its "ATTENTION — No save data exists" dialog at
presents=5040, shader=3650, draw=44145. Boot/picture proof only —
main menu reached later the same day (below); gameplay not proven yet.*

![Main menu proof 2026-12-30](docs/assets/main-menu-2026-12-30.jpg)

*2026-12-30: New Game auto-assist screen (main menu reached),
presents=7140, shader=3650, draw=125176. Crash on NEXT into gameplay
is the open blocker.*
> This repository contains no game code, no generated code, no game files,
> no keys, and no assets. Generated code is produced locally by each player
> from their own copy and must never be committed here.

## Status

See [docs/STATUS.md](docs/STATUS.md): what is proven on the phone, what
is only host-tested, open problems and next steps.

## Why static recompilation

- The Switch 2 route (Cherry Native) boots but GPU-hangs on the target
  phone (Adreno 825) and needs a 103,322-shader Prepare.
- PC translation layers (Box64/FEX + Wine) work but are emulation/JIT,
  which this project explicitly rejects.
- Static recompilation is the only route to a genuinely native ARM64
  build. The lift itself finished on the owner's phone in a day
  (2026-12-25); the remaining work is runtime/render/audio gates.
  Boot/picture/main menu landed 2026-12-30 (above); gameplay/FPS
  are still unproven and no date is promised. See `PLAN.md`.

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
   surface the generated code calls; D3D11 goes to DXVK through a COM
   bridge.
5. The Android app in `android/` supplies the window. It loads the
   library Termux builds from the lifted code (`docs/APP-LIB.md`).

## Layout

- `PLAN.md` — milestones, kill criteria, timeline honesty
- `docs/ARCHITECTURE.md` — runtime design
- `docs/METADATA-CHECKLIST.md` — what we need from the player's copy
- `runtime/` — hand-written host runtime (C++17, CMake)
- `tools/` — metadata analyzer + clean-tree checker
- `android/` — APK packaging notes/script
- `.github/workflows/` — CI (ccache, stable signing via secrets)

## Legal / clean-tree rules

- Never commit: game executables/DLLs, generated code, game assets
  (the one boot screenshot above is the owner's own device capture,
  kept as status evidence),
  shader caches, keys, firmware, saves, or dumps.
- CI runs `tools/check_clean_tree.py` and fails if any appear.
- Bring your own copy. This project ships no Capcom content.
- Not affiliated with Capcom.
