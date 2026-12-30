# Engineering log

## 2026-12-25 — PLAN.md Phase A (baseline freeze) + Phase B (partial)

Baseline: `main` at `ce1242eede7e88929d6b42659ecadf8599ffb36e`, clean
checkout, `git status --short` empty. No repository file deleted; the
manually uploaded `text/` notes stay (owner instruction 2026-12-25).

Toolchain (local host): Python 3.12.3, CMake 3.28.3, g++ 13.3.0,
Capstone 5.0.7 (venv; CI installs Capstone the same way).

Exact CI commands run locally, all exit 0:

- `python3 tools/check_clean_tree.py` → `clean-tree check OK (66 tracked files)`
- `python3 tests/test_census.py` (with Capstone) → `census test OK`
  (without Capstone it degrades to a byte scan and still passes; the
  Capstone run is the evidence-grade one)
- `python3 tests/test_iat_function_report.py` → `IAT function report test OK`
- `cmake -S runtime -B build -DCMAKE_BUILD_TYPE=Release` +
  `cmake --build build` → `libdmc5rt.a` built
- host/window/input/raw-input tests (CI compile lines) → all OK:
  `[m2-host-test] … OK`, `[user32-host-test] … OK`,
  `[input-host-test] … OK`, `[raw-input-host-test] … OK`

CI agrees: run `51741345231` on `ce1242e` success.

**Gate A: PASS. Evidence level D0** (host runtime builds + host tests).
No Android shell, no generated game code, no boot claim.

### Phase B progress (metadata-only, exe stays local to the owner)

- `tools/import_matrix.py` reconciles `census-real-exe.json` +
  `docs/iat-function-map.json` + `register_shim` literals into
  `docs/import-matrix.json`, tested by `tests/test_import_matrix.py`:
  553 imports, all 553 IAT slots referenced in scanned code
  (9,054 instruction references, 149 slots without function
  attribution), **59 exact DLL+symbol pairs implemented** in runtime
  sources (up from 30 in the earlier audit; window + Raw Input
  registrations landed since), 494 referenced-but-not-implemented,
  72 registered pairs total. `path_class` stays `unknown` for every
  import: reference ≠ reachable, registered ≠ semantics-validated.
- `tests/lift_differential_test.cpp`: synthetic hand-lifted-style
  functions (clamp-add with OF/branch/stack-arg/memory store, memory
  sum with flags) differentially checked against reference semantics,
  including INT64 overflow edges. Passes locally; wired into CI.
  This validates the lift contract, **not** pcrecomp output.
- pcrecomp candidate recorded: `sp00nznet/pcrecomp`, MIT, revision
  `89888118925aaf919d39023e52a468648fd66921` (scratch checkout only,
  not vendored). Its code was **not executed** in this session
  (execution-risk check on the fetched tree); the real-function
  lift/compile/differential still needs the owner's local exe plus
  approval to run the lifter.

**Gate B: HOLD** (unchanged). Missing evidence, in order:
1. Owner-local Capstone census re-run on the pinned exe + SHA-256
   match confirmation (metadata JSON only leaves the device).
2. One real .text function lift → compile → differential on the
   owner's machine; unsupported-instruction list from that function.
3. Function-scoped x87/VEX/GS/EH measurement (not linear sweep).
4. Caller-path tracing to move imports out of `path_class=unknown`.

Next exact task: item 1+2 above (owner-local), then M2 GO/HOLD
re-decision in `docs/M2-LIFTER.md`. Do not start the Android shell
(Phase C) before Gate B evidence exists.

### D1/D3 device proof + Phase F batch 2 (2026-12-25)

Owner device screenshots (REDMI Turbo 4 Pro, Adreno 825): shell diagnostic
overlay, random Vulkan clear colors changing between shots,
`presents=1200/1380/1860 dropped=0 recreations=1 2620x1215 on
Adreno (TM) 825`.

- ✅ **D1** Android shell launches on target phone.
- ✅ **D3** Vulkan clear + present loop on target phone (clear only,
  no game code, not a game frame, not boot).
- ✅ Phase F batch 2: USER32 remaining 35 (cursor/clip/props/focus/
  capture/hooks/SendInput/display/rect/key state) + MSVCP140 iostream
  92 (streambuf get/put areas, ios state/width/precision/flags,
  istream get/extract, _Lockit, ctype; host-side per-object state, MSVC
  layout not guessed). Import matrix **249/553 implemented, 304
  missing**. 73-check host test; full host suite + clean-tree +
  import-matrix tests pass locally.
- ⬜ Next gate: owner Termux lift pipeline run (Gate B), then
  KERNEL32/WS2_32/math shim batches and real D3D11→Vulkan.

### Lift pipeline guard-stop fix (2026-12-25)

Owner run: catalog_functions=178664, chunks_done=0, chunks_total=1
(wrong), generated=0 — stopped before first lift chunk. Root cause:
`total_chunks` was counted inside the lift loop, so a guard `break` on
chunk 1 reported total=1. Fixed: total computed up front
(ceil(178664/1000)=179), guard logs MemAvailable MB + max thermal zone
every check (`logs/guard.log`), summary carries `stop_reason`
(guard_ram/guard_thermal/lift_fail/max_chunks_reached/complete) +
`chunk_size`, guard/lift-fail exits 3 after writing summary, resume
unchanged (finished chunks skipped). Mock test covers guard-stop
(total stays 3, rc=3, reason logged) + resume + complete.

### Lift pipeline guard removed (2026-12-25)

