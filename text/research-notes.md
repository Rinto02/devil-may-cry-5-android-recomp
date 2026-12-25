# Devil May Cry 5 — Raw Input and Window Procedure Research

Repository: `Rinto02/devil-may-cry-5-android-recomp`
Research target: Windows x64 `DevilMayCry5.exe`
Preferred image base used in the notes: `0x140000000`

This document consolidates findings from terminal disassembly outputs discussed in the investigation and the text files already stored in this folder. It records observed behavior separately from interpretation. It does not claim that the game has been run successfully under the Android runtime.

## 1. Raw Input API inventory

| API | Observed reference count | Caller function RVA(s) |
|---|---:|---|
| RegisterRawInputDevices | 3 | `0x28024a0` (two call instructions), `0x2802900` |
| GetRegisteredRawInputDevices | 1 | `0x2802900` |
| GetRawInputDeviceList | 2 | `0x28026f3` |
| GetRawInputDeviceInfoW | 2 | `0x2801571` |
| GetRawInputData | 4 | `0x2801686`, `0x44b0837` |
| RegisterDeviceNotificationW | 2 | `0x27fd900`, `0x4399f7d` |
| UnregisterDeviceNotification | 2 | `0x27fd840`, `0x4399da0` |

Other window/message APIs observed:
- RegisterClassExW instructions: `0x2582db7`, `0x2583ce0`; callers `0x2582d10`, `0x2583c60`.
- CreateWindowExW instructions: `0x2582e9d`, `0x2583e14`; callers `0x2582d10`, `0x2583d00`.
- DefWindowProcW instructions: `0x2583056`, `0x25835c9`, `0x2583a0f`.
- GetMessageW instructions: `0x252826d`, `0x25341dc`, `0x253441e`.
- DispatchMessageW instruction: `0x252829a`.
- PeekMessageW instruction: `0x25341c2`.

The full IAT census files are `dmc5-iat-functions.json` and `dmc5-iat-refs.json`.

## 2. Raw Input data retrieval

### GetRawInputDeviceInfoW

Call sites at VA `0x1428015ea` and `0x142801612` use:
- RCX: device handle.
- RDX: `0x2000000b` (`RIDI_DEVICEINFO`).
- R8: null for the size query, then the destination buffer.
- R9: size pointer.

This is a two-stage size-query/data-fetch pattern.

### GetRawInputData

Call sites at VA `0x14280177b` and `0x1428017ac` use:
- RCX: raw input handle.
- RDX: `0x10000003` (`RID_INPUT`).
- R8: null for size query, then destination buffer.
- R9: size pointer.
- `[rsp+0x20]`: `0x18`, the RAWINPUTHEADER size.

The retrieved packet is subsequently read at offsets including `+0x1c`, `+0x1e`, `+0x24`, and `+0x28`.

A second consumer at VA `0x1444b0837` also requests `RID_INPUT` using a 24-byte header, then checks `dwType` at `[rbx]` against 1 (`RIM_TYPEKEYBOARD`) and reads keyboard packet flags at `[rbx+0x1a]`. Its surrounding symbol is Ak SpatialAudio-related; the symbol alone is not proof of the higher-level purpose of this consumer.

## 3. Raw Input device registration

Registration function VA: `0x1428024a0`.

Observed object fields:
- `rbx+0x98`: target HWND.
- `rbx+0xa0`: registration flags.

The function first calls RegisterRawInputDevices for mouse usage page 1 / usage 2 with flags 1 (`RIDEV_REMOVE`) and a null target HWND. A later call registers the same usage using flags from `[rbx+0xa0]` and HWND from `[rbx+0x98]`.

Registration-check function VA: `0x142802900`.

Observed behavior:
- Calls GetRegisteredRawInputDevices with capacity initialized to `0x20` (32) and cbSize `0x10`.
- Iterates 16-byte RAWINPUTDEVICE records.
- Checks usage page 1 and usage 2 (mouse).
- Saves record HWND at +8 to `[rsi+0x98]` and flags at +4 to `[rsi+0xa0]`.
- Builds a RAWINPUTDEVICE with usage page 1, usage 2, flags `0x2100`, and the engine window as target.

`0x2100` is the combination `RIDEV_INPUTSINK (0x0100)` and `RIDEV_DEVNOTIFY (0x2000)`.

## 4. Raw Input device enumeration

Enumeration function VA: `0x1428026c0`.

Observed behavior:
1. Calls GetRawInputDeviceList with a null list to obtain the count; R8D is `0x10`.
2. Allocates count × 16 bytes.
3. Calls GetRawInputDeviceList again to fill the list.
4. Iterates 16-byte RAWINPUTDEVICELIST records.
5. Compares `dwType` at record offset +8 with `r13d`; `r13d` is zeroed before the loop.
6. The loop therefore retains only entries whose type is zero, i.e. `RIM_TYPEMOUSE`.

