# M2 — lifter + runtime (started 2026-12-23)

## Status update (2026-12-27)

Device-proven so far (owner phone, REDMI Turbo 4 Pro / Adreno 825):

- ✅ Whole-image lift **179/179 chunks, 178,664 functions, TODO 956,
  unresolved 0**; ARM64 compile **179/179**; **Gate B PASS** (lifter
  qualified — not a boot claim). Pre-closure lift of all .pdata starts:
  defined **364,214**, missing **0**.
- ✅ Entry/init: global constructors (`_initterm called=2183
  unresolved=0`), window, pak + patches through `patch_008` read,
  `dmc5config.ini` DX11 config, D3D11 device/swapchain/backbuffer RTV
  (`rtv_bb=1`). GetDisplayModeList 28-byte-stride heap corruption
  root-fixed. Message pump flows (`get=1248 dispatch=1248 paint=1`).
- ✅ Steam gate passed (2026-12-27): honest local/offline shim from the
  player's own copy (real `steam_api64.dll` exports read only, never
  executed/bundled), app id 601150, `steam_init ret=1 local_offline=1`,
  no online features, no network error.
- ✅ Android shell D1/D3 (Vulkan clear/present, shell only — **not** a
  game frame); DXVK triangle test PASS on device (standalone, not game
  rendering).

Host/CI-proven, device proof ⬜:

- ✅ Step 4 COM bridge to DXVK (opt-in `DMC5RT_DXVK=1`): guest COM
  wrappers forward to real DXVK D3D11/DXGI — factory/adapter/output/
  swapchain/device/child + context slots 3–147, WCHAR desc override,
  mock-backend host test. Game shader/Present through it ⬜.
- ✅ APK Prepare scaffolding: SAF game-folder pick, exe size/SHA-256
  pinned-build validation, cache-key/stale detection for
  `libdmc5gen.so`, save export/import bundle (CRC, backup-before-
  overwrite), AAudio output stream, touch buttons + remap, Raw Input
  device-arrival frontend. In-APK lift/compile stage and audible
  audio ⬜; folder validation is not a boot claim.

Current gate — ⏳ **Wwise audio init/Term**: Term destructors run with
the audio-device object never created (`fault_addr=0x0
rip=0x1427feb6b`, `term_field68=0`, no WASAPI/XAudio2 attempt yet;
XAudio2_9 LoadLibrary already succeeds). `shader=0 presents=0`.

Still remaining — ⬜ (device-only unless named):

- ⬜ Wwise init completion / WASAPI-XAudio2 device creation, audible
  audio output.
- ⬜ Shader creation, first Present, real game frame through DXVK,
  title screen (D5), save/load in game, gameplay (D6), stability
  (D7), FPS/heat. No boot/title/frame/FPS claim until device proof.
- ⬜ In-APK Prepare lift/compile producing `libdmc5gen.so` (Termux
  pipeline is the proven path today), final touch/HUD design.

Sections below are the dated record at the time of writing; where a
status claim below conflicts with the block above, the block above
is current. Nothing below was deleted.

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

## Step 3 — virtual USER32 window/message layer (2026-12-25)

The runtime now has a deliberately limited virtual-window layer rather than
placeholder registrations for every USER32 import:

- RegisterClassExW stores the guest WndProc VA and class instance.
- CreateWindowExW allocates monotonically increasing virtual HWND values;
  no host HWND or Android native window is exposed as a guest handle.
- DestroyWindow, ShowWindow, IsWindow, IsWindowVisible,
  GetWindowLong[Ptr]W, SetWindowLong[Ptr]W, GetWindowRect,
  GetClientRect, and SetWindowPos operate on virtual window state.
- PostMessageW / PostThreadMessageW feed a synchronized queue.
  PeekMessageW, blocking GetMessageW, TranslateMessage,
  DispatchMessageW, SendMessageW, PostQuitMessage, and
  DefWindowProcW provide the initial message-loop path.