Owner order "Guard e uthai dao": RAM/thermal guard removed entirely
from `tools/lift_pipeline.sh` after SoC zone48 67C tripped the 40C
battery threshold. `log_status()` records MemAvailable + max thermal
zone to `logs/status.log` only and never stops; `stop_reason` is now
lift_fail/max_chunks_reached/complete. Mock test: absurd MIN_FREE_MB
no longer stops (2/3 chunks, rc=0). Nothing deleted.

### Phase F batch 3 + parallel lift (2026-12-25)

Owner lift rate ~100 func/~3min sequential too slow: pipeline now
WORKERS=8 parallel chunk lift (xargs -P, per-chunk log/.fail marker,
sibling chunks continue on failure), resume skips finished chunks,
progress lines carry rate func/min + ETA, MAX_CHUNKS default all
(no more 10-chunk enter spam). Mock test records max concurrency >= 2.
Pushed first (`42e5415`) so owner can pull while shims continue.

Shim batch 3: +200 exact import pairs, **449/553 implemented, 104
missing**. KERNEL32: file APIs over guest-root sandbox
($DMC5RT_GUEST_ROOT, drive/.. clamped), FindFirst/Next, INI profile,
LoadLibrary/GetProcAddress (pseudo host addrs dispatch to shims),
CreateThread (registered guest fn, exit code, waitable handle),
WaitForMultipleObjectsEx, DuplicateHandle, thread/process affinity +
priority, version/locale/timezone/system-info, UTF-8 conversions,
FormatMessage, RtlCaptureContext, RaiseException -> GuestException,
ExitProcess -> GuestExit. CRT: math 40 (host libm, xmm0/xmm1), heap
malloc/calloc/realloc/free + LocalAlloc, stdio fopen/fread/fwrite +
__stdio_common_vsprintf/vswprintf/vfprintf/vswscanf core, runtime
initterm/atexit/exit/abort/strerror. VCRUNTIME string search, CONCRT
concurrent_queue FIFO, OLE CoTaskMem/GUID/init, SHELL folder/argv,
ADVAPI user name + honest registry-not-found, XInput disconnected,
dbghelp PE directory parse, HID GUID, MFStartup/Shutdown.
DXGI/D3D11 COM prep: CreateDXGIFactory1 + D3D11CreateDevice create
guest-memory factory/adapter/swapchain/device/context objects with
real vtable slot layout dispatching through guest-fn registry;
QueryInterface/AddRef/Release, EnumAdapters (one Adreno 825 adapter),
GetDesc1, CreateSwapChain, Present -> present accounting, GetDesc/
ResizeBuffers, GetFeatureLevel/GetImmediateContext; CreateBuffer and
other resource creation return E_NOTIMPL honestly until the Vulkan
backend lands. MSVCP140 ctype::id data symbols still unbound (data
import binding needs the loader). 104-check host test; full host
suite + clean-tree + import-matrix + lift mock pass locally.

## 2026-12-25 compile complete + Gate B PASS + link checkpoint
Owner phone compile-summary: 179/179 chunks compiled, 0 failed,
TODO 478 (div/idiv true-bit-numerator kinds dominate, pmulld xmm),
error_kinds empty. Gate B PASS as lifter qualification (criteria:
compiles, differential 46/46, semantics known/explicit TODO,
unresolved explicit, no bypass) — not boot/title. TODO div/idiv
helpers not yet patched: macro definition + kind counts are probed
by tools/link_entry.sh first, patch follows from that evidence
(guessing expansion semantics would risk wrong arithmetic).
link_entry.sh: shared-lib link of all objects, defined/undefined
census (top undefined = import-binding work list), entry RVA
0x4492134 symbol discovery, dlopen checkpoint, ENTRY_CALL=1
optional timeout-guarded call with zeroed cpu buffer. Mock CI.

## 2026-12-25 entry executed + supplement/image/import binding
Owner phone: compile 179/179 -fPIC, link rc=0, dlopen ok, entry
L_000144492134 called, dispatch #0 -> 0x144494c50 unresolved.
RVA 0x4494c50 = .text CRT helper (function_rva in IAT refs, calls
GetCurrentProcessId/GetSystemTimeAsFileTime/GetCurrentThreadId/
QueryPerformanceCounter), excluded from catalog as .pdata chained
chunk; not .bind/import thunk. D4 checkpoint reached, not complete.
Fixes: supplement_lift.sh (dispatch-target scan -> lift+compile
missing, 3 rounds), gen_image_map.c (section map at preferred base
or relocated, IAT synthetic VAs), gen_import_adapter.cpp (shim
registry dispatch, GuestCtx conversion), entry sentinel return,
runtime shim sources linked into libdmc5gen.so. Mocks: synthetic PE
image+import+entry-return, supplement scan/lift/compile. Next owner
run: supplement, then ENTRY_CALL=1 EXE=... link_entry; deeper trace
is the next evidence.

## 2026-12-25 supplement compile + dlopen __android_log_print fix
Owner phone: supplement scan missing=1175, supp-0000/0001 compile
FAIL; link rc=0 but dlopen fail 'cannot locate symbol
__android_log_print'. Root causes: supplement compile lacked the
pcrecomp header include dirs compile_generated.sh adds (generated C
includes cpu64.h by bare name), and Termux clang defines
__ANDROID__ so runtime log.cpp needs -llog at link. Fixes:
supplement reuses compile_generated includes/flags/stamp, compiles
via .tmp (no partial .o skip), round>1 chunk prefix, prints compile
log tails and writes supp-summary.json with error_kinds/log_tails
even on failure; link_entry tries -llog combos first with host
fallthrough, summary gains link_extra_libs/link_log_tail; empty
include-dir guard in both compile scripts. Mocks: cpu64.h include,
broken-header fail summary, link fallthrough. Device rerun pending.

