# M2 executable/lifter compatibility assessment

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
Current gate is Wwise audio init. See status block above.
