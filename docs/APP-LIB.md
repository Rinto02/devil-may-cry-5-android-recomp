# Running a Termux-built library inside the APK

The game's generated code exists only on the player's phone, so the APK
cannot ship it. Termux builds it into a library and the APK loads it,
which gives it a window for DXVK. ABI: `runtime/include/dmc5rt/app_entry.h`.

Needs the APK from the "Build DMC5 Recomp" workflow, artifact
`dmc5-recomp-apk` (stable-signed release, installs in place).

## Step 1: probe (no game files)

    git pull
    termux-setup-storage          # once
    bash tools/build_app_lib.sh --test

In the app: **Load libs** → in `Download/dmc5-app` pick both
`libdmc5apptest.so` and `libc++_shared.so` → **Run test**. Expected: the
screen fades through red, green and blue for about ten seconds, and
**LOG** (top-right, always visible) ends with
`apptest RESULT: PASS frames=600`.

## Step 2: the game (after step 1 passes)

    bash tools/link_entry.sh      # as before: objects up to date
    bash tools/build_app_lib.sh

**Load libs** → `libdmc5game.so` (or its `libdmc5gen.so` alias) +
`libc++_shared.so` → **START**. Game folder: pick it once with
**Game folder** (Prepare validates exe hash; path is remembered),
default `Download/Maglev/DevilMayCry5`. The
first press asks for "All files access" (the game folder is read from
`Download/Maglev/DevilMayCry5`).

## Limits

- One run per app start; leaving the app while it runs loses the window.
- Pick a **custom Turnip driver** (Driver button → Custom zip) on
  Adreno 825: the stock driver fails the game's HDR pipeline compiles
  and the picture stays black even though presents/draw rise
  (2026-12-30, see `docs/STATUS.md`). With Turnip the game boots to
  its save dialog; the status line shows the live milestone
  (`presents=… shader=… draw=…`). Shader count flat at 3650 = prewarm
  done, not stuck.
- The game runs immersive fullscreen (notch/status/navigation bars
  hidden). **LOG** stays visible top-right after START (the bars hide, it does
  not). It shows the log tail with **Copy all** and **Export** (full
  log to a file you pick). Once All-files access is granted the log
  is also mirrored to `Download/dmc5-app/run.log` for Termux:
  `grep -E "milestone_summary|first_draw|app_fault" /sdcard/Download/dmc5-app/run.log | tail`
- A crash closes the app. Open it again and press **LOG**.
- The Termux-side auto-closure loop does not run inside the app: an
  `unresolved dispatch` in the log still needs `link_entry.sh`, then
  `build_app_lib.sh` again.
- CI APK is stable-signed (secret keystore): install in place,
  saves/imported libs survive. First install over an old debug-signed
  shell needs one uninstall.