## 2026-12-25 supplement closure rounds + dispatch self-handle
Owner phone rerun: supplement missing 1827 -> 652 -> 406 after
3 rounds (defined 180491, supp_objects 4, missing_remain); link
rc=0, image_map ok base=0x140000000 delta=0 imports=553
bound_shims=525, dlopen ok, entry called, dispatch #0 target
0x144494c50 still UNRESOLVED. Root causes: (1) hard 3-round cap
before closure; (2) stale supp-0000/0001 C from the earlier 1175
set satisfied the lift skip check for the shifted 1827 list, so
652 targets were not lifted that round; (3) dispatch resolved via
dlsym(RTLD_DEFAULT), which bionic does not reliably search for
dlopened libraries (entry itself was found via the handle).
Fixes: MAX_ROUNDS=16 with stagnation stop + final rescan +
exact-symbol defined flag in supp-summary; per-round supp-r<N>
prefix and lift-skip only when existing C defines every requested
symbol (else hash-named chunk); dispatch resolves via registered
dlopen self-handle, then dladdr own-handle, then RTLD_DEFAULT,
lower/upper hex variants, with cache and unresolved diagnostics
(self_handle/own_handle/lib/dlerror); harness registers the
handle and probes L_000144494c50 handle-vs-default; link summary
gains exact_144494c50_defined. Mocks: 7-round supplement chain
with stale-C, link mock dispatch to L_000144494c50 resolved
via=self_handle. Device rerun pending; D4 still not complete,
title/boot not claimed.

## 2026-12-25 bnd jcc + div/idiv128 + pmulld postprocess
Owner phone: compile 179/179 (378s), supplement complete_with_mid
missing=0 defined=181583, link rc=0 bound_shims=525, entry trace
through CRT init/_initterm/WinMain dispatch #18, then
`FATAL RECOMP_TODO va=0x144491d68 text=bnd jae 0x144491d82`.
MPX bnd prefix on jcc is control-flow no-op without MPX enabled:
bnd jcc == plain jcc. New tools/postprocess_generated.py rewrites
owner-local generated C in place (idempotent): bnd/plain jcc TODOs
to goto (label in TU) or dispatch+return; 64-bit div/idiv true
128-bit numerator (rdx:rax) via __int128 with divide-by-zero and
quotient-overflow still aborting honestly; pmulld xmm,xmm lane
multiply (memory form stays TODO). Only changed files lose their
object flags stamp, so only affected chunks recompile. Wired into
compile_generated.sh (chunk-*.c) and supplement_lift.sh (supp-*.c,
including pre-loop when missing=0). Synthetic test compiles+runs
transformed C (jae taken/not, dispatch form, div/idiv 128-bit,
pmulld lanes, idempotence, stamp scope). Device rerun pending;
D4 not complete, title/boot not claimed.

## 2026-12-25 mid-function entry aliases
Owner phone: bnd jae passed (postprocess bnd_jcc=4, only 2 chunks
recompiled), entry dispatch #19 to mid-function target
0x144491d82 (inside 0x144491d40) unresolved: supplement had
classified 13 mid targets complete_with_mid without symbols, but
dispatch resolves L_<va> only. Supplement now lifts every
mid-function dispatch target as a tail-entry alias covering
target..containing_end (exact jump semantics, prologue skipped as
the original jump skips it); mid targets stay in missing until
the alias is defined and complete_with_mid no longer exists.
Only the new alias supp chunk compiles. Mock: PE .pdata
containing function + dispatch to its mid target asserts alias
symbol defined and stop=complete. Device rerun pending; D4 not
complete, title/boot not claimed.

## 2026-12-25 bnd ret/call/jmp postprocess
Owner phone: mid alias resolved (supplement complete missing=0
mid_function=0, defined=181608), dispatch #19 0x144491d82 resolved,
then `FATAL RECOMP_TODO va=0x144491d8f text=bnd ret`.
postprocess_generated.py now rewrites every bnd control-transfer
variant in the lifter's own plain shapes: bnd ret[/imm] ->
c->rsp += 8+n; return; bnd jmp direct -> goto in-TU label else
dispatch+return, register/rip-relative -> dispatch_jmp+return;
bnd call direct/register/rip-relative -> push64(next) + dispatch +
c->rip=next, next VA read from the lifter's following per-line
comment (fallback va+6 rel32). Unknown operand shapes stay honest
TODO. Only changed files lose their stamp (affected chunks only).
Synthetic test extended: ret/ret-imm rsp, jmp goto/dispatch/reg,
call direct/mem return-address+rip+rsp semantics, idempotence.
Device rerun pending; D4 not complete, title/boot not claimed.

## 2026-12-25 MSVCP ctor guest layout + fault diagnostics
Owner phone: bnd ret passed, entry deeper through dispatch #20/#21 to
MSVCP basic_ios/basic_ostream/basic_streambuf ctors, then SIGSEGV
fault_addr=0. Root: ctors kept state host-side only and wrote nothing
guest-visible (vtable/vbptr/_Mystrbuf/streambuf pointers stayed null),
and the import adapter set ctx.mem=nullptr with mem_size below the
guest stack VA, so every guest_write silently failed. Fix: identity_mem
guest model (VA==host VA, mem_size 2^48); basic_ios/streambuf ctors
initialize MSVC x64 fields preserving guest-set vtable/vbptr at +0
(hybrid vbptr-wipe lesson), ostream/istream ctor resolves basic_ios
via guest vbptr offset and sets _Mystrbuf, installing vbtable only
when null + _MostDerived; data imports (vtables/vbtables/std streams)
bind IAT slots to real objects instead of synthetic dispatch VAs;
vtable slots hold synthetic import VAs. Fault handler now prints
guest_rip/rax/rcx/rdx/rsp + last_dispatch + last_import. Host test
82 checks (vbptr/vtable preserve, _Mystrbuf, most-derived install),
link_entry mock OK. Device rerun pending (link only, no recompile);
D4 not complete, title/boot not claimed.

