# M2 executable/lifter compatibility assessment

## Status

Current status and next steps: [STATUS.md](STATUS.md).

Sections below are a dated record.

Date: 2026-12-24
Input: player-supplied `DevilMayCry5.exe` (metadata/disassembly only)
SHA-256: `1ba17bb03b4666be03e42fe04f214bea23898765a2d37934da73b045320ac6d5`
Size: 136,837,096 bytes

## Result

**M2 status: HOLD — do not attempt a whole-image lift yet.**

The pinned image is PE32+ AMD64. Its exception directory is 3,235,476 bytes,
which is 269,623 12-byte `RUNTIME_FUNCTION` records before filtering chained
entries and malformed ranges. This is enough metadata to seed a function
catalog, but it is not proof that every record is an independent function.

## Instruction scan

Capstone was not installed in the analysis environment and package download
failed because outbound DNS was unavailable. The repository's Capstone census
was therefore not run. As a separate diagnostic, GNU binutils `objdump -d -M
intel` was run over executable sections. This is a linear sweep and can decode
embedded data/padding as instructions; these are upper-bound indicators, not
function-scoped counts.

| Section | Bytes on disk | Decoded instruction lines |
|---|---:|---:|
| `.text` | 72,431,104 | 17,277,237 |
| `.bind` | 234,056 | 78,434 |

The `.text` scan found:

| Signal | Count |
|---|---:|
| VEX/vector mnemonics | 18 |
| FMA mnemonics | 0 |
| BMI/misc feature mnemonics | 0 |
| x87 mnemonics | 357 |
| lock-prefixed instructions | 114,741 |
| GS-relative memory operands | 136 |
| CPUID | 7 |
| direct calls | 1,432,288 |
| indirect calls | 54,386 |
| direct jumps | 374,947 |
| indirect jumps | 1,365 |

The `.bind` sweep decoded 78,434 lines. Its most frequent port-I/O
mnemonics included `in` (1,284), `out` (1,279), `ins` (712), and
`outs` (707). The section is executable and high-entropy in the existing M1
report. Do not treat this scan as a reason to unpack, patch, or bypass it.
The project must lift only code that can be lawfully analyzed and run without
circumventing access controls; the `.bind` section remains excluded pending
a clean, documented explanation of its role.

## pcrecomp evaluation

Upstream candidate: [sp00nznet/pcrecomp](https://github.com/sp00nznet/pcrecomp),
MIT-licensed, inspected at revision
`0498c7fa5c2ddfbdca7243185c75f9be851d62bd`.

Relevant upstream components:
- `tools/disasm/disasm64.py`: PE32+ function recovery using .pdata,
  Guard CF, exports, DIR64 relocations, SEH funclets, thunks and recursive
  descent. Requires Capstone.
- `tools/lift/lift64_cpu.py`: x86-64 to C using a CPU-struct model with
  16 GPRs, 16 XMM registers, SSE/SSE2 handling and long-mode string ops.
- `tools/lift/generate64.py`: whole-PE translation-unit and dispatch
  generation.

Documented/observed gaps:
- x87 and MMX deliberately emit `RECOMP_TODO`.
- The inspected x64 lifter's SSE whitelist contains legacy SSE mnemonics;
  it does not contain VEX-prefixed forms. The 18 VEX mnemonics found in
  the .text linear sweep therefore require a function-scoped lift test.
- GS/TEB operands have explicit helper paths in the lifter, but the runtime
  must supply correct TEB state and thread-local semantics.
- The 54,386 indirect calls in the linear sweep make catalog closure and
  unresolved-target handling a major integration gate.
- .pdata/SEH parsing and generated guest C++ EH must be validated against
  this executable before the engine can be considered liftable.

## Next M2 gate

1. Run `tools/census.py` with Capstone installed; compare its report to this
   independent objdump scan and reconcile import-count differences.
2. Run `disasm64.py` against the pinned executable, excluding `.bind`
   unless its role is established without bypassing protection.
3. Select a small, ordinary .text function from the recovered catalog.
4. Run `lift64_cpu.py` and compile the generated C against a compatible
   pcrecomp CPU runtime; record TODOs and unresolved references.
5. Differential-test a leaf function and one function with memory/flags.
6. Only then decide whether to vendor/adapt pcrecomp or implement targeted
   missing semantics.

No generated game code, binary bytes, proprietary assets, or game data are
stored in this repository. No whole-image lift or DMC5 boot is claimed.

### Gate update (2026-12-26)

The HOLD below is superseded: **Gate B PASS** (2026-12-25),
whole-image lift/compile complete, entry executing on device.
Update 2026-12-30: game boots with picture/sound/save/input via
custom Turnip; main menu/gameplay unproven. See `docs/STATUS.md`.