RAWINPUTDEVICELIST layout used:
- offset 0: `hDevice` (8 bytes).
- offset 8: `dwType` (4 bytes).
- total record size: `0x10`.

## 5. WndProc and WM_INPUT_DEVICE_CHANGE

The window class registration function at VA `0x142582d10` places callback pointer `0x142583000` in the WNDCLASSEX structure before calling RegisterClassExW.

VA `0x142583000` is a wrapper that calls an internal helper. If that helper returns null, the wrapper forwards to DefWindowProcW; otherwise it branches to the handler body at `0x14258305d`.

At the WndProc prologue:
```asm
14258301b: mov r13d, edx ; message
14258301e: mov r12, r9   ; lParam
142583028: mov rsi, r8   ; wParam
14258302b: mov r14, rcx  ; hwnd
14258302e: call [IAT helper]
142583034: mov r15, rax
```

The handler compares the message with `0xfe`:
```asm
cmp r13d, 0xfe
ja  0x14258363e
je  0x142583615
```

The equality branch is the explicit `WM_INPUT_DEVICE_CHANGE (0x00FE)` handling path.

At VA `0x142583615`:
```asm
xor r14d, r14d
mov [rbp-0x20], r12
cmp rsi, 1
lea r8, [rbp-0x28]
mov edx, 0x13
mov rcx, r15
setne r14b
mov dword ptr [rbp-0x28], r14d
call 0x142582aa0
jmp 0x142583a02
```

Observed argument mapping:
- RCX = object in R15.
- EDX = operation code `0x13`.
- R8 = pointer to a 32-bit Boolean-like value.
- The value is zero when wParam equals 1 and one otherwise.
- The original lParam is preserved in the local at `[rbp-0x20]`.

Using the Windows Raw Input constants, wParam 1 is `GIDC_ARRIVAL`; removal is `GIDC_REMOVAL` (2). Thus the Boolean-like argument is false for arrival and true for non-arrival (including removal). The exact semantic name of that Boolean is not established.

The common exit at VA `0x142583a02` calls DefWindowProcW with the original HWND, message, wParam, and lParam. The game therefore performs its internal operation and still reaches the default window procedure.

## 6. Internal operation dispatcher at 0x142582aa0

The helper accepts RCX object, EDX operation, and R8 data pointer. It saves EDX in EBP, RCX in R15, and R8 in R14.

Direct operation cases observed:
- `0x08`: writes two float fields at object offsets +0x50 and +0x54.
- `0x0F`: sets a byte in a global indexed area to 1.
- `0x10`: sets a byte in a global indexed area to 0.
- `0x03`: if the input byte is false, calls a global helper.
- `0x06`: writes two dwords at object offsets +0x48 and +0x4c.
- `0x13`: not a direct case; it enters the generic observer-notification fallback.

Generic fallback excerpt:
```asm
142582b4c: mov rdi, [r15+0x20]
142582b50: mov rcx, rdi
142582b53: call [global]
142582b59: mov rbx, [r15+0x10]
142582b5d: mov rax, [rbx]
...
142582b80: mov rcx, [rsi+0x60] ; observer object
142582b84: mov [rsp+0x68], ebp ; operation code
142582b88: mov [rsp+0x78], r15 ; parent/object pointer
142582b8d: test rcx, rcx
142582b90: je 0x142582c1d
142582b96: mov rax, [rcx] ; vtable
142582b99: lea r8, [rsp+0x68] ; operation
142582b9e: mov r9, r14 ; Boolean pointer
142582ba1: lea rdx, [rsp+0x78] ; parent/object pointer
142582ba6: call qword ptr [rax+0x10]
```

The fallback traverses a linked observer collection and invokes a virtual method at vtable offset +0x10 on observer objects. It also checks byte flags at +0x19 on associated objects and follows links.

Conclusion supported by this path: operation `0x13` is dispatched to registered observers with the parent object and Boolean-like argument. The exact virtual implementation and exact meaning of the Boolean remain unresolved.

## 7. Observer scan output: interpretation and limitations

The file `observer_results.txt` reports:
```text
Potential writes to [register + 0x60]: 5953
Showing first 40 matches
```

This came from a raw-byte heuristic looking for an x64 instruction encoding resembling `mov [register + 0x60], register`. It scans bytes without decoding instruction boundaries. Consequently:
- The 5,953 count is a count of byte-pattern candidates, not confirmed instructions.
- The displayed first 40 are candidate locations only.
- Some disassemblies begin in the middle of another instruction; for example, apparent preceding `popfq` / `<unknown>` lines indicate that the requested start address may not be a valid instruction boundary.
- The first candidate at VA `0x1400054a1` is visibly a write to `[rbx+0x60]`, but it is in a region symbolized as an Ak SpatialAudio function and is not evidence of a game observer implementation.
- The scan does not establish which candidate, if any, implements the observer virtual method called by the operation dispatcher.