## 2026-12-25 synthetic vtable-slot import collision
Owner phone: MSVCP ctors passed, then SIGSEGV fault_addr=0,
guest_rip=0x1424a43be, last_dispatch=#22 target=0x7f10000007f0,
last_import=#11 basic_streambuf<wchar> ctor. Identified: target is
synthetic index 127, the streambuf vtable underflow slot -- but
init_tables() ran during bind_thunks (recomp_data_import at first
MSVCP140 slot, index 121), synth() appended vtable bindings at the
then-current size, and following IAT binds overwrote them (underflow
slot ended up naming basic_streambuf<char> ctor; lowercase
"msvcp140.dll" also never matched IAT "MSVCP140.dll"). Fix:
vtable-only synthetic bindings allocate in reserved index range
>=4096 that IAT binding cannot overwrite, DLL match is
case-insensitive, and route_special logs synthetic dispatches with
index + dll!name in the checkpoint trace (dispatch/dispatch_jmp
both). Link-entry mock now reproduces the collision (MSVCP140 import
then 8 KERNEL32 imports) and asserts the underflow slot routes to
underflow@basic_streambuf<wchar> at index >=4096. Device rerun
pending (link only, no recompile); D4 not complete, title/boot not
claimed.

## 2026-12-25 MSVCP derived-stream vbptr fallback + ctor dumps
Owner phone rerun: same SIGSEGV fault_addr=0 guest_rip=0x1424a43be
after basic_streambuf<wchar> ctor; dispatch #33 was the ctor itself
(synthetic index 127), so no vtable virtual call is involved. Object
shape is wostringstream-like: ostream this, embedded streambuf at +8,
virtual basic_ios constructed first at +0x88. If guest vbptr is not
installed yet at basic_ostream ctor time, the shim installed its
{0,8} vbtable and initialized basic_ios over the embedded streambuf,
leaving the real basic_ios _Mystrbuf null for guest inline code.
Fix: track the just-constructed virtual-base basic_ios; when vbptr is
null, that ios is nearby, and sb is embedded between, point a pooled
per-object vbtable at the real ios and initialize it there. Locale
_Ploc now points at a non-null _Locimp with a facet vector (guest
use_facet dereferences it). Ctor diagnostics: msvcp_stream_ctor line
(this/sb/most/vbptr before+after/ios/last_ios), msvcp_vbptr_fallback,
and qword dumps of basic_ios/streambuf objects. Host test adds the
device shape (87 checks pass). Device rerun pending (link only, no
recompile); D4 not complete, title/boot not claimed.

## 2026-12-25 TODO helpers: div/idiv matcher never fired on device chunks
Audit vs pcrecomp rev 8988811 source (lift64_cpu.py + cpu64.h):
64-bit div/idiv emit a 3-line guard-TODO shape, each line suffixed
/* VA: mnemonic op_str */ by lift_function; the b53e1e8 postprocess
regex allowed only whitespace between lines, so on realistic lifter
output it matched div128=0 idiv128=0 (proven host-side with the
actual lifter on synthetic bytes) — the 415 div/idiv TODOs were
never rewritten on device, only pmulld reg form was. Fix: matcher
skips per-line comments. Also: narrow 8/16/32 div/idiv are emitted
directly with no #DE guard (div0/quotient-overflow = C UB, silent
0/wrap on ARM64) — now rewritten with abort-on-#DE guards, exact
AL/AH, AX/DX, EAX/EDX placement; pmulld memory form implemented
via strict capstone op_str address parse + rdxm (base/index*scale/
disp, rip-relative via next-insn VA comment; absolute/gs:/32-bit
addr regs stay TODO). Flags left untouched (undefined on x86 for
div/idiv, as lifter does). Test: commented realistic shapes, all
widths semantics incl. inconsistent idiv sign-extension, 7 #DE
abort cases, pmulld mem forms, idempotence, stamp scope — PASS.
Device rerun pending: no re-lift, compile_generated.sh recompiles
only changed chunks; D4 not complete, title/boot not claimed.

## 2026-12-25 import call frame: shim never popped return address
Device: caller 0x1424a7070 lea rdx,[rsp+0x20] (valid int*), callee
0x1424a4380 mov rbx,rdx, nested wostringstream ctor, then fault
mov (%rbx) guest_rip 0x1424a43be rbx=0; fault rsp 0x18 below the
expected frame. Root cause: generated call push64(return) +
dispatch, guest ret pops it, but the import adapter returned
without popping -- rsp leaked 8 per import. Three MSVCP ctor
imports = 0x18 shift, epilogue pop rbx read a zero slot. Fix in
gen_import_adapter: normal shim return pops the return address
(rsp=entry+8, rip=return) and restores callee-saved rbx/rbp/rsi/
rdi/r12-15/xmm6-15; longjmp-style shims that move rsp themselves
keep their restored state. Mock asserts rsp/rbx preservation.
Also todo_count excluded postprocess div/idiv #DE guard text
(464 -> 4072 inflation); guards counted separately as
todo_guard_count in compile/lift summaries. Device rerun pending
(link only, no recompile); D4 not complete, title/boot not claimed.

