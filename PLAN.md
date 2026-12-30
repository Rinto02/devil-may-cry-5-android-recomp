# DMC5 PC → Android: Complete Execution Plan

**Document purpose:** the working, end-to-end plan from the current repository state to a tested Android build that can attempt to start the player's own Devil May Cry 5 installation.

**Reality check (2026-12-30): the game BOOTS with a real picture** on
the owner's REDMI Turbo 4 Pro (Adreno 825) with a user-picked custom
Turnip driver — shader prewarm 3,650, presents 5,040, draw 44,145,
audible sound, save created, input and fullscreen working; advanced
to presents 7,080 / shader 4,071 / draw 122,878 before a crash before
the main menu (guard bypass `605ccef` (supersedes `ab44a6a`) awaiting device proof).
That is D4 complete + first real game frame; **D5 title/main menu,
D6 gameplay and FPS remain ⬜**. Current status:
[docs/STATUS.md](docs/STATUS.md). No date is promised.

No game executable, game assets, generated game code, shader cache, Steam credentials, or signing key may be committed. All executable analysis and code generation remain local to the player's legally owned copy. Do not unpack, patch, defeat, or bypass protection. If the clean-room workflow cannot analyze or execute the required code without circumvention, stop and document the blocker.

---

## 1. Definition of done

The project is not "booted" merely because CMake builds or an APK installs. Use these evidence levels:

| Level | Meaning | Required evidence |
|---|---|---|
| D0 | Host runtime builds | CI build + all host tests pass |
| D1 | Android shell launches | APK installs and opens on target phone; logcat startup log |
| D2 | Generated entry stub runs | ARM64 generated test entry executes and logs; no game code |
| D3 | Graphics path works | Vulkan device/surface/swapchain created; clear + present loop; screenshot + log |
| D4 | DMC5 process initialization begins | pinned-build entry/initialization path reaches a documented checkpoint; log with RVA |
| D5 | DMC5 title screen | actual title-screen screenshot + log; no fabricated/static screenshot |
| D6 | Gameplay | actual controllable gameplay; screenshot/video + log |
| D7 | Stability | at least 10 minutes of repeatable gameplay, frame-time/temperature/memory logs |
| D8 | Release candidate | save/load, audio, touch/gamepad, lifecycle, thermal and clean-install tests pass |

Every report must name the highest level actually demonstrated. Never call D1/D2 "game boot". D5 is the first title-screen boot milestone. 60 FPS is not a prerequisite for first boot.

## 2. Current repository baseline

Verified from the current `main` branch files:

- `README.md` status (2026-12-30): game boots with picture/sound/save/
  input/fullscreen on device via custom Turnip; main menu/gameplay/FPS
  unproven.
- `PLAN.md` execution status below is the evidence record; Gate B PASS.
- `docs/M2-REAL-EXE-ANALYSIS.md` / `docs/M2-LIFTER.md` are the dated
  M2 record; their HOLD claims are superseded by Gate B PASS.
- `runtime/` is the hand-written Win32/COM/CRT shim surface (553/553
  imports registered), device-proven through entry, global ctors,
  window, pak load and D3D11 setup.
- `android/` shell is device-proven running the game (Termux-built
  library loaded in the APK, custom Turnip driver picker, immersive
  fullscreen, touch/gamepad overlay).
- `.github/workflows/build.yml` (the only workflow) builds and tests
  the runtime and DXVK bridge, and the one APK (stable signing via
  secrets).
- D3D11/DXGI COM bridge to DXVK-native is device-proven end to end:
  real game draw/Present/picture (2026-12-30, custom Turnip; the stock
  Adreno 825 driver fails 17 HDR pipeline compiles and renders black).
- XAudio2/Wwise path is device-proven to audible sound (2026-12-29).
- Input is device-proven: touch overlay + physical gamepad through a
  DirectInput gamepad device (A=confirm after the X A B Y order fix),
  Raw Input keyboard/mouse.

### Pinned executable identity

Use only the exact build represented by the following metadata. If the local executable hash differs, stop and rerun the census before using any RVA/function map.

- File: `DevilMayCry5.exe`
- Size: 136,837,096 bytes
- SHA-256: `1ba17bb03b4666be03e42fe04f214bea23898765a2d37934da73b045320ac6d5`
- Format: PE32+ AMD64
- Image base: `0x140000000`
- Entry RVA: `0x4492134`
- Ordinary imports: 539; delayed imports: 14
- Exception directory: 269,623 RUNTIME_FUNCTION records before chained/malformed filtering
- `.bind` is executable and high entropy; it remains excluded from analysis pending a clean explanation. Do not unpack or bypass it.

---

## Execution status (evidence ticks, updated 2026-12-30)

2026-12-30 (device, REDMI Turbo 4 Pro / Adreno 825, custom Turnip):

- ✅ **Game BOOTS with real picture**: ATTENTION save dialog rendered,
  presents=5040 shader=3650 (prewarm done) draw=44145,
  `bb_pixel nonzero=921600/921600`; screenshot in `README.md`.
  Root of the earlier black screen: stock Adreno 825 driver fails 17
  HDR (`B10G11R11_UFLOAT`) pipeline compiles (-13); the custom Turnip
  loader (`6db08e2`, libadrenotools, user-picked driver zip) fixed it.
