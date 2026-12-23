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
