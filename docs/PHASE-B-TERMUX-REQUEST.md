# Phase B — exact Termux request (owner-local exe, metadata/assembly only)

## Status

Current status and next steps: [STATUS.md](STATUS.md).

Sections below are a dated record.

Do NOT send the exe. Send only the four `.txt` outputs + the census
JSON + the sha256 line. Image base `0x140000000`; ranges below are
VA = base + RVA. End RVA is the next attributed .pdata function start
from the locally generated IAT map (untracked) — an upper bound, not a proven
function end; that is exactly what the disassembly will settle.

| # | Purpose | Start VA (RVA) | End VA (RVA) | Why this one |
|---|---|---|---|---|
| 1 | small leaf/call wrapper | `0x1400029bc` (`0x29bc`) | `0x1400029f8` (`0x29f8`) | 60 B bound, single import `LocalAlloc` |
| 2 | flags/branch + call | `0x140001030` (`0x1030`) | `0x140001110` (`0x1110`) | 224 B bound, single import `GetProcAddress` |
| 3 | memory + multi-call | `0x14027fd840` (`0x27fd840`) | `0x14027fd900` (`0x27fd900`) | 192 B bound, critical-section + `UnregisterDeviceNotification` |
| 4 | multi-import call path | `0x1402802900` (`0x2802900`) | `0x1402802a3f` (`0x2802a3f`) | 319 B bound, Raw Input registration caller |

## Commands (Termux, in the folder containing the exe)

```sh
EXE=./DevilMayCry5.exe
sha256sum "$EXE"
# expected: 1ba17bb03b4666be03e42fe04f214bea23898765a2d37934da73b045320ac6d5
# if it differs, STOP and send only the sha256 line.

objdump -d -M intel --start-address=0x1400029bc --stop-address=0x1400029f8 "$EXE" > fn1-29bc.txt
objdump -d -M intel --start-address=0x140001030 --stop-address=0x140001110 "$EXE" > fn2-1030.txt
objdump -d -M intel --start-address=0x14027fd840 --stop-address=0x14027fd900 "$EXE" > fn3-27fd840.txt
objdump -d -M intel --start-address=0x1402802900 --stop-address=0x1402802a3f "$EXE" > fn4-2802900.txt

# census re-run (repo checkout on the phone; metadata JSON only)
python3 tools/census.py --iat-refs "$EXE" > census-rerun.json
```

## Send back exactly

1. The `sha256sum` line.
2. `fn1-29bc.txt`, `fn2-1030.txt`, `fn3-27fd840.txt`, `fn4-2802900.txt`
   (full objdump output, unedited).
3. `census-rerun.json`.

With those, the next step is: pick the smallest clean function, lift
it, compile, and differential-test return/memory/flags — then the
M2 GO/HOLD re-decision. Until then Gate B stays HOLD (⬜ in PLAN.md).