## 2026-12-25 istream vbptr fallback: most=0 null vbptr faulted [vbptr+4]
Device dispatch #39: basic_istream<wchar> ctor this=...8250
sb=...81e0 (stringbuf below istream) most=0 vbptr_before=0
ios=0, then FATAL signal=11 fault_addr=0x4 guest_rip=0x1424a4d0f
-- guest inline code reads [vbptr+4] right after the base ctor.
Root cause: stream_ios_guest only installed a fallback vbtable
when _MostDerived was set; most=0 + null vbptr returned ios=0.
Fix: null vbptr always installs the standard fallback vbtable
(istream {0,16}, ostream {0,8}, pooled table for the
just-constructed-ios-nearby wostringstream shape), ios initialized
there with _Mystrbuf=sb; g_last_ios_ctor cleared once consumed so
a stale ios from a previous object is never reused. basic_iostream
guest vbptrs (istream off=24, ostream off=8, shared ios) preserved.
Host test: device shape + iostream shape, 96 checks PASS.
Device rerun pending (link only, no recompile); D4 not complete,
title/boot not claimed.

## 2026-12-25 MSVCP batch + command line (ahead of device trace)
Assembly 0x1424a4c80: istream ctor then ios_at=this+[vbptr+4],
unsetf(1) IAT 0x4515508, precision(6) 0x4515510, operator bool
0x4515500, get 0x45155b0, istream _D dtor 0x45155b8, streambuf dtor
0x4515548; caller repeats to_wstring helpers, then GetCommandLineW
0x4515260 + CommandLineToArgvW 0x4515848 + file-stream helpers.
Batch: streambuf guest-field sync both ways (setg/setp/gbump/_Pninc/
sgetc/sputc/xsgetn/xsputn, elem char/wchar, put-area grow), ios guest
sync (_Mystate/_Fmtfl/_Prec/_Wide/_Mystrbuf/_Tiestr; fail/good/bool/
setstate/precision/width/flags/unsetf/rdbuf/tie), sentry _Ipfx tie
flush + _Osfx/flush sync, facet vtable generic virtual (num_put::put
format+width/fill, num_get::get parse, ctype do_is, decimal_point;
no facet imports exist), distinct locale::id objects + stable ids,
_Getgloballocale/getloc return live _Locimp, _Getcat writes facet,
imbue stores _Plocale. Identity-mem alloc_guest was returning 0 in
all four shim files (c.mem null) so GetCommandLineW/argv/locale were
null on device: identity now host-callocs (guest VA == host VA).
CommandLineToArgvW Windows backslash/quote rules + empty-cmdline
argv[0]. Host: shim_batch2 115 checks + full host suite PASS.
Device rerun pending (link only); D4/title not claimed.

## 2026-12-25 locale layout batch (dispatch #53 fault)
Device: dispatch #51 use_facet 0x140042b00, _Lockit, locale::id
import #25, then SIGSEGV fault_addr=0x18 rip=0x140042b38 rax=0.
Assembly: locale._Ptr at locale+8, cmp id,[Locimp+0x18]
(_Facetcount), _Facetvec at Locimp+0x10. Old shim layout wrote
_Ptr at locale+0, facetvec at Locimp+8, count at +0x10, so
[locale+8]=0. Batch: dual-layout locale/Locimp (locale+0/+8=Locimp,
Locimp+8/+0x10=facetvec, +0x18=count=64), getloc writes Locimp at
ret+0 and ret+8, imbue reads locale+8 and stores locale object,
_Getgloballocale returns live Locimp, _Getcat prefers facet from
passed locale _Facetvec, locale::id stable distinct ids in [1,63]
per id-object address, ctype<char>/<wchar> id data symbols are
distinct objects, shim_batch4 identity-mem alloc fixed.
Host: shim_batch2 127 checks + batch1/3/4 PASS.
Device rerun pending (link only); D4/title not claimed.

## 2026-12-25 reused-stack ctor batch (dispatch #92 fault)
Device: second to_wstring istream ctor import #54, SIGSEGV
fault_addr=0x7, no vbptr_install log. Second istream this overlapped
the first object's basic_ios, so [this] held stale state bits, not a
vbptr; ctor trusted any nonzero +0 and dereferenced vbptr+4. Same
shape: streambuf [0]=stale stack pointer, ios fields garbage.
Batch: vtable/vbptr preserved only when plausible (image .rdata, host
lib, or our own tables; offset 1..0x200), stale vbptr cleared +
fallback install (msvcp_stale_vbptr_clear log), basic_ios (0x60) and
basic_streambuf (0x68) full zero-reinit in ctor. Adapter audit:
dispatch stamps cpu.rip=target (fault guest_rip was stale), import
adapter rip=return address on normal return, explicit ctx.rip
(longjmp) wins. Host: shim_batch2 138 checks + batch1/3/4 + link
mock (rip assert) PASS. Device rerun pending (link only).

## 2026-12-26 facet vtable guard batch (dispatch #268 garbage target)
Device: dispatch #268 target=0x4857102474894808 (x86 code bytes as a
qword) after _Lockit dtor in use_facet, rcx=guest wostringstream
vtable 0x14451faf8, rdx=adjustor thunk 0x1424a5d34, rax=facet.
Audit: shim facet vtable had 16 slots and facet objects 4 qwords; a
virtual slot/field past the table reads adjacent host globals as a
call target. Batch: facet vtable 64 slots (all generic), facet
objects 16 qwords with _Refs/_Plocale fields, streambuf vtable 32,
ios vtable 16. Facet generic now also speaks the MSVC hidden-return
ABI (rcx=retptr, rdx=facet, r8=iterator sb, r9=ios/end, stack
fill+value / ios+state+value) for num_put::put and num_get::get,
writing the 16-byte iterator result. Dispatch guard: implausible
target (not guest image / synthetic import / sentinel) aborts with
full regs + stack dump naming the layout bug, never a guessed jump.
Host: shim_batch2 144 checks + batch1/3/4 + link mock PASS.
Device rerun pending (link only); D4/title not claimed.

