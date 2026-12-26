# M1 census — what it is, how to run it, what it decides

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

## Raw Input callsite follow-up

`dmc5-iat-refs.json` (Raw Input IAT reference RVAs) is generated locally and never committed — game-derived address maps were purged from history 2026-12-26. To build the callsite map on the machine holding the player's own pinned executable, run:

```sh
python3 tools/census.py /path/to/DevilMayCry5.exe --no-insns --iat-refs > dmc5-iat-refs.json
```

The `iat_references.references[]` rows include each matched IAT reference instruction RVA and, in `callers[]`, its containing `.pdata` function start/end RVAs and byte length. The function range is a navigation aid for a local disassembler; it is not a semantic call trace. In particular, it does not infer register/stack arguments, registration flags, `RIDI_*` commands, message handling, or whether a callsite executes. Keep disassembly and executable bytes local; share only the metadata report. A changed executable hash requires a fresh report.

## Real executable metadata (pinned build)

A stripped metadata report is committed as
[`census-real-exe.json`](../census-real-exe.json): file identity plus
imported API names only. The full census (sections, directories, exports,
debug, IAT references) is regenerated locally from the player's own copy
and must not be committed.

| Identity / PE field | Measured value |
|---|---:|
| SHA-256 | `1ba17bb03b4666be03e42fe04f214bea23898765a2d37934da73b045320ac6d5` |
| File size | 136,837,096 bytes |
| Format | PE32+ / AMD64 (`0x8664`) |
| Image base | `0x140000000` |
| Entry RVA | `0x4492134` |
| Image size | 139,128,832 bytes |
| PE subsystem | Windows GUI (2) |

### Section layout

| Section | Virtual size | Raw size | Flags | Entropy |
|---|---:|---:|---|---:|
| `.text` | 72,430,823 | 72,431,104 | execute, read, code | 6.226 |
| `.rdata` | 11,245,584 | 11,246,080 | read | 6.198 |
| `.data` | 49,724,224 | 47,443,968 | read, write | 4.726 |
| `.pdata` | 3,235,476 | 3,235,840 | read | 7.056 |
| `_RDATA` | 54,064 | 54,272 | read | 6.696 |
| `.rsrc` | 217,456 | 217,600 | read | 5.632 |
| `.reloc` | 1,962,460 | 1,962,496 | read | 5.454 |
| `.bind` | 234,056 | 234,056 | execute, read | 7.960 |

There are no writable+executable sections. This rules out that specific
PE-section characteristic; it does **not** prove that the executable is
unpacked or that runtime code modification is impossible. The high-entropy
executable `.bind` section is recorded as metadata only and is excluded
from instruction scanning. Do not unpack, patch, or bypass it.

### Imports and dependency classification

The report records 539 ordinary imports from 35 DLLs plus 14 delayed
imports from 2 DLLs: 553 imported functions across 37 DLLs.

| Area | Census evidence | Porting implication |
|---|---|---|
| D3D11 / DXGI | `D3D11CreateDevice`; `CreateDXGIFactory1` | D3D11 and DXGI are the measured primary graphics interfaces. Implement only the actually used call surface after tracing callers. |
| D3D12 | Delayed imports: `D3D12SerializeVersionedRootSignature` and ordinal 101 | D3D12 is present as a delayed dependency; this alone does not show that the game selects the DX12 renderer. |
| Steam | 12 delayed `steam_api64.dll` imports | Steam initialization, callbacks and interface acquisition need an explicit offline/runtime policy. |
| Input | DirectInput 8, four XInput ordinals, HID and SetupAPI imports | Gamepad and device enumeration are present; identify ordinal meanings before implementing compatibility functions. |
| Media Foundation | Five `MFPlat` imports and one `MFReadWrite` import | Media Foundation is part of the dependency surface; identify which media features call it. |
| Networking | 25 `WS2_32` and 13 `WINHTTP` imports | Socket and HTTP paths exist. Determine which are required for offline campaign operation before designing stubs. |
| Windows UI / COM | 64 `USER32` imports and 11 COM imports | Window, message/input and COM dependencies need caller-level classification. |

The executable exports 313 named symbols. Many are Wwise `AK` audio
symbols, but exports are not imported DLL dependencies. No XAudio2 DLL is
listed in the import tables. The actual audio initialization path therefore
remains to be established; do not assume an XAudio2 shim is the correct
backend from this census alone.

### Previously unclassified DLLs

The five DLLs labelled unknown by the census can now be described from
their imported symbol names:

| DLL | Imported symbols indicate | Remaining question |
|---|---|---|
| `CONCRT140.dll` | MSVC Concurrency Runtime concurrent-queue operations | Which engine/job-system paths use these queues, and can they map to the runtime threading model? |
| `IMM32.dll` | Input Method Manager context association and IME-window lookup | Is text/IME input needed beyond basic game controls? |
| `IPHLPAPI.DLL` | Adapter-address, adapter-info and interface-entry queries | Are these only network/device discovery or required for online features? |
| `amd_ags_x64.dll` | AMD AGS initialization, D3D11/D3D12 device hooks, UAV overlap, markers and display mode | Determine whether the game has a safe generic graphics fallback when AGS is absent. |
| `dbghelp.dll` | Image-directory lookup and symbol initialization/cleanup | Determine whether this is optional diagnostics or a startup dependency. |

These descriptions classify the observed API names; they do not establish
that every imported function is called or that each DLL is mandatory.

### Loader, relocation and exception metadata

- TLS is present, with zero callbacks and an 8-byte template.
- The relocation directory has 2,772 blocks and 970,142 entries:
  968,704 type-10 (DIR64) entries and 1,438 type-0 padding entries.
- The load-config directory is 256 bytes and contains a security cookie
  plus Guard CF check/dispatch pointers. The reported Guard CF function
  count is zero; validate the loader implications before implementing CFG.
- The exception directory contains 269,623 `RUNTIME_FUNCTION` records.
  Their ranges sum to 69,883,185 bytes, or 96.48% of the `.text` virtual
  size. The census reports no overlapping ranges, 8,002 gaps over 64 bytes,
  and a largest gap of 5,290 bytes.
- Unwind metadata reports 6,388 EH-handler functions, 3 distinct handler
  RVAs and 131,209 chained-unwind records. Chained records must not be
  treated as independent functions without further validation.
- A certificate/security directory is present (10,656 bytes); this census
  does not verify the Authenticode signature.

### Step 1 conclusions and hand-off

1. Pin this exact executable hash as the input identity for all later
   measurements. A different hash requires a fresh census and function map.
2. Build the dependency inventory around D3D11/DXGI, Steam, input,
   Media Foundation, networking, COM and the five now-classified DLLs.
3. Trace actual call sites before deciding which imports need shims,
   can be no-ops, or are irrelevant to offline gameplay.
4. Keep `.bind` out of analysis and implementation unless its role can
   be established through a lawful, non-circumventing method.
5. Treat the `.pdata` data as a function-catalog seed, not a complete
   proof of function discovery or liftability.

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
  counts, degraded mode labelling). A real-executable metadata-only
  report is now committed in `census-real-exe.json`; the Capstone
  instruction census is still pending because that run used `--no-insns`.

### Where this stands (2026-12-26)

✅ Census done and pinned build verified on device; instruction
counts measured (VEX/YMM/ZMM 19, x87 269, GS operands 136).
Remaining work is runtime/render/audio, not census. See status
block above.