- ✅ Audible sound (2026-12-29), save data created on device
  (`data000.bin` 12.9 MB), touch + physical gamepad input (DirectInput
  gamepad `d0a1779`; A=confirm order fix `c6a0c1d`), immersive
  fullscreen/notch/nav-hide (`21821d6`, owner-confirmed).
- ✅ Advanced past the save dialog: presents=7080 shader=4071
  draw=122878 (menu asset load started), then sig11
  `rip=0x1424c7a6e rax=0` before the main menu. Repeat-guard bypass
  `605ccef` pushed (fresh-only guard, repeats execute except menu caller); device proof ⬜. Honest label: bypass, not root fix.
- ⬜ D5 title/main menu, D6 gameplay, FPS/heat, in-APK Prepare
  (lift/compile on phone), save load round-trip proof.

2026-12-29 (device): real graphics draw + audible sound, screen black
(stock driver, above); DXVK config batches exhausted 17→17→17 pipeline
fails; audit → Turnip loader decision.

2026-12-28:

- ✅ Device: shader=70, clear=50, input_layout=4, Present=20 (fake COM,
  no picture). Then loading stall, `draw=0`.
- ✅ Host/CI: COM bridge against real DXVK (float-argument register fix);
  APK loads a Termux-built library (`tools/build_app_lib.sh`); VMA cache
  fix; `link_entry.sh` rebuilds runtime objects when a header changes;
  one workflow, one APK.
- ⬜ Device: rerun after the stall/audio/memory fixes, APK probe, game
  inside the APK, first draw and picture.

Older entries below are a dated record.

Tick rule: ✅ only with a command/test/CI artifact; ⬜ = not done or
blocked, blocker named. No placeholder success.

Phase A — baseline freeze:
- ✅ Clean checkout recorded (`ce1242e`, status empty) — `docs/ENGINEERING-LOG.md`
- ✅ `tools/check_clean_tree.py` pass (66 tracked files; nothing deleted)
- ✅ Census + IAT report tests pass with Capstone 5.0.7
- ✅ CMake runtime build + host/window/input/Raw Input tests pass locally
- ✅ CI agrees (run `51741345231`, then `51742003927` with new tests)
- ✅ Gate A PASS — evidence level **D0** only

Phase B — M1/M2 qualification:
- ✅ Import classification matrix (`tools/import_matrix.py`,
  `docs/import-matrix.json`, test in CI): 553 imports, all referenced,
  59 exact pairs implemented, 494 referenced-not-implemented
- ✅ Synthetic lift differential test (`tests/lift_differential_test.cpp`, CI)
- ✅ pcrecomp candidate recorded (MIT, rev `8988811`, not vendored)
- ✅ Pinned-exe census re-run + SHA match — owner Termux output
  identical to `census-real-exe.json` (SHA `1ba17bb0…ac6d5`, 553
  imports, no diff); instruction counts via objdump below ✅
- ✅ Real .text function lift/compile/differential — synthetic
  equivalents, `tests/lift_phaseb_differential_test.cpp` 46/46:
  RVA `0x29bc` wide-string duplicate tail (alloc/copy/free paths),
  RVA `0x1030` selector/GetProcAddress/indirect-call mock,
  RVA `0x27fd840` Raw Input cleanup order, RVA `0x2802900`
  raw-input scan + register + TLS gs:[0x58] static-init guard tail
  (whole function, ret 0x2802abd). No game assembly/code in repo.
  pcrecomp executed on owner phone 2026-12-25 (below) ✅
- ✅ Lift automation pipeline prepared (`tools/lift_pipeline.sh`,
  `tools/lift_summary.py`, CI mock test): owner-local pcrecomp
  rev `8988811`, SHA fail-fast, objdump VEX/x87/GS counts, summary
  only — generated code stays on device
- ✅ Instruction counts (owner Termux objdump linear sweep, upper bound):
  VEX/YMM/ZMM **19** (tiny — AVX not mandatory in bulk code), x87 **269**,
  GS operands **136**, lock-prefixed 114737, indirect calls 31061.
  Function-scoped x87/VEX/GS/EH attribution still ⬜
- ✅ Staged lift pipeline (`tools/lift_pipeline.sh`): disasm64 catalog
  (`-o/--funcs-txt`, flags verified rev `8988811`) → chunked
  `lift64_cpu.py PE funcs.txt out.c ADDR...`, 1000 funcs/chunk,
  10 chunks/run, 600s/chunk timeout, RAM/temp log-only (no guard, owner order), resume
  skips finished chunks, summary TODO/unresolved/chunks. Mock test CI.
- ✅ **Whole-image lift COMPLETE (owner phone, 2026-12-25):**
  catalog **178,664** functions, chunks **179/179**, generated files
  179, **TODO 956**, **unresolved 0**, stop_reason `complete`
  (WORKERS=8 parallel, no guard). Generated code stays on phone.
  TODO 956 = lifter gaps to classify at compile time, not zero-risk.
- ✅ Compile-integration script (`tools/compile_generated.sh`, mock
  test CI): parallel ARM64 compile of generated chunks on Termux,
  resume skips compiled, error-kind + TODO-kind counts,
  `compile-summary.json` only sent back.