## 2026-12-26 entry/init to D3D11 swapchain; Wwise gate

Owner Termux reruns all day, whole-category batches, CI green each,
commits as Rinto02, nothing deleted except the takedown-risk purge
below. Dispatch #92 → past 13.19M; defined up to 181,678.

- ✅ MSVCP facet/getloc hidden-return ABI, callee-saved restore,
  vbtable validation, VirtualAlloc identity mmap, argv/runtime-args,
  GetProcAddress guest-fn routing, SetupDi/registry/path categories.
- ✅ Network: ordinal import binding root-caused (image map `#115`
  vs registration `ordinal:115` + DLL case — every ordinal unbound);
  WS2_32 surface; WinHTTP honest offline (`CANNOT_CONNECT`); Steam
  presence detected, real entry never executed.
- ✅ Global constructors: `_initterm` resolved only the synthetic
  registry and silently skipped all lifted ctors; dispatch-bridge
  initializers + TLS fixed it (`called=2183 unresolved=0`).
- ✅ Auto-closure automation: unresolved indirect/mid-function
  targets harvest → supplement lift → relink → rerun locally.
- ✅ Pak: game-folder tracking, case-insensitive resolve, 64-bit
  overlapped async IO; pak + patches through `patch_008` read.
- ✅ D3D11/DXGI categories: device, tagged-pointer COM writes, QI
  family, GetParent IID-aware topology, adapter desc; swapchain,
  backbuffer GetBuffer 1920x1080 format 28, backbuffer RTV.
  Counters: `rtv=30 dsv=128 buffer=114 texture=12 view=797
  state=30 create_fail=0 shader=0 presents=0`.
- ✅ Takedown-risk cleanup: `text/` disassembly notes and
  game-derived census/IAT address maps purged from tree + history;
  stripped metadata re-added; `.gitignore`/clean-tree guards.
- ✅ String/page-probe: `/proc/self/maps` permission probe replaces
  mincore (PROT_NONE guard pages reported mapped); printf clamps.
- ⏳ Wwise gate: WASAPI/XAudio2 + WMI + sync + scheduler/config +
  affinity batches all proven side paths — no audio OS attempt ever
  happens, init flag sets, Term destructors fault on null
  `[this+0x68]` (`rip=0x1427feb6b rcx=0`), init/Term concurrent,
  main parked `GetMessageW`, `shutdown_total=0`. Message-pump batch
  `c42ea82` (per-thread queues/timers/paint) then host crash
  `harness_rc=139` with no fault output; host-fault-capture batch
  `a51bc69` (sigaltstack, async-signal-safe `host_fault` line, pump
  teardown) device verdict pending. Next rerun captured
  `host_fault sig11 fault_addr=0x6fc846bfb0` in thread-exit
  teardown (`pump post=2 get=1 dispatch=1`): entry returned while
  detached guest/timer threads were still exiting, so harness
  `main` return ran static destruction underneath them. Fix in
  this batch: harness waits for guest-thread drain then `_exit`
  (no static dtors under live threads), guest-thread exit purges
  its windows/queue/timers, fault forensics skips dead-thread CPU
  structs, and `checkpoint printf` logging is throttled (first 8,
  then 1/4096) after device log spam. Device verdict pending.
- ⬜ Shader/Present/first frame/title/gameplay/APK integration.
  No boot/title/frame/FPS claim.

## 2026-12-27 clean guest shutdown before shader: Steam local client

Device: 1 round, dispatch 14.85M in 60s, swapchain/GetBuffer/
backbuffer-RTV proven, `shader=0 presents=0 com_fails=0`, then
DestroyWindow from the app-object destructor chain and exit 0.
The guest itself aborted init; no COM failure, no WASAPI/XAudio2
attempt ever, only WMI. Prime suspect fixed as a category:
`SteamAPI_Init` returned false and `SteamInternal_CreateInterface`
null. Now a local/offline Steam client for the player's own copy
(real `steam_api64.dll` entry still never executed): Init/InitFlat/
InitSafe succeed offline, RestartAppIfNecessary=false,
IsSteamRunning=true, nonzero HSteamUser/Pipe, and real vtable
interface objects (User/Friends/Apps/Utils/RemoteStorage/UserStats/
UGC/Input/Networking/Matchmaking/HTTP/etc via CreateInterface,
FindOrCreate*, ContextInit, and flat `SteamApps()`-style accessors)
with local persona/language/app-id 601150, stats/achievements and
remote-storage files persisted under the save dir, DLC only when
listed in `DMC5RT_DLC_INSTALLED`, and server features returning
empty local results (ioFailure=0, no disconnect/connect-failure
callback ever delivered, ServersConnected/local-stats callbacks
delivered as local success) so offline play hits no connection-
error popup while claiming no real Steam network. Every entry logs `checkpoint steam_call
name=` / `steam_interface` so one run proves which gate was hit.

Adjacent silent-failure audit, same batch: display was inconsistent
(Win32 single 2620x1215 mode vs DXGI 1920x1080; GetClientRect/WM_SIZE
reported the 1922x1114 outer window instead of the 1920x1080
client) — now one 1920x1080@120 virtual display across
EnumDisplaySettings[Ex]/Devices, monitor APIs, DWM composition,
system metrics, device caps and DXGI, with client rect/WM_SIZE/
coordinate conversion excluding frame+caption. D3D12CreateDevice
now returns DXGI_ERROR_UNSUPPORTED by name and ordinal so the DX11
path is chosen. BCryptGenRandom/RtlGenRandom/CryptGenRandom fill
from host randomness (were unregistered); GetUserNameA/
GetComputerNameA/Ex added (W size semantics were already correct);
IsDebuggerPresent already false, CheckRemoteDebuggerPresent added.
Gate dump now prints before milestone_summary at DestroyWindow,
open/audio dumps capped at 48, and link_entry's terminal summary
ends with an extracted gate/steam section so one 1-round tail is
enough. Host: shim_batch2 198, shim_batch4 439 checks. Device
proof pending: shader/present/title not claimed.

