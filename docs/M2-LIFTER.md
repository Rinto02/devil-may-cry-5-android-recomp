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