- ✅ **Whole-image compile COMPLETE (owner phone, 2026-12-25):**
  chunks **179/179 compiled, 0 failed** (guest-TEB gs: patch,
  -O0), TODO **478** triaged: div/idiv 128-bit numerator kinds
  dominate + pmulld xmm; error_kinds empty, stop `complete`.
- ✅ Link+entry checkpoint script (`tools/link_entry.sh`, mock CI):
  link objects to shared lib, defined/undefined census, entry-RVA
  `0x4492134` symbol discovery, dlopen checkpoint, optional
  `ENTRY_CALL=1` guarded call, TODO macro/kind probe,
  `link-summary.json` only.
- ✅ **Entry EXECUTED (owner phone, 2026-12-25):** link rc=0,
  dlopen ok, entry `L_000144492134` called, dispatch #0 target
  `0x144494c50` unresolved. Identified: RVA `0x4494c50` is a `.text`
  CRT helper (IAT refs: GetCurrentProcessId/GetSystemTimeAsFileTime/
  GetCurrentThreadId/QueryPerformanceCounter) — not `.bind`, not an
  import thunk; disasm64 catalog excluded it as a .pdata chained
  chunk. D4 checkpoint reached (init begins, first dispatch logged);
  D4 not complete — init path not yet through.
- ✅ Supplement lift (`tools/supplement_lift.sh`): scans generated C
  literal dispatch targets, diffs defined `L_<va>`, lifts+compiles
  missing (pdata sizes), iterates until missing=0 / stagnation /
  MAX_ROUNDS=16 (owner run: 1827->652->406 in 3 rounds, closure
  needs more), stale-C completeness check, final rescan, exact
  `L_000144494c50` defined flag. Mock CI (7-round chain).
- ✅ Dispatch resolution via registered dlopen self-handle
  (`recomp_set_self_handle`, dladdr own-handle + RTLD_DEFAULT
  fallbacks, hex-case variants, cache, unresolved diagnostics):
  owner run had image_map ok bound_shims=525 yet dispatch #0
  `0x144494c50` UNRESOLVED via RTLD_DEFAULT on bionic; harness now
  probes that symbol handle-vs-default. Device rerun ⬜
- ✅ Image mapping + import binding (`tools/gen_image_map.c`,
  `tools/gen_import_adapter.cpp`): PE sections mapped at preferred
  base (delta=0) or relocated, IAT/delay-IAT slots overwritten with
  synthetic dispatch VAs routed to the shim registry
  (`find_shim`), entry sentinel return. Synthetic-PE mock CI:
  image_map ok, bound_shims=1, import call, entry returned.
  Real-device deeper trace ⬜
- ⬜ Caller-path tracing (`path_class` still unknown for all imports)
- ✅ **Gate B PASS (2026-12-25):** representative+whole-image lift
  compiles ARM64 (179/179, 0 failed), differential 46/46, required
  semantics known (VEX 19/x87 269/GS 136; TODO 478 = div/idiv/pmulld
  helper gaps, explicit not silent), unresolved 0/explicit, no
  protection bypass used or needed. PASS = lifter qualification
  only; D4 checkpoint reached (entry executed, first dispatch),
  D4 complete/title (D5) still ⬜.
- ✅ TODO helpers host-implemented+tested (2026-12-25, device proof
  ⬜): div/idiv 128-bit + pmulld postprocess existed since b53e1e8
  but its div/idiv matcher never fired on real chunks (lifter
  per-line /* VA: ... */ comments between the three emitted lines;
  proven div128=0 on realistic lifter output vs pcrecomp rev
  8988811). Fixed matcher; added narrow 8/16/32 div/idiv #DE
  guards (lifter emitted them guard-less: div0/overflow was C UB)
  and pmulld memory form (strict op_str address parse, rdxm;
  absolute/gs: stay TODO). Synthetic test compiles+runs semantics
  + #DE aborts. Device: no re-lift; rerun compile_generated.sh
  (only changed chunks lose stamp/recompile), expect postprocess
  div128~257 idiv128~158 pmulld+pmulld_mem~8, then link/entry.
  TODO count drop on device still ⬜ until that run.

Phases C–I prep (owner order 2026-12-25: all steps except lift testing,
parallel; prep only, gates unchanged):
- ✅ Phase C shell source: Gradle Android app `dev.rinto02.dmc5recomp`,
  lifecycle/touch/gamepad/key forwarding, honest status overlay; CI
  `android-apk` job builds debug APK artifact.
  ✅ **D1 device proof (2026-12-25):** owner installed shell APK on
  REDMI Turbo 4 Pro (Adreno 825), screenshots show diagnostic overlay.
- ✅ Phase D synthetic loader: RVA registry/dispatch, unresolved honest
  error + checkpoint (`gen_loader`, host test). Real generated code ⬜.
- ✅ Phase E prep: Vulkan clear/present loop in shell + host-tested
  swapchain choosers/accounting (`vulkan_clear`).
  ✅ **D3 device proof (2026-12-25):** owner screenshots, random clear
  colors changing, `presents=1200/1380/1860 dropped=0 recreations=1
  2620x1215 on Adreno (TM) 825`. Clear/present only, no game code.
  D3D11→Vulkan real ⬜.