## 2026-12-28 Wwise Term gate passed; shader/clear/first Present; draw batch

- ✅ Wwise Term gate: guard `c70ea32`, device 2026-12-27
  `wwise_term_guard count=1`, run continued past old Term fault;
  supplement auto-closure defined 364239→364241, then batch closure
  (vtable/const targets) + stale-chunk quarantine (`58b53f5`).
- ✅ Device 2026-12-28: link rc=0, dispatch 50.79M, timeout in
  `Sleep`; `shader=33 shader_bytes=91924 input_layout=4 clear=33
  presents=3 rtv=34 dsv=128 buffer=115 texture=17 view=803 state=30
  create_fail=0 draw=0 om_rt=0 viewport=0 ia_layout=0`.
- Draw batch: context state store + getters writing stored values
  (OM/IA/RS/per-stage shader/SRV/sampler/CB/UAV, blend/depth,
  predication, SO), all Draw/Dispatch variants counted, ClearUAV
  counted, Flush slot 111 / FinishCommandList 114 corrected
  (109/112 were CSGetConstantBuffers/GetType), periodic milestone
  every 10 presents. Host shim_batch3 485 checks.
- ⬜ Draw, OM/viewport/IA set, real D3D11→Vulkan rendering, title
  D5, audible audio. No boot/frame claim.

## 2026-12-28 Loading stall after Present 20; event-signal batch

- Device (draw-batch rerun, 600s): `presents=20 shader=70
  shader_bytes=258880 clear=50 input_layout=4 draw=0 om_rt=0
  viewport=0 ia_layout=0`, dispatch 105.9M climbing in `Sleep(0)`
  spin, `reads=232/13494125B` frozen, 3 waiters
  `WaitForSingleObject INFINITE` on `0x10010/0x10030/0x100e0`
  age 534s. Loading stopped issuing reads; render stopped
  presenting. Draw/title still ⬜, no frame claim.
- Code-provable signal-miss category fixed in one batch:
  `IDXGIDevice2::EnqueueSetEvent` returned S_OK without signaling
  (GPU work is synchronous here, so it signals now);
  `GetFrameLatencyWaitableObject` returned NULL (now a real
  auto-reset event, initially signaled, re-signaled on Present);
  `ID3D11Fence::SetEventOnCompletion/Signal/GetCompletedValue`
  were E_NOTIMPL (now real completed-value + pending event);
  `MsgWaitForMultipleObjects` ignored its handles and waited only
  on the message queue (now real handle+message wait);
  file handles were not waitable (Win32 signals the file handle on
  overlapped completion when `OVERLAPPED.hEvent` is null — now
  registered, reset on async start, signaled on completion,
  unregistered on close; CloseHandle lock-order deadlock found by
  host test and fixed).
- Forensics: heartbeat/wait dumps now carry guest return address +
  dispatch-at-wait per waiter. Stall watchdog no longer disarms
  forever after first Present: presents+reads+writes frozen for
  `DMC5RT_STALL_SEC2` (default 180s, 0=off) dumps and exits 124
  instead of burning the full entry timeout. `Sleep(0)` parks
  every 256 spins (was 1024).
- Host: shim_batch3 506 checks (EnqueueSetEvent, frame-latency
  waitable, fence, MsgWait signaled/timeout/invalid), all other
  host tests pass. Device proof pending: presents past 20 /
  reads past 232 / draw>0 not claimed until rerun.

## 2026-12-28 dxvk-test merged to main; Wwise pre-sink batch

- ✅ `dxvk-test` merged into main (`989a2d4` + stall `2dd215c` +
  fence/host-ptr collision fix `582954d`, CI `52213095496` success).
  Packages stay separate: shell `dev.rinto02.dmc5recomp`, triangle
  `dev.rinto02.dxvktest` — neither replaces the other. Signing still
  per-run debug key unless stable secrets exist (known gap).
- Wwise Term guard is a **bypass, not a fix** (owner call-out
  2026-12-28). Audit: no audio DLL is static/delay imported, so sink
  creation can only bind via LoadLibrary+GetProcAddress or
  CoCreateInstance; WASAPI/XAudio2 objects exist but are never
  reached — stop is a pre-sink gate. Batch fixes the concrete
  defects that can each produce that signature: X3DAudio/XAPOFX
  dynamic exports (were loadable with zero exports),
  xaudio2_8redist XAudio2Create, DirectSound capture, canonical
  endpoint GUID across MMDevice GetId / SetupDi detail / registry
  MMDevices / DirectSoundEnumerate, registry enumeration
  (RegEnumKeyEx/Value/QueryInfoKey over MMDevices tree,
  Disable*/Deny* = 0, case-insensitive, GUID-named property
  values), SetupDi per-list kind, WMI SoundDevice
  Present/PNPClass/ClassGuid/Started/Service, waveOut 48/96 kHz
  caps + open/volume, env unknown-var failure, per-module
  GetModuleFileName System32 path, dwmapi loadable.
- Host: shim_batch4 592/0, batch3 506/0, com_bridge 88/0.
  Device proof ⬜: gate sequence must show `xaudio2_create` or
  MMDeviceEnumerator co_create, `term_field68 != 0`; audible
  audio still unproven, no fix claim until then.

