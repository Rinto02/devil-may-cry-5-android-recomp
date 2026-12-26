# M1 Census Report — Devil May Cry 5 (2026-12-23)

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

Verdict: **GO (conditional)** — exact build pinned, import surface manageable, DX11 path present. AVX gate still open: this census variant has no instruction census, so AVX/FMA presence is **unproven**, not absent.

## Exact build
- `DevilMayCry5.exe` size 136,837,096 bytes
- SHA-256 `1ba17bb03b4666be03e42fe04f214bea23898765a2d37934da73b045320ac6d5` (manifest matches census)
- PE32+ x86-64, Windows GUI, image base `0x140000000`, entry RVA `0x4492134`

## Sections
| Section | Virtual size | Perm | Entropy |
|---|---|---|---|
| .text | 72,430,823 | r-x | 6.23 |
| .rdata | 11,245,584 | r-- | 6.20 |
| .data | 49,724,224 | rw- | 4.73 |
| .pdata | 3,235,476 | r-- | 7.06 |
| _RDATA | 54,064 | r-- | 6.70 |
| .rsrc | 217,456 | r-- | 5.63 |
| .reloc | 1,962,460 | r-- | 5.45 |
| .bind | 234,056 | r-x | 7.96 |

`.bind` executable + high entropy = Steam stub/protector section. Main `.text` entropy 6.23 is normal compiled code, not packed. If the stub blocks execution, stop and report — no DRM bypass.

## Imports (553 total, 34 DLLs)
KERNEL32 121, MSVCP140 94, USER32 64, CRT math 42, CRT string 27, WS2_32 25, CRT runtime 21, VCRUNTIME140 18, amd_ags_x64 15, CRT stdio 15, WINHTTP 13, CRT convert 12, ole32 9, CONCRT140 7, MFPlat 5, HID 5, SETUPAPI 5, XINPUT1_3 4, ADVAPI32 4, CRT utility 4, dbghelp 3, SHELL32 3, IPHLPAPI 3, WINMM 2, IMM32 2, CRT time 2, OLEAUT32 2, d3d11 1, dxgi 1, DINPUT8 1, MFReadWrite 1, GDI32 1, CRT heap 5, CRT filesystem 1, CRT locale 1.

Delay imports: `steam_api64.dll` (12, own copy, offline honest), `d3d12.dll` (2 — DX11 forced, unused).

APIs detected: Direct3D 11, Direct3D 12, DXGI, XInput, DirectInput, Steam API, AMD AGS.

## Gates
- Build pin: **PASS** (size+SHA match manifest)
- DX11 path: **PASS** (d3d11+dxgi imports, DX12 delay-only)
- Import surface: **PASS** (553, shim-sized; MSVCP140/CRT biggest batch)
- Packing: **PASS with note** (.text normal; .bind stub only)
- AVX/FMA/cpuid: **OPEN** — no instruction census in this data; lifter AVX layer decision waits for capstone census or first lift failure
- Function count/EH surface: **OPEN** — .pdata present (3.2 MB, good function-boundary source), count not in this data

## Next
M2 lift on pinned build; AVX gate closes at first lift/cpuid-site check. Generated code from user's own copy only, never in repo.

### Gate update (2026-12-26)

The OPEN items below are closed: instruction census measured
(VEX/YMM/ZMM 19, x87 269, GS 136, indirect calls 31,061) and the
function catalog is 178,664 functions, lifted and compiled 179/179.
Current gate is Wwise audio init. See status block above.