- ✅ Phase F batch 1: +63 exact import pairs (122/553 implemented,
  431 missing), 197-check host test.
- ✅ Phase F batch 2: USER32 remaining 35 + MSVCP140 iostream 92
  (249/553 implemented; MSVCP140 left: 2 ctype::id data symbols),
  73-check host test (`shim_batch2`).
- ✅ Phase F batch 3: +200 exact pairs (**449/553 implemented, 104
  missing**) — KERNEL32 file/module/thread/wait-multiple/duplicate/
  version/locale/conversion, CRT math 40 + heap + stdio printf/scanf
  core + runtime initterm/atexit/exit, VCRUNTIME strings, CONCRT
  concurrent_queue, OLE/SHELL/ADVAPI/XInput/dbghelp, DXGI
  CreateDXGIFactory1 + D3D11CreateDevice COM objects (factory/adapter/
  swapchain/device/context vtables, Present accounting; resource
  creation E_NOTIMPL until Vulkan backend). 104-check host test
  (`shim_batch3`). Remaining: WS2_32 25, amd_ags 15, WINHTTP 13,
  steam_api64 12, kernel32 process/toolhelp 7, VCRUNTIME EH/setjmp 7,
  ole32/HID/SETUPAPI/IPHLPAPI/MFPlat/d3d12/MSVCP id data symbols.
- ✅ Phase F batch 4: remaining 104 registered (**553/553 exact
  pairs, 0 missing**) — WS2_32 real POSIX sockets (loopback tested),
  WinHTTP/Steam offline honest failure, AMD AGS failure codes,
  kernel32 process/toolhelp self snapshot, VCRUNTIME EH/setjmp/
  longjmp, HID/SetupAPI/IPHLPAPI/MF/DInput/D3D12/OLE honest errors,
  OLEAUT32 BSTR, MSVCP ctype id. 75-check host test (`shim_batch4`).
  Registered != semantics-validated for every path; caller tracing
  and device proof still ⬜.
- ✅ Lift pipeline parallel: WORKERS=8 (xargs -P) chunk lift, resume
  skips finished chunks, progress rate func/min + ETA log, MAX_CHUNKS
  default all; mock test proves max concurrency >= 2.
- ✅ Phase G prep: audio ring + atomic private save (host test).
  2026-12-27: AAudio stream, save bundle import/export UI, remap +
  touch buttons host/CI ✅; audible/in-game proof ⬜ (below).
- ⬜ Phase H title / Phase I gameplay: boot/picture/save/input proven
  2026-12-30 (above); title/main menu and gameplay still ⬜.

Entry/init on device (2026-12-26, owner Termux reruns, whole-category
batches, CI green each; detail in `docs/ENGINEERING-LOG.md`):

- ✅ MSVCP/locale/argv/network/WinHTTP categories; ordinal import
  binding fixed (every ordinal import was unbound); Steam presence
  detected, real DLL entry never executed, honest offline shims.
- ✅ Global constructors: `_initterm` had silently skipped every
  lifted `.CRT$XC*` ctor; fixed — `initterm called=2183
  unresolved=0`, dispatch #5,485 → millions.
- ✅ Auto-closure: missing indirect/mid-function targets lift locally
  in Termux and rerun in one command (`AUTO_CLOSURE_ROUNDS=200`);
  defined up to 181,678. Each round restarts the game; lifted
  functions persist, game state does not.
- ✅ Window 1922x1114; full game files tracked on phone; pak
  (33,451,416,458 bytes) + patches through `patch_008` read;
  overlapped async IO; `dmc5config.ini` DX11 config read.
- ✅ D3D11/DXGI: device (level `0xb000`), QI family, frame latency,
  GetParent/adapter/output, **swapchain**, backbuffer GetBuffer
  1920x1080 format 28, backbuffer RTV; `rtv=30 dsv=128 buffer=114
  texture=12 view=797 state=30 create_fail=0`.
- ✅ Takedown-risk cleanup: game-derived disassembly/address maps
  purged from tree and history; stripped metadata re-added; clean
  tree checks block re-adding them.
- ✅ **Wwise Term gate passed** (guard `c70ea32`, device 2026-12-27:
  `wwise_term_guard count=1`, run continued past the old Term fault).
  Wwise sink init still never attempted; audible audio ⬜.
- ✅ Shader creation (`shader=33`, bytes 91924), input layout (4),
  clear (33), **first Present (`presents=3`)** — device 2026-12-28,
  dispatch 50.79M, timeout in `Sleep`, `create_fail=0`.
- ⬜ Draw (`draw=0`), OM/viewport/IA set (all 0 in that run), real
  D3D11→Vulkan rendering, first frame, audible audio, title D5, save,
  gameplay D6, APK Prepare integration, touch/HUD, FPS/heat.

2026-12-27 (device + host/CI, dxvk-test branch):

- ✅ Device: pre-closure lift all .pdata starts (defined=364214
  missing=0); GetDisplayModeList stride heap corruption root-fixed;
  clean shutdown exit 0 diagnosed (no COM failure); **Steam gate
  passed** (local/offline shim, app 601150, `steam_init ret=1
  local_offline=1`, interfaces known=1); pump flows (`get=1248
  dispatch=1248 paint=1`), pak + patch_001–008 opened; DXVK triangle
  PASS standalone on device.