- DispatchMessageW resolves the class WndProc VA against GuestCtx::image_base
  and invokes a registered lifted function by RVA. The WndProc receives
  hwnd, message, wParam, and lParam in the Win64 argument registers.

This is a host-side virtual model only. It does not create an Android
surface, translate Android touch/key events into Win32 messages, implement
all USER32 APIs, or reproduce every Windows message lifecycle detail.
PostThreadMessageW currently uses one process-wide queue rather than
per-thread queues. TranslateMessage is a no-op success path, and
DefWindowProcW currently returns zero. Window class atoms, ANSI APIs,
atom-based class lookup, menu/dialog behavior, hooks, raw input, and
device notifications remain unimplemented. CreateWindowExW currently
supports registered class-name strings and does not yet synthesize the
full WM_NCCREATE / WM_CREATE creation sequence.

A synthetic host test covers class registration, virtual handle creation,
message post/peek/get, WndProc dispatch, synchronous send, visibility,
geometry, quit messages, and destruction. CI is configured to build and
run this test. Until that CI run passes, this implementation is not
considered build-verified. Android integration and game startup remain
unverified.


## Step 5 — census-backed USER32 Raw Input (2026-12-25)

The pinned executable's IAT reference report identifies these USER32 callsites:

| Import | IAT instruction references | Attributed functions |
|---|---:|---:|
| `RegisterRawInputDevices` | 3 | 2 |
| `GetRegisteredRawInputDevices` | 1 | 1 |
| `GetRawInputDeviceList` | 2 | 1 |
| `GetRawInputDeviceInfoW` | 2 | 1 |
| `GetRawInputData` | 4 | 2 |
| `RegisterDeviceNotificationW` | 2 | 2 |
| `UnregisterDeviceNotification` | 2 | 2 |

The counts are from a locally generated IAT map (untracked, see
`docs/IAT-FUNCTION-MAP.md`); attribution is by containing
`.pdata` function range and is not a semantic proof that each call executes.

The runtime now registers all seven imports. It models virtual keyboard and
mouse devices, Win64 RAWINPUTDEVICE/RAWINPUTDEVICELIST layouts, registered
device enumeration, RIDI_DEVICENAME and RIDI_DEVICEINFO, RID_INPUT and
RID_HEADER retrieval, and opaque device-notification registration handles.
Platform keyboard and pointer injection now also creates RAWINPUT records and
queues WM_INPUT for matching Generic Desktop keyboard/mouse registrations.
Raw records are bounded to the most recent 256 events.

This is a host-side compatibility model, not a Windows HID stack. The
virtual device list is fixed to one keyboard and one mouse; HID collections,
preparsed data, physical device identity, device arrival/removal broadcasts,
full RIDEV flag semantics, wheel/horizontal-wheel details, and per-device
multiple-registration edge cases are not implemented. Device notification
handles are tracked, but no WM_DEVICECHANGE broadcasts are synthesized.
Android frontend integration and actual executable call-path behavior remain
unverified.

## Step 4 — platform input injection boundary (2026-12-25)

The native runtime now exposes a platform-neutral input seam for the future
Android/JNI frontend:

- `input_set_pad_state`, `pad_state`, and `input_clear` provide a
  mutex-protected gamepad/touch-control snapshot.
- `input_post_key` injects Win32 key-down/key-up messages.
- `input_post_pointer` injects client-coordinate mouse movement.
- `input_post_mouse_button` injects left/right/middle button transitions.
- These APIs enqueue into the same virtual USER32 message queue consumed by
  PeekMessageW/GetMessageW/DispatchMessageW. Nonzero HWNDs are validated;
  HWND zero targets the thread/process message queue.

