# Lift automation (owner-local)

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
Stage 1 counts (skipped, already done), stage 2 disasm64 catalog
(minutes), stage 3 lift 1000 funcs/chunk, 10 chunks/run, 600s/chunk.
Stop conditions: RAM available <800MB or thermal >40C stops before
next chunk; rerun same command to resume. Charger + cool phone.
Send only `~/dmc5-lift-local/insn-counts.json` + `lift-summary.json`
(chunks_done/total, catalog_functions, TODO/unresolved counts).
pcrecomp MIT rev `8988811`, cloned owner-local, not vendored.
Verified flags: `disasm64.py IMAGE -o catalog.json --funcs-txt funcs.txt`;
`lift64_cpu.py PE funcs.txt out.c ADDR_HEX...` (no flags).