- ⏳ Device gate unchanged: Wwise Term fault (`fault_addr=0x0
  rip=0x1427feb6b`, `rtv_bb=1 shader=0 presents=0`). Paint-loop
  regeneration root-fixed host-side; `wwise_gate` log line added.
- ✅ Host/CI: Step 4 COM bridge to DXVK incl. context slots 3–147
  (mock-backend test); APK Prepare scaffolding (SAF folder pick, exe
  size/SHA pinned validation, cache-key/stale verdict, manifest);
  save CRC bundle export/import with backup-before-overwrite +
  fsync-atomic writes; AAudio output stream (pause/resume/underrun
  counted, device-change reopen); input remap + touch layout/buttons
  + axis sanitize; Raw Input virtual HID gamepad + Android
  device-arrival frontend (transition-only); shell sets DXVK host
  window + private saves/prepare dirs; CI release APK build with
  conditional stable signing (unsigned honestly if secrets absent).
- ⬜ Device-only: Wwise completion, shader creation, first Present,
  game frame, audible audio, title D5, in-game save/load, gameplay
  D6, stability D7, FPS/heat, in-APK lift/compile to
  `libdmc5gen.so`, final HUD design. Caller-path tracing and
  function-scoped x87/VEX/GS attribution need the player's exe
  locally (⬜, not host-fakeable).

## 3. Work sequence and gates

Work in order. A failed gate blocks downstream implementation; do not hide a blocker by adding broad placeholder stubs.

### Phase A — Freeze the baseline and make host tests reproducible

**Goal:** make every later change measurable.

1. Start from a clean checkout of `main`; record commit SHA and `git status --short`.
2. Read `README.md`, `PLAN.md`, `docs/ARCHITECTURE.md`, `docs/CENSUS.md`, `docs/M2-LIFTER.md`, and `docs/M2-REAL-EXE-ANALYSIS.md`.
3. Run the exact CI commands locally where the host environment permits:
   - `python3 tools/check_clean_tree.py`
   - `python3 tests/test_census.py` (install Capstone only in the development environment if required)
   - configure/build `runtime/` with CMake
   - compile and run host, window, input, and Raw Input tests using the commands in `.github/workflows/build.yml`.
4. Save command output and toolchain versions in a dated engineering log. Do not commit personal paths or secrets.
5. Fix only reproducible failures; do not refactor unrelated code.

**Gate A passes when:** clean-tree check, census tests, runtime build, and all host tests pass on a clean checkout and CI agrees.

### Phase B — Complete M1/M2 real-executable qualification

**Goal:** prove that a legally usable subset of this exact executable can be discovered, lifted, compiled, linked, and executed correctly.

1. Re-run `tools/census.py` against the local executable and compare SHA-256 before/after. Use Capstone for the instruction census. Keep the executable local.
2. Generate the IAT reference report. Extend tooling only as needed to include import slot RVAs, referencing instruction RVAs, containing .pdata ranges, and instruction bytes/operands locally. Share only metadata and non-proprietary summaries.
3. Reconcile the census with the existing IAT reports. Classify each imported API as:
   - referenced by code / not referenced in scanned code;
   - initialization path / optional feature / online-only / unknown;
   - implemented / partially implemented / absent in runtime.
   A reference is not proof of reachability. Trace caller paths before deciding an API is optional.
4. Evaluate the selected pcrecomp revision in an isolated scratch checkout. Record exact revision and license. Do not vendor it until the compatibility gate passes.
5. Recover a function catalog from PE metadata and .pdata. Validate range boundaries, chained unwind entries, thunks, jump tables, exports, Guard CF metadata, and indirect branch targets. Exclude `.bind`.
6. Select a small set of ordinary .text functions:
   - integer leaf function;
   - function with flags and conditional branches;
   - function with guest memory loads/stores;
   - function with calls;
   - function touching GS/TEB or TLS only after a TEB test harness exists;
   - x87/VEX function only after implementing and testing the required semantics.
7. For each selected function: lift → inspect generated C → compile for host → run differential tests against the original function on the player's machine. Compare return values, memory writes, flags, and edge cases. Record unsupported instructions and unresolved calls.
8. Measure x87, MMX, SSE, VEX/AVX, EVEX, FMA, BMI, atomics, CPUID/RDTSC, GS/TEB, exception and indirect-call usage by recovered function, not by linear-sweep totals.
9. Build the generated-code dispatch and import binding prototype. Test that a generated call reaches the correct shim and that an unknown import fails loudly with DLL + symbol + caller RVA.
10. Decide explicitly whether pcrecomp can be adapted safely or whether the project needs a smaller custom lifter. Do not attempt a whole-image lift until the gate is green.

**Gate B passes when:** at least a representative function set compiles and passes differential tests; required instruction semantics are known; unresolved function/import handling is explicit; no required code path depends on bypassing protection.

**Stop condition:** if a required path is protected/obfuscated and cannot be handled without circumvention, or the lifter cannot correctly represent required instructions/indirect control flow, stop and report. Do not quietly skip functions.

### Phase C — Build the Android shell and device lifecycle

**Goal:** get a real Android process, surface, input frontend, and diagnostics running without game code.

