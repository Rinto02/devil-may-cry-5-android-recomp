# Project status (2026-12-30)

The one place for current status. Other documents link here.

**The game BOOTS with a real picture** on the owner's REDMI Turbo 4 Pro
(Adreno 825) using a user-picked custom Turnip Vulkan driver.
**Main menu (D5) is PROVEN** (2026-12-30: New Game auto-assist
screen, presents 7,140, draw 125,176, DXVK 3.1.1 + custom Turnip);
**gameplay (D6) and FPS are NOT proven yet** — pressing NEXT into
gameplay crashes (sig11 `0x8080808080808088` pattern).

![Boot proof 2026-12-30](assets/boot-2026-12-30.jpg)

*2026-12-30: "ATTENTION — No save data exists" dialog rendered by the
game itself, presents=5040, shader=3650, draw=44145, custom Turnip.*

## Proven on the phone (REDMI Turbo 4 Pro, Adreno 825)

| Item | Evidence |
|---|---|
| Lift and ARM64 compile of the whole exe | 179/179 chunks, 178,664 functions, Gate B PASS |
| Boot + real picture (custom Turnip) | presents=5040 shader=3650 draw=44145, `bb_pixel nonzero=921600/921600`, screenshot above |
| Shader prewarm complete | shader=3650 then flat while draw rises (`shader_prewarm_done` marker); later shader=4071 as menu assets load |
| Audible sound | owner-confirmed 2026-12-29 (XAudio2/Wwise path) |
| Save data created | `data000.bin` 12.9 MB + slot files written on device |
| Input | touch overlay + physical gamepad via DirectInput gamepad device; A=confirm (X A B Y order) |
| Fullscreen | immersive mode, notch/nav/status bars hidden, owner-confirmed 2026-12-30 |
| Advanced past save dialog | presents=7080 shader=4071 draw=122878 before the crash below |
| Steam local/offline gate | `steam_init ret=1 local_offline=1`, no online claim |
| Custom driver loader | Driver System/Custom zip in app, libadrenotools (BSD-2), loud stock fallback |

## Known roots / honest labels

- **Black screen root (fixed by driver choice):** the stock Adreno 825
  Vulkan driver fails 17 HDR (`B10G11R11_UFLOAT`) pipeline compiles
  (`VK_ERROR_UNKNOWN -13`) in DXVK-native 3.2.1 and Sarek 3.0.2 alike,
  so RE Engine's HDR scene composite stayed black. A custom Turnip
  A8xx driver renders correctly. Config knobs were exhausted first
  (fail count 17→17→17); do not reshuffle them.
- **Sig11 pattern/null crashes (recovery landed, root per site open):**
  menu/gameplay crashes dereference pattern pointers
  (`0x8080808080808088`, `0xc8c8c8c8c8c8c8c8` at `0x142a25675`) and
  the c79c0 inline lookup returns null (`rip=0x1424c7a6e rax=0`).
  Our own pattern source is fixed: `heap_alloc` zero-fills instead
  of the old `0xCD` debug fill. Every guest dispatch boundary is
  now a recovery point (`sig11_recover` log): a fault on a null,
  repeated-byte pattern, or non-canonical address returns 0 to the
  caller instead of killing the app; plausible-address faults still
  crash honestly. Site guards remain as safety. Device proof
  pending; per-site roots still need owner objdump
  `0x1424c79c0–0x1424c7c00`, `0x142a21880–0x142a21940`,
  `0x142a25660–0x142a25700`.
- **DXVK 3.2 UAV counter bug** (upstream issue #6126): D3D11
  `InterlockedAdd` becomes two `OpAtomicAdd` in SPIR-V; reproducer
  passes on DXVK 3.1.1. **3.2.1 removed 2026-12-30 (owner order):**
  bundled DXVK is now upstream **v3.1.1** pinned in
  `dxvk-test/build_dxvk.sh` (was Sarek v3.0.2-mali-compat). DXVK
  itself stays — it is the D3D11->Vulkan translator. System-driver
  A/B on 3.1.1 (17 HDR pipeline fails?) + Turnip boot regression
  check are device-proof pending; no System fix claimed.
- Wwise Term guard remains a bypass label; audible sound is proven
  through the later XAudio2 path regardless.

## Open / unproven

1. ~~Main menu / title (D5)~~ — proven 2026-12-30 (auto-assist screen).
2. **Gameplay (D6), FPS, heat** — no claim; presents/sec in dialog
   logs is not a gameplay FPS number. Resolution is clamped
   1280x720 (owner-approved).
3. **In-APK Prepare** (lift/compile inside the app) — scaffolding
   only; the game library is still built in Termux
   (`docs/APP-LIB.md`) and loaded by the app.
4. Save load round-trip, DLC detection from the owner's files,
   lifecycle/background survival.
5. Host-side guest heap reuse is implemented to prevent freed
   allocations growing the process indefinitely. It is not
   phone-proven; rebuild `libdmc5game.so`, run a gameplay session,
   and compare RSS plus crash/freeze recovery logs before D7.

## Next steps, in order

1. **Device test `605ccef`** (lib-only, no APK install):

       cd ~/dmc5 && git pull && bash tools/build_app_lib.sh

   Load only `libdmc5game.so` + `libc++_shared.so`, Driver Custom
   Turnip, START, touch A at the dialog. Pass: crash-free main menu,
   presents past 7080 / shader past 4071, screenshot + LOG.
2. Main-menu navigation (touch + gamepad), then gameplay + FPS/heat
   measurement at 1280x720.
3. Root-fix the c79c0 null lookup with owner-supplied objdump;
   remove guards only with evidence.

No date is promised.

## Build

One workflow (`.github/workflows/build.yml`), one APK:
`dmc5-recomp-apk`. It contains the shell and DXVK, no game code.
The game library is built on the player's phone from their own copy.
