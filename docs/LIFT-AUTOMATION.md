# Lift automation (owner-local)

## Status

Current status and next steps: [STATUS.md](STATUS.md).

Sections below are a dated record.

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