1. Choose and document the Android entry model. Prefer NativeActivity only if the native event/lifecycle requirements fit; otherwise use a small Java/Kotlin Activity with JNI. Keep one clear owner for the Android lifecycle and native runtime.
2. Add Android Gradle project files, manifest, CMake toolchain integration, package/application ID, minimum/target SDK, ARM64 ABI, app label, icon, and debug build variant. Do not add release signing keys to the repository.
3. Implement lifecycle handling: create/destroy native window, pause/resume, focus changes, configuration changes, surface recreation, low-memory callback, and process shutdown.
4. Add a native logging bridge to Android logcat. Each log line should include subsystem, severity, and where useful the game RVA or API name. Add a diagnostic export that excludes game content and credentials.
5. Add a basic screen with a visible runtime status and a controlled test pattern. This is a shell test, not a game screen.
6. Implement Android touch events and Android game-controller events. Normalize coordinates, pointer IDs, key codes, button state, analog axes, dead zones, orientation and focus loss.
7. Connect frontend events to existing platform-neutral runtime calls:
   - keys → `input_post_key`;
   - pointer motion → `input_post_pointer`;
   - mouse buttons → `input_post_mouse_button`;
   - controller state → the runtime pad-state path once implemented.
8. When the frontend's virtual keyboard/mouse devices become available or unavailable, call `raw_input_set_device_present(type, present)`. Do so on actual frontend device lifecycle transitions, not every frame. Confirm `WM_INPUT_DEVICE_CHANGE` uses arrival/removal values and the virtual device handle expected by the game.
9. Test duplicate attach/detach, focus loss while a button is held, activity pause/resume, screen rotation, USB/Bluetooth controller reconnect, and surface recreation.
10. Build and install the APK on the target Adreno 825 phone. Capture app version, Android version, ABI, Vulkan capability, logcat and a screenshot.

**Gate C passes when:** APK installs, launches, survives lifecycle changes, produces logs, draws its test pattern, and touch/controller events are observable in host/runtime tests and on-device diagnostics. No DMC5 boot claim.

### Phase D — Real ARM64 runtime and generated-code loader

**Goal:** execute a synthetic generated function on Android before loading any DMC5 function.

1. Configure CMake for Android ARM64 using the installed NDK. Build the same runtime sources for host and Android; keep platform-specific code behind narrow interfaces.
2. Add a generated-code test target with a known ARM64-compatible function. Confirm ABI, alignment, stack usage, register preservation, calling convention and exception policy.
3. Implement the local generation pipeline:
   - verify executable hash;
   - run catalog/lifter;
   - emit generated C and dispatch metadata into a local ignored directory;
   - compile generated C in bounded translation units;
   - link with runtime and generated entry table.
4. Implement the import binder using the pinned PE import descriptors/IAT. Resolve DLL + name/ordinal to registered shims. Log every unresolved symbol and stop at first required unresolved import. Support delay-load behavior only after observing the real path.
5. Add explicit module base/relocation handling. Verify guest image addresses and host pointers are not confused.
6. Implement guest memory mapping/allocation and bounds policy. Validate relocation, read-only/read-write/executable permissions and alignment.
7. Implement thread-local guest state (TEB/GS model), thread startup, synchronization, thread exit and exception boundaries. Test with multiple native threads.
8. Add startup checkpoints around loader, TLS, CRT, static constructors, import resolution and entry dispatch. Every checkpoint should identify the exact RVA/API and elapsed time.
9. Run generated test functions on device, compare their outputs to host differential tests, and test repeated launches.

**Gate D passes when:** an Android ARM64 APK loads and runs the synthetic generated module, resolves test imports, logs deterministic checkpoints, and passes the same tests as host. This is D2 only.

### Phase E — Implement graphics path: D3D11/DXGI → Vulkan

**Goal:** render a real clear/present frame through the runtime on the target GPU.

1. Confirm the pinned executable's actual renderer selection path and force/use D3D11 only through documented game configuration or supported selection. Do not assume delayed D3D12 imports are irrelevant until caller paths are traced.
2. Inventory the D3D11/DXGI interfaces and methods actually reached by initialization. Build a call-surface matrix with interface, method, arguments, ownership/refcount behavior, expected format, and tests.
3. Implement Vulkan instance/device/queue selection, physical-device feature checks, Android surface, swapchain, image views, synchronization, resize/recreate, acquire/present and teardown.
4. Validate Vulkan support on target device and record driver/version. Keep system driver and Turnip A/B as separate measured configurations; do not assume one is better.
5. Implement only the D3D11/DXGI methods required by the first-frame path, with COM-style object lifetime and HRESULT/error handling. Do not return success for unimplemented operations.
6. Implement resource translation for buffers, textures, views, render targets, depth/stencil, samplers, raster/blend/depth state and command submission as required by observed calls.
7. Build shader translation pipeline for the game's DXBC shaders to SPIR-V. Determine a lawful, reproducible translator and licensing; translate on the player's device or in their local build environment. Cache by source hash + translator version + GPU/driver key. Cache stays private and is never committed.
8. Test format compatibility, multisampling, depth formats, render-target transitions, barriers, descriptor/resource lifetime and shader compile failures.
9. Add a deterministic test scene/clear color. Verify present count, frame time, validation-layer output where available, and screenshot.
10. Add resize, pause/resume, background/foreground and device-lost handling.

