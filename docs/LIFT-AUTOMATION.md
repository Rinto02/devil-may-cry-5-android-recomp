# Lift automation (owner-local)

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

Generated code stays on the owner's phone. Never commit/upload it.

## Measured counts (2026-12-25, objdump linear sweep = upper bound)
VEX/YMM/ZMM 19, x87 269, GS operands 136, lock-prefixed 114737,
indirect calls 31061. VEX tiny: bulk code is SSE2-class, AVX semantics
are a small patch surface, not a whole-lifter blocker. x87/GS small
but real; function-scoped attribution still pending.

## Termux run (staged, resumable)
```sh
cd ~/dmc5
git pull
bash tools/lift_pipeline.sh /sdcard/Download/DevilMayCry5.exe
```
Stage 1 counts, stage 2 disasm64 catalog, stage 3 lift
1000 funcs/chunk, WORKERS=8 parallel, all chunks one run, resume
skips finished. RAM/temp log-only, no guard (owner order).
**Result 2026-12-25: catalog 178,664, chunks 179/179, TODO 956,
unresolved 0, complete.**
Send only `~/dmc5-lift-local/insn-counts.json` + `lift-summary.json`.

## Compile integration (next, owner Termux)
```sh
cd ~/dmc5
git pull
bash tools/compile_generated.sh
```
Parallel clang compile of `~/dmc5-lift-local/generated/chunk-*.c`
to ARM64 `-fPIC -O0` objects (shared-lib link; non-PIC emutls TEB
relocations fail ld.lld), error-kind + TODO-kind classification.
Resume skips only objects whose `obj/chunk-XXXX.o.flags` stamp
matches current flags; stale pre-PIC objects recompile in place.
Then link + entry checkpoint:
```sh
ENTRY_CALL=1 bash tools/link_entry.sh
```
Send ONLY `~/dmc5-lift-local/compile-summary.json` /
`link-summary.json`; generated code/objects/logs stay on phone.
pcrecomp MIT rev `8988811`, cloned owner-local, not vendored.
Verified flags: `disasm64.py IMAGE -o catalog.json --funcs-txt funcs.txt`;
`lift64_cpu.py PE funcs.txt out.c ADDR_HEX...` (no flags).

## TODO helpers postprocess (2026-12-25, host-tested, device ⬜)
`tools/postprocess_generated.py` (run by compile_generated.sh +
supplement_lift.sh) rewrites exactly-translatable RECOMP_TODOs in
owner-local generated C: bnd control transfers, 64-bit div/idiv
true 128-bit numerator via __int128, 8/16/32-bit div/idiv #DE
guards (lifter emits narrow forms guard-less), pmulld xmm reg+mem.
#DE (divisor 0, quotient overflow) aborts via RECOMP_TODO with VA.
Note: the first div/idiv matcher never fired on real chunks — the
lifter suffixes every emitted line with /* VA: mnemonic op_str */,
which the regex did not skip; fixed and regression-tested with
commented shapes. No re-lift needed: rerun compile_generated.sh,
only changed chunks recompile (stamp invalidation), then link.
Expected postprocess line: div128~257 idiv128~158 (TODO 478
triage) pmulld+pmulld_mem~8; narrow counts are extra (not TODOs).

### Where this stands (2026-12-26)

✅ Whole-image lift + ARM64 compile complete on the owner's phone
(179/179, 178,664 functions, unresolved 0); auto-closure supplement
lift runs locally per rerun (defined up to 181,678). Remaining work
is runtime/render/audio. See status block above.