Do not use this scan alone to assign semantics to offset +0x60. The next reliable step is to identify the observer vtable target(s) and disassemble those methods from valid function/instruction boundaries, then trace the call graph and data flow from operation `0x13`.

## 8. Existing runtime shim status recorded during the investigation

Files previously inspected in the project:
- `runtime/include/dmc5rt/raw_input.h`
- `runtime/src/win32_raw_input.cpp`
- `tests/raw_input_host_test.cpp`
- `runtime/src/win32_shim.cpp`
- `runtime/src/input.cpp`
- `runtime/src/win32_window.cpp`

Capabilities recorded:
- RegisterRawInputDevices.
- GetRegisteredRawInputDevices.
- GetRawInputDeviceList.
- GetRawInputDeviceInfoW for RIDI_DEVICENAME and RIDI_DEVICEINFO.
- GetRawInputData for RID_INPUT and RID_HEADER.
- RegisterDeviceNotificationW and UnregisterDeviceNotification.
- Virtual keyboard/mouse, WM_INPUT dispatch, and a bounded queue of 256 records.
- Window message dispatch can carry arbitrary queued message IDs, including 0xFE; no special filter for WM_INPUT_DEVICE_CHANGE was observed.

Known limitations recorded:
- Virtual keyboard/mouse only; no complete HID/preparsed-data implementation. RIDI_PREPARSEDDATA is unsupported.
- Device notification handles are tracked, but WM_DEVICECHANGE broadcasts are not synthesized.
- RIDEV semantics are incomplete; physical arrival/removal, full identity, wheel/horizontal wheel, and complex registration behavior are incomplete.
- Device list is static (one virtual mouse and one virtual keyboard).
- The Raw Input implementation did not synthesize WM_INPUT_DEVICE_CHANGE notifications for RIDEV_DEVNOTIFY registrations.
- No Android frontend integration or actual DMC5 startup/call-path verification was established.

Important distinction:
- `RegisterDeviceNotificationW` / `WM_DEVICECHANGE` is a separate notification mechanism.
- Raw Input `RIDEV_DEVNOTIFY` / `WM_INPUT_DEVICE_CHANGE` is the mechanism explicitly used by the game's mouse registration path.

## 9. Relevant constants and structures

| Name | Value / layout |
|---|---|
| WM_INPUT_DEVICE_CHANGE | `0x00FE` |
| GIDC_ARRIVAL | `1` |
| GIDC_REMOVAL | `2` |
| RIM_TYPEMOUSE | `0` |
| RIM_TYPEKEYBOARD | `1` |
| RIDI_DEVICEINFO | `0x2000000B` |
| RID_INPUT | `0x10000003` |
| RIDEV_REMOVE | `0x0001` |
| RIDEV_INPUTSINK | `0x0100` |
| RIDEV_DEVNOTIFY | `0x2000` |
| RAWINPUTHEADER size | `0x18` |
| RAWINPUTDEVICELIST size | `0x10` |
| RAWINPUTDEVICELIST.hDevice | offset 0, 8 bytes |
| RAWINPUTDEVICELIST.dwType | offset 8, 4 bytes |

## 10. Terminal commands used / referenced

The following commands were used or provided during the investigation. They are included to make the research reproducible.

WndProc wrapper and handler:
```sh
objdump -d -Mintel --start-address=0x142582d10 --stop-address=0x142583a31 DevilMayCry5.exe
```

Internal operation dispatcher:
```sh
objdump -d -Mintel --start-address=0x142582aa0 --stop-address=0x142582c20 DevilMayCry5.exe
```

Observer candidate scan:
```sh
python scan_observer.py > observer_results.txt
wc -c observer_results.txt
```

The observer scan script is heuristic and its candidate count must not be treated as decoded instruction count. The full terminal outputs retained in this repository remain the primary raw evidence; this file is a structured research summary of the findings discussed in chat.

## 11. Verification status and open questions

Established from disassembly:
- The game registers mouse Raw Input with flags `0x2100`.
- The game explicitly handles WM_INPUT_DEVICE_CHANGE.
- The handler converts wParam into a Boolean-like value and dispatches operation `0x13`.
- Operation `0x13` follows the generic observer notification path.
- The original message is passed to DefWindowProcW after the internal handling path.

Not established:
- The exact semantic meaning/name of the Boolean passed to operation `0x13`.
- The concrete observer virtual method implementation(s) and their effects.
- Whether the game requires an initial arrival notification for a statically present virtual device.
- Whether the existing Android runtime shim can reach game startup or satisfy the complete input path.
- Whether any observed path executes at runtime; disassembly and static call references are not runtime proof.

No runtime source files are changed by this research document.