This is the runtime-facing contract only. The repository still has no Android
Activity, NativeActivity, JNI glue, touch overlay, or gamepad event source, so
Android MotionEvent/KeyEvent/GameController events are not yet connected.
Coordinate scaling, pointer capture, multi-touch gestures, controller
hot-plug, and device-specific mapping remain open. The new host test exercises
the input snapshot and key/pointer/button message encoding; it does not prove
Android device integration or gameplay input.

## Phase A/B execution (2026-12-25, PLAN.md)

Gate A PASS at D0: clean checkout `ce1242e`, clean-tree OK (66 files,
`text/` notes kept per owner instruction, nothing deleted), census +
IAT tests OK with Capstone 5.0.7, CMake runtime build OK, host /
window / input / Raw Input tests OK locally and CI run `51741345231`
green. Full commands/results: `docs/ENGINEERING-LOG.md`.

Phase B partial (metadata only): `tools/import_matrix.py` +
`docs/import-matrix.json` + `tests/test_import_matrix.py` — 553
imports, all referenced (9,054 instruction refs), 59 exact pairs
implemented, 494 referenced-not-implemented, path class unknown
until caller tracing. Synthetic lift differential
(`tests/lift_differential_test.cpp`) passes; it validates the lift
contract, not pcrecomp. pcrecomp `sp00nznet/pcrecomp` MIT rev
`8988811` recorded, not vendored, not executed this session.

**M2 remains HOLD.** Gate B still needs owner-local evidence:
pinned-exe census re-run + SHA match, one real function
lift/compile/differential, function-scoped x87/VEX/GS/EH counts,
caller-path tracing. No boot/FPS claim.

## Phase B real-function differential (2026-12-25, owner Termux)

Owner supplied objdump ranges from the pinned exe (SHA match ✅,
census rerun identical, `--no-insns`). Assembly stays owner-local;
only synthetic semantic equivalents + RVA/hash records enter the repo.
`tests/lift_phaseb_differential_test.cpp`: **46/46 PASS** locally, CI-wired.

- RVA `0x29bc` tail (ret `0x2a28`, int3 pad): wide-string duplicate —
  scan, `LocalAlloc(0x40, 2*(len+1))`, copy count `len+1`, copy
  HRESULT<0 → `LocalFree` + null, alloc fail → null. 18/18.
- RVA `0x1030–0x110c` complete: selector 0/1/other, `GetProcAddress`
  (IAT `0x45151a8`), indirect calls, globals `0x7f39350+`, memset
  `0x9a0` fallthrough; faithful quirk kept (results zeroed unless
  first non-null and second null). Mock harness 10/10.
- RVA `0x27fd840` complete (tail jmp `0x27fd8f4`): Raw Input cleanup —
  Enter/LeaveCriticalSection around remove, `UnregisterDeviceNotification`
  (IAT `0x45159a8`) conditional + nulling, vtable+0x10 conditional,
  subobject destructor order. 4/4.
- RVA `0x2802900` whole function (ret `0x2802abd`, owner tail range):
  `GetRegisteredRawInputDevices` (IAT `0x45159d0`) scan usagePage 1 /
  usage 2, `RegisterRawInputDevices` (IAT `0x45159c8`) mouse flags
  `0x2100`, then TLS `gs:[0x58]` array[index]+4 epoch vs static-init
  guard (guard>epoch init-once, guard==-1 already-done), lock-xadd
  counter pair={old+1}, insert, out vcall+0x20 setne(out!=&local),
  conditional free, cookie check. Core 6/6 + tail 8/8.

**M2 remains HOLD.** Still ⬜: instruction census (x87/VEX/GS/EH
function-scoped), pcrecomp execution, caller-path
tracing. Gate B not passed; Phase C not started. No boot/FPS claim.

### Gate update (2026-12-26)

**Gate B PASS** (2026-12-25) supersedes every "M2 remains HOLD"
below: whole-image lift/compile 179/179, differential 46/46, entry
executing on device past 13.19M dispatches. Current gate is Wwise
audio init. See status block above.
