# M1 census — what it is, how to run it, what it decides

The census is the first real measurement of the pinned DMC5 PC exe.
It runs **on the player's own phone/PC, on their own copy** and emits
metadata only (hashes, names, counts). The exe itself never leaves
the device and never enters this repo or workspace.

## Run it (phone, Termux — no PC needed)

After the exe-depot download in `PHONE-METADATA.md`:

```
pkg install -y python git
pip install capstone        # optional but strongly preferred
cd ~/dmc5-meta
git clone https://github.com/Rinto02/devil-may-cry-5-android-recomp
python3 devil-may-cry-5-android-recomp/tools/census.py \
  "$(find ~/dmc5-meta/exe -name 'DevilMayCry5.exe' | head -1)" \
  --md dmc5-census.md > dmc5-census.json
```

Send back `dmc5-census.json` (or the `.md`) + depot manifest ID + DLC
names. Do not send the exe, password, or Steam Guard codes.

Without capstone the tool still runs the full PE/API/.pdata census and
falls back to a **labelled degraded byte-pattern scan** for
instructions (upper bounds only). With capstone it does a real linear
disassembly census. A ~130 MiB exe takes a while on a phone; keep it
charging and in the foreground. `--no-insns` skips the instruction
scan; `--max-insns N` caps it for a quick smoke run.

## What the report contains

| Section | Decides |
|---|---|
| file size + SHA-256, PE header, sections (entropy/flags) | exact build pinned; writable+executable sections = packing/self-modifying kill-check |
| imports + delay imports, categorised | Win32/DX11/DXGI/XAudio2/Steam shim surface size; unknown DLLs to identify |
| exports, TLS callbacks, relocations, load config | entry sequence, Guard CF surface, ASLR/reloc handling in generated code |
| debug/CodeView (GUID, age, PDB basename) | build identity cross-check (no paths leaked) |
| .pdata function boundaries | function count, size distribution, code coverage, gaps/overlaps — lifter workload estimate |
| unwind/EH surface | EH-handler functions, distinct handlers, chained unwind — SEH/C++ EH runtime size |
| instruction census | VEX/AVX, EVEX/AVX-512, FMA, BMI, x87 counts; lock-prefixed atomics (ARM64 ordering); GS/TLS-TEB accesses; cpuid/rdtsc/syscall sites; direct vs indirect calls/jumps; direct-call targets landing on .pdata starts (function-discovery quality) |
| gate notes | plain-language readings of the above for the M1 go/no-go |

## Honest limits

- Counts prove **presence**, not **mandatory**: AVX instructions in the
  binary do not prove the game requires AVX — that needs following the
  cpuid dispatch sites (next step after census) and/or an SSE-path test.
- Linear sweep decodes embedded data/padding as instructions sometimes;
  counts are census-grade, not exact. Function-scoped disassembly
  (walking .pdata ranges) is the M2 refinement.
- The census cannot run at all without the player's exe: there is no
  public copy to measure, and downloading one from anywhere but the
  player's own Steam account is out of bounds for this project.
- Tooling is proven on a synthetic PE in `tests/test_census.py`
  (imports, delay imports, .pdata/EH, cpuid/VEX/lock/GS/indirect-call
  counts, degraded mode labelling). Real-exe behaviour is unproven
  until the first census JSON comes back.
