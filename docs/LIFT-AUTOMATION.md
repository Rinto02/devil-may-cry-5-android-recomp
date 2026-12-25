# Lift automation (owner-local)

Generated code stays on the owner's phone. Never commit/upload it.

## Termux run
```sh
cd ~/dmc5   # repo clone
git pull
bash tools/lift_pipeline.sh /sdcard/Download/DevilMayCry5.exe
```
Fail-fast: SHA mismatch, missing pcrecomp rev/tools stop immediately.
Outputs (send only these): `~/dmc5-lift-local/insn-counts.json`,
`lift-summary.json`, `disasm-help.txt`, `lift-help.txt`.
Counts: VEX/YMM/ZMM, x87, GS operands, lock, indirect calls (objdump
linear sweep = upper bound); generated files, function refs,
TODO/unresolved (summary only, no generated code).
pcrecomp MIT rev `8988811`, cloned owner-local, not vendored.