**Gate E passes when:** a real Vulkan-backed D3D11 clear/present loop works on the target phone for 10 minutes without validation errors, device loss, or unbounded memory growth. This is D3, not a game frame.

### Phase F — Fill the runtime surface by observed call paths

**Goal:** implement the minimum Win32/CRT/engine APIs required to reach DMC5 initialization, rather than attempting to emulate all Windows.

For each API, record: import DLL/name/ordinal, callsite RVA, caller function RVA, arguments, return/error behavior, state side effects, implementation, and test.

1. Loader and CRT: image loading, relocations, import binding, process/thread startup, TLS, static initialization, heap, virtual memory, file descriptors/handles, environment, command line, locale and required CRT functions.
2. Kernel/threading: thread creation/join, events, semaphores, critical sections, SRW locks, condition variables, TLS/FLS, atomics, waits, timers, QPC/QPF, sleep and thread priority behavior.
3. USER32/window: class/window creation sequence, message queue semantics, WndProc dispatch, focus/activation, sizing, DPI, cursor, keyboard/mouse, raw input and device notifications. Validate actual messages expected by the game.
4. Registry/config: implement only keys/values actually read during offline startup; provide deterministic defaults and correct types.
5. File system: map game install files read-only, user saves/cache/config to app-private storage, case sensitivity policy, path normalization, file sharing/locking and async I/O as required.
6. COM: implement activation/interface behavior only for interfaces proven on the startup path; preserve reference counts and HRESULTs.
7. DirectInput/XInput/HID/SetupAPI: map Android controllers to the observed game API path. Avoid returning a phantom device if the frontend cannot supply it.
8. Networking/Steam: trace reachability. Support offline campaign honestly. Do not fake online connectivity, achievements, cloud saves or authentication. Optional online features may be explicitly unavailable.
9. Media Foundation/audio: determine actual startup path from callers. The import census alone does not establish whether audio uses XAudio2, Wwise, Media Foundation or another path.
10. AMD AGS and diagnostics: determine whether missing vendor APIs have safe fallback behavior. Never claim a no-op is safe without testing the caller.
11. Add tests for every shim group and a strict unresolved-import report.

**Gate F passes when:** the pinned executable's required offline startup imports are bound and tested; unknown imports are either proven unreachable/optional or implemented with evidence. No bulk placeholder shim table.

### Phase G — Audio, saves, input and game configuration

**Goal:** make the game usable after graphics and initialization work.

1. Trace the actual audio engine path from executable callers and exports. Do not assume XAudio2 because an earlier architecture sketch mentions it.
2. Implement Android audio output with AAudio or another supported low-latency API. Handle sample rate, channel layout, buffer sizing, underruns, pause/resume and device changes.
3. Implement save/config path redirection into app-private storage. Preserve expected directory layout and file semantics. Add explicit user-initiated export/import; never silently upload saves.
4. Force/select the D3D11 path only if the pinned build supports it and tests prove it is selected. Record the exact configuration change.
5. Implement controller mapping and touch layout. Initial mapping from architecture notes: Y melee, X shoot, B jump, A evade, RB lock-on, RT Devil Trigger, LB Breaker, LT Exceed, d-pad styles. Validate in-game and allow remapping.
6. Support keyboard/mouse if useful for diagnostics, but prioritize touch and Android gamepads.
7. Add suspend/resume save safety and crash-safe writes.
8. Test audio, controls and saves independently before gameplay.

**Gate G passes when:** audio starts/stops cleanly, saves survive process death, and every required control can be exercised on device.

### Phase H — First DMC5 startup and title screen

**Goal:** reach the real game title screen from the player's own pinned install.

1. Generate only the first reachable dependency closure needed for startup; do not compile the entire image blindly.
2. Confirm every generated function has a catalog identity and every indirect target used by the startup closure is resolved.
3. Run the game initialization with checkpoint logging and a strict timeout/watchdog. Log last successful RVA, import, thread and exception.
4. Fix one blocker at a time: loader/relocation → CRT/TLS → imports → engine init → window/input → graphics/shaders → audio.
5. Capture crash tombstones, native backtrace, guest RVA, import name and relevant state. Avoid logging secrets or file contents.
6. Once initialization reaches the title screen, repeat cold starts and warm starts. Confirm title screen is rendered by the game, not a placeholder.
7. Test menu navigation, input focus, resolution/orientation and shader cache persistence.

**Gate H passes when:** title screen appears in a fresh launch at least three times on the target phone, with screenshot and matching logs. This is D5.

### Phase I — Gameplay, performance and release hardening

1. Start the prologue and verify scene rendering, character animation, camera, lighting, effects and audio.
2. Verify the first combat encounter; log missing APIs/shaders and GPU faults.
3. Stabilize at a 30 FPS cap first. Record frame-time percentiles, GPU/CPU load, memory, battery drain and skin/device temperature over 10 minutes.
4. Fix correctness before optimization: rendering, animation timing, input latency, audio sync and save safety.
5. Optimize only measured bottlenecks: shader compile/cache, pipeline/resource churn, CPU translation output, dispatch overhead, memory copies, synchronization and Vulkan barriers.
6. Test thermal throttling and long sessions. Passive cooling means sustained cap-30 is a more meaningful first target than short peak-60.
7. Try cap-60 only after cap-30 stability. Report average and 1% low frame times; do not report only peak FPS.
8. Test clean install, update install, storage full, permission denial, background/foreground, rotation, controller reconnect, save export/import and crash recovery.
9. Build release APK with stable signing material from GitHub Actions secrets only. Never commit a keystore or passwords.
10. Publish only with a clear status label and exact tested device/OS/driver/build hash.