## 2026-12-28 PocketKiln MIT cross-check: WASAPI endpoint gaps

- Cross-checked Hcode91/PocketKiln (MIT own code; GPL parts
  excluded, see NOTICE.md) runtime64 WASAPI + DXVK dispatch
  against ours. DXVK side: no gap — float-by-value context methods
  (ClearDepthStencilView xmm3, Set/GetResourceMinLOD xmm2/xmm0)
  and Present counting already handled; com_bridge 88/0, audit OK.
- Audio gaps found and fixed (own implementation): IMMDevice QI
  for IMMEndpoint + GetDataFlow (was E_NOINTERFACE), capture flow
  now empty collection / E_NOTFOUND default instead of handing
  back the render device, shared-mode IsFormatSupported returns
  S_FALSE + closest 48 kHz mix format instead of
  AUDCLNT_E_UNSUPPORTED_FORMAT, property store gained
  DeviceInterface_FriendlyName/DeviceDesc keys and unknown keys
  return VT_EMPTY instead of a name string.
- Host: shim_batch4 617/0. Device proof ⬜: rerun must show
  `audio QI IMMEndpoint ok` / endpoint+activate counters moving,
  `wwise_term_guard field68 != 0`; audible audio still unproven,
  Term guard remains a bypass until then.

## 2026-12-28 Bridge on real DXVK, APK library loading, one workflow

- COM bridge run against real DXVK on the build machine: ClearDepthStencilView
  depth and SetResourceMinLOD now read the right XMM registers.
- `tools/build_app_lib.sh` + shell "Load libs / Run": host-tested only.
- VMA probe cached gaps, so fresh heap pages read as unmapped
  (shim_batch3 failed 3-8 runs in 100). Fixed.
- `link_entry.sh` now rebuilds runtime objects when a runtime header
  changes (it only compared .cpp times).
- CI: one workflow, one APK. Status moved to `docs/STATUS.md`.

## 2026-12-28 The "Wwise Term gate" was DirectInput

- `0x1427feae0` calls slot 4 of `[0x147e67860+0x68]` with
  (0, callback, 0, 1): `IDirectInput8::EnumDevices(ALL, cb, 0,
  ATTACHEDONLY)`. It is the controller rescan, not an audio teardown.
- Cause: `DirectInput8Create` returned E_NOTIMPL and nulled R8 (the
  riid) instead of R9 (ppvOut). Now returns an IDirectInput8W with no
  devices; controllers come through XInput. The dispatch guard stays
  but no longer triggers.
- APK run of 2026-12-28: swapchain created, Presents reached, then the
  same loading stall as Termux (`reads=232` frozen, `draw=0`). This fix
  is not claimed to solve the stall.

## 2026-12-28 Guest XCHG and LOCK were not atomic (loading stall)

- pcrecomp 8988811 emits XCHG mem and LOCK inc/dec/add/sub/and/or/
  xor/bts as a plain load then store; only XADD/CMPXCHG are atomic.
- Device log: one worker spins in the job-system spinlock
  (`[sched+0x3c]`, xchg at 0x1424b074e/0762) with `reads=232` frozen.
  A lost XCHG leaves that lock set with no owner. This matches; the
  stall being fixed is not proven until a phone rerun.
- `postprocess_generated.py` (pp3) rewrites them with `__atomic`.
  8-thread host test on a lifted function: 5.08M of 12M updates
  survived before, 12M after.
- Still open: plain loads/stores keep ARM ordering, weaker than x86.


## 2026-12-29/30 Real draw, sound, black screen root, BOOT with picture

- 2026-12-29: XAudio2 real-queue fix; real graphics draw and audible
  sound device-proven, screen black. `bb_pixel nonzero=0/921600`
  proved the backbuffer itself was black. Every stock-driver run:
  17 DXVK pipeline compile failures (`-13 VK_ERROR_UNKNOWN`), mostly
  `B10G11R11_UFLOAT` HDR, DXVK-native 3.2.1 and Sarek 3.0.2 alike.
  Config batches exhausted (17→17→17). Audit conclusion: stock
  Adreno 825 shader compiler fails RE Engine HDR pipelines, composite
  stays black; proof = driver A/B.
- Turnip loader (`6db08e2`): Driver System/Custom zip, internal
  extract + `meta.json`, libadrenotools (BSD-2, credited), loud stock
  fallback, DXVK `vkGetInstanceProcAddr` handoff.
- **2026-12-30 BOOT:** custom Turnip A8xx driver, ATTENTION save
  dialog rendered, presents=5040 shader=3650 (prewarm done)
  draw=44145, `bb_pixel nonzero=921600/921600`. Screenshot:
  `docs/assets/boot-2026-12-30.jpg`.
- Input: DirectInput enumerated zero devices (root); gamepad device
  merging touch overlay + physical pad (`d0a1779`), A=confirm button
  order X A B Y (`c6a0c1d`). Save created (`data000.bin` 12.9 MB);
  FileRead NULL-probe returning 0 caused save/network dialog loop,
  fixed to return existing size (`16cba11`).
- Fullscreen/notch/nav-hide (`e8e43ca`, launch-guarded `21821d6`),
  owner-confirmed. Local leaderboard completion (`52d12a6`):
  advanced presents=7080 shader=4071 draw=122878, then sig11
  `rip=0x1424c7a6e rax=0` before main menu; guard had fired 5 times,
  object mutated (`qwords[2]=0x57`) so fresh-shape check missed the
  repeat. Repeat guard tracks obj+desc (`ab44a6a`) — bypass, device
  proof pending. Main menu/gameplay/FPS unproven.
