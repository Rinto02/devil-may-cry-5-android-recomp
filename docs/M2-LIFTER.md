# M2 — lifter + runtime (started 2026-12-23)

Route: pcrecomp lift64 (MIT) x86-64 -> C -> clang ARM64, Frostpunk
recomp as x86-64/DX11 reference. Generated code from the player's own
exe only, never committed; census JSON (M1) pins the exact build first.

Done in this batch (host-proven, device unproven):
- GuestCtx: GPR order pinned, XMM regs, bounds-checked guest read/write,
  eflags sub helper, bump heap for VirtualAlloc shim.
- Shim registry: register/find/count; core kernel32 shims real
  (tick/QPC/QPF/thread+process id/Sleep/VirtualAlloc+Free).
  Unbound import = nullptr, caller must log name and stop.
- DX11: present accounting; Vulkan device/swapchain at M4.
- Host test: synthetic lifted function (pcrecomp style) sum+store,
  OOB rejection, QPC/VirtualAlloc shims, present count.

Census received 2026-12-23 (M1 GO conditional, build pinned, 553 imports).
Batch 2: YMM helpers (AVX gate still open — prepared, not proven),
eflags add/logic, guest stack push/pop, lifted-fn RVA dispatch table,
CRT memcpy/memmove/memset/strlen/strcmp, real sync shims
(event/semaphore/SRW/critical-section via host mutex+CV),
GetSystemTimeAsFileTime, heap alloc. Host test covers all.
Boot/FPS: not proven, no claim.

## Real executable gate (2026-12-24)

The pinned executable has now had an independent GNU objdump linear-sweep
scan. Results and limitations are recorded in
[`M2-REAL-EXE-ANALYSIS.md`](M2-REAL-EXE-ANALYSIS.md). This scan is diagnostic,
not a replacement for the Capstone census or function-scoped analysis.

**M2 remains HOLD.** pcrecomp is the selected candidate, but its x64 lifter
explicitly leaves x87/MMX as TODO and the inspected SSE mnemonic whitelist
does not include VEX forms. The executable scan found x87 and VEX mnemonics;
their exact function-scoped occurrence must be measured before lifting. The
indirect-call and GS/TEB surfaces also need runtime validation. No whole-image
lift, generated game build, Android boot, or gameplay is claimed.

## Step 2 — import/runtime coverage audit (2026-12-25)

Input: the pinned executable metadata report
[`census-real-exe.json`](../census-real-exe.json), SHA-256
`1ba17bb03b4666be03e42fe04f214bea23898765a2d37934da73b045320ac6d5`.

### Static import inventory versus current shim registry

The report contains 539 ordinary imports from 35 DLLs and 14 delayed
imports from 2 DLLs (553 symbol entries across 37 DLLs). Comparing the
case-insensitive DLL + symbol pairs against the registrations in
`runtime/src/win32_shim.cpp` gives:

| Result | Count |
|---|---:|
| Import entries in the pinned report | 553 |
| Exact DLL + symbol pairs currently registered | 30 |
| Import entries without an exact registered pair | 523 |
| Shim registrations (including aliases not in this import list) | 41 |

The 30 exact matches are 26 `KERNEL32.dll` symbols, 3
`VCRUNTIME140.dll` symbols (`memcpy`, `memmove`, `memset`) and
`strcmp` from `api-ms-win-crt-string-l1-1-0.dll`. This is a name
comparison against source registrations, not a call-site count. It does
not prove that any matching import is called, that an unmatched import
is required, or that the current handler implements the full Windows
semantics.

### Runtime implementation evidence

- `runtime/src/guest.cpp` stores handlers in a string-keyed registry and
  exposes `find_shim(dll, name)`. The inspected runtime has no PE import
  descriptor/IAT resolver that binds the pinned executable's import
  address slots to these handlers.
- `runtime/src/win32_shim.cpp` registers a limited kernel32 and CRT
  subset. The remaining 523 imported symbol pairs have no exact
  registration in this source file.
- D3D11/DXGI are present in the import table (one symbol each), but
  `runtime/src/dx11_vulkan.cpp` only records initialization/present
  counts; it does not create a Vulkan device or implement the D3D11 API.
- The 12 delayed Steam imports have no Steam shim registrations.
- Input imports include DirectInput, HID, SetupAPI and XInput. The current
  `runtime/src/input.cpp` returns an empty `PadState`; it does not
  implement those imported interfaces.
- Six Media Foundation imports and 38 networking imports are present.
  No corresponding Media Foundation, WinHTTP or Winsock implementation
  was found in the inspected runtime sources.
- No XAudio2 DLL appears in the import tables. `runtime/src/audio.cpp`
  reports that AAudio is not opened and `audio_init()` returns false.
  This does not identify the executable's actual Wwise/audio call path.
- The imports also include COM, USER32, AMD AGS, CONCRT, IMM32, IPHLPAPI
  and DbgHelp. Their presence alone does not establish whether they are
  reached during offline campaign startup or gameplay.

### Step 2 status: partial; caller tracing remains open

This audit establishes the current static import-to-registry coverage and
the runtime implementation gaps. It does **not** trace executable
instructions to IAT slots. The current census report contains no import
thunk RVAs or code cross-references, and the inspected runtime has no
import binder. Therefore no import can yet be classified as definitely
required, optional, startup-only or safely stub-able for offline gameplay.

Next evidence required:

1. Extend the local metadata tooling to report import/IAT slot RVAs and
   references from `.text`, while continuing to exclude `.bind`.
2. Run that analysis against the player's exact pinned executable and
   record caller RVAs/counts without sharing executable bytes.
3. Resolve indirect calls and follow the relevant initialization paths;
   a raw IAT reference is still not proof of a reachable runtime call.
4. Validate candidate optional/offline paths with function-scoped tests
   before adding or changing shims.

Do not add 523 placeholder shims from the import list. Do not claim that
the 30 name matches are operationally validated. Step 2 is not complete
until caller-level evidence and offline-path validation exist.