**Gate I passes when:** 10 minutes of repeatable first-combat gameplay at stable cap-30, correct controls/audio/save, and no crash/GPU hang. D8 release criteria remain separate.

---

## 4. Suggested 8-week engineering schedule

This schedule is a prioritization plan, not a promise that DMC5 will boot in eight weeks. If a gate fails, stop the schedule and resolve it before advancing.

| Week | Primary work | Expected evidence at week end |
|---|---|---|
| 1 | Baseline tests; finish census/IAT references; pcrecomp dry-run on small functions | reproducible baseline, function-scoped lift report, explicit M2 decision |
| 2 | Differential tests; lifter gaps; import binder design; generated dispatch prototype | representative functions compile and match reference behavior, or documented kill/blocker |
| 3 | Android project + Activity/NativeActivity decision; lifecycle; logcat; ARM64 runtime build | APK launches and displays runtime test screen |
| 4 | Touch/gamepad frontend; Raw Input lifecycle callbacks; generated synthetic module on device | input/lifecycle tests and D2 evidence |
| 5 | Vulkan surface/device/swapchain; clear/present loop | D3 screenshot + logs on target phone |
| 6 | D3D11/DXGI first required interfaces; shader translation spike; loader/CRT startup closure | measured graphics/API progress, not yet assumed game boot |
| 7 | Import/Win32/threading/TLS closure; local generated startup subset | startup reaches a reproducible later checkpoint or blocker is isolated |
| 8 | Integrate startup path; diagnose first executable entry; repeat tests | D4/D5 only if real evidence supports it; otherwise a prioritized blocker report |

Likely total timeline from current skeleton, assuming one developer and reuse of suitable open-source components: title screen may take 2–4 months; first playable mission 4–9 months; broad stability 9–18 months. Mandatory unsupported AVX2/x87 or difficult EH/indirect-call behavior can add months or force a redesign. A first frame may take weeks after M2, and a first game frame is much later than a Vulkan clear/present.

---

## 5. Weekly operating procedure

At the start of each work session:

1. `git status --short`; confirm branch and latest commit.
2. Read the current phase's checklist and unresolved blockers.
3. Choose one small, testable task with a named output.
4. Make the smallest code change that addresses it.
5. Run the narrow test first, then the complete host test suite.
6. For Android changes, build/install/run on the target device and save logcat + screenshot.
7. Update this document only when evidence changes; mark items DONE only with a command/test/device artifact.
8. Commit source, tests and metadata notes only. Run `tools/check_clean_tree.py`.
9. End with a report: files changed, commands/results, device evidence, remaining blockers, next exact task.

Every failure record should include exact command, exit code, relevant error output, environment/tool versions, last successful checkpoint, and whether the issue is reproducible.

## 6. Required evidence and artifacts

Keep these as text/metadata in the repository where safe:

- pinned build metadata and SHA-256 (no executable bytes);
- census JSON and function/import reference metadata;
- lifter revision, license, TODO counts, function catalog and differential-test summaries;
- import-to-shim matrix with caller RVAs and reachability confidence;
- host test and CI logs or concise verbatim excerpts;
- Android build configuration and dependency/license inventory;
- device model, Android version, ABI, Vulkan driver/version and available memory;
- APK version/hash (APK itself only if repository release policy explicitly allows it);
- logcat excerpts, crash backtraces and screenshots demonstrating each D-level;
- performance CSV: frame times, temperature, memory and power observations;
- known limitations and exact reproduction steps.

Never store executable bytes, generated game source, proprietary shader bytecode/cache, saves, account credentials, Steam Guard codes, private signing keys, or personal absolute paths.

## 7. Kill criteria and stop/report rules

Stop and report plainly if:

1. A required code path cannot be analyzed or run without defeating DRM/protection or bypassing access controls.
2. The pinned executable hash changes and the census/function map has not been regenerated.
3. Function discovery cannot close indirect calls/jump tables or exception funclets required by startup.
4. Required x87/VEX/AVX/atomic/GS semantics cannot be implemented and differentially validated.
5. SEH/C++ EH or TLS/TEB behavior cannot be made correct across generated guest frames.
6. The first real graphics frame cannot be reached after a focused M2–M4 implementation batch and logs do not identify a tractable cause.
7. The target GPU repeatedly hangs at cap-30 after controlled driver A/B tests.
8. A proposed stub would silently claim success while required semantics are unknown.

Do not change the goal to emulation/JIT without an explicit project decision. Do not claim "playable", "booted", or an FPS number without device evidence.

## 8. Immediate next task

See "Next steps, in order" in [docs/STATUS.md](docs/STATUS.md):
Termux game rerun, APK probe, then the game inside the APK.

Keep milestones distinct: shell clear/present is not a game frame; D3D11
setup is not rendering; Gate B is not boot.
