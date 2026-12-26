# Lift automation (owner-local)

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
