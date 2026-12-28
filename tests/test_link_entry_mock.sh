#!/usr/bin/env bash
set -euo pipefail
TMP=$(mktemp -d); trap 'rm -rf "$TMP"' EXIT
mkdir -p "$TMP/obj" "$TMP/generated" "$TMP/pcrecomp"
cat > "$TMP/generated/chunk-0000.c" <<'EOF2'
#define RECOMP_TODO(x) ((void)0)
__attribute__((weak)) int helper_ext(void);
void dispatch(void *cpu, unsigned long long target);
void dispatch_jmp(void *cpu, unsigned long long target);
unsigned long long recomp_data_import(const char *dll, const char *name);
unsigned long long recomp_synthetic_import(const char *dll, const char *name);
void recomp_dump_dispatch_ring(void);
/* Guest callee that clobbers callee-saved regs then rets normally:
 * dispatch must restore them (device #68: dest wstring this kept in
 * a callee-saved reg across the extract sequence arrived rcx=0x40). */
void L_000144494c50(void *cpu) {
  unsigned long long *g = (unsigned long long *)cpu;
  g[3] = 0x40; g[6] = 0x40; g[7] = 0x40; g[12] = 0x40;
  *(unsigned long long *)((char *)cpu + 184 + 6 * 16) = 0x40;
  g[4] += 8; /* lifted ret: rsp pop only, rip untouched */
}
/* Guest callee that falls through without ret: dispatch must pop
 * the return address instead of leaking rsp into caller frame. */
void L_000144494c60(void *cpu) {
  unsigned long long *g = (unsigned long long *)cpu;
  g[7] = 0x40;
}
/* Option scan callee: derefs every entry (device #1001 slot0 null). */
void L_0001424a3f00(void *cpu) {
  unsigned long long *g = (unsigned long long *)cpu;
  for (unsigned long long p = g[1]; p < g[2]; p += 8)
    if (*(unsigned short *)*(unsigned long long *)p == '-') g[0] = 1;
  g[4] += 8;
}
/* Tail-jump trampoline: loop split across two lifted functions.
 * 2M hops recursed 2M host frames before (pthread stack guard fault
 * at rip=0x1424cf394); trampoline must run in one frame, preserve
 * callee-saved regs and balance rsp via the final ret. */
void L_000144494c70(void *cpu) {
  unsigned long long *g = (unsigned long long *)cpu;
  if (!g[0]) { g[4] += 8; return; }
  g[0]--; dispatch_jmp(cpu, 0x144494c80ULL); return;
}
void L_000144494c80(void *cpu) {
  unsigned long long *g = (unsigned long long *)cpu;
  if (!g[0]) { g[4] += 8; return; }
  g[0]--; dispatch_jmp(cpu, 0x144494c70ULL); return;
}
/* Call-loop leak (device dispatch #12194603, rip=0x1424cf223,
 * 64MB host stack exhausted at r12=0x6b08): loop head CALLS a
 * callee whose subtree tail-jumps to the loop continuation.
 * Record-only trampoline executed the continuation in the
 * callee's run_guest frame, so every iteration leaked a
 * call_target+run_guest+generated chain. Guest-rsp unwind must
 * pop back to the loop head's frame: 2M iterations, constant
 * host depth, inline continuations after dispatch never run. */
void L_000144494c90(void *cpu) { /* loop head */
  unsigned long long *g = (unsigned long long *)cpu;
  if (!g[0]) { g[4] += 8; return; }
  g[4] -= 8; *(unsigned long long *)g[4] = 0x144494ca0ULL;
  dispatch(cpu, 0x144494cb0ULL);
  g[5] = 0xbad; /* inline continuation: B jumped to ca0 instead */
  return;
}
void L_000144494ca0(void *cpu) { /* loop continuation */
  unsigned long long *g = (unsigned long long *)cpu;
  g[0]--; dispatch_jmp(cpu, 0x144494c90ULL); return;
}
void L_000144494cb0(void *cpu) { /* callee B: calls C */
  unsigned long long *g = (unsigned long long *)cpu;
  g[4] -= 8; *(unsigned long long *)g[4] = 0x144494cc0ULL;
  dispatch(cpu, 0x144494cd0ULL);
  g[5] = 0xbad; /* C jumped past B entirely */
  return;
}
void L_000144494cd0(void *cpu) { /* callee C: pops B+C, jumps out */
  unsigned long long *g = (unsigned long long *)cpu;
  g[4] += 16; dispatch_jmp(cpu, 0x144494ca0ULL); return;
}
/* Explicit-stack collapse: genuine recursion 200k deep via call
 * dispatch. Inline continuation (normal depth) and captured
 * continuation chunk (collapsed depth) each count once per level. */
void L_000144494ce0(void *cpu) {
  unsigned long long *g = (unsigned long long *)cpu;
  if (!g[0]) {
    unsigned long long r = *(unsigned long long *)g[4];
    g[4] += 8; g[16] = r; dispatch_jmp(cpu, r); return;
  }
  g[0]--;
  g[4] -= 8; *(unsigned long long *)g[4] = 0x144494cf0ULL;
  dispatch(cpu, 0x144494ce0ULL);
  g[16] = 0x144494cf0ULL; return;
}
void L_000144494cf0(void *cpu) {
  unsigned long long *g = (unsigned long long *)cpu;
  unsigned long long r;
  g[10]++;
  r = *(unsigned long long *)g[4];
  g[4] += 8; g[16] = r; dispatch_jmp(cpu, r); return;
}
void L_000144492280(void *cpu) {
  unsigned long long *g = (unsigned long long *)cpu;
  g[5] = 1; return;
}
/* Call-shape loop leak: loop head CALLS itself, continuation
 * tail-jumps back to loop head (device #12174243 shape). Depth
 * grows per iteration until collapse captures continuations. */
void L_000144494d00(void *cpu) {
  unsigned long long *g = (unsigned long long *)cpu;
  if (!g[0]) {
    unsigned long long r = *(unsigned long long *)g[4];
    g[4] += 8; g[16] = r; dispatch_jmp(cpu, r); return;
  }
  g[0]--;
  g[4] -= 8; *(unsigned long long *)g[4] = 0x144494d10ULL;
  dispatch(cpu, 0x144494d00ULL);
  g[16] = 0x144494d10ULL; return;
}
void L_000144494d10(void *cpu) {
  unsigned long long *g = (unsigned long long *)cpu;
  g[11]++; dispatch_jmp(cpu, 0x144494d00ULL); return;
}
void L_000144492290(void *cpu) {
  unsigned long long *g = (unsigned long long *)cpu;
  g[5] = 2; return;
}
/* Wrappers: continuation ret-jump tail-unwinds to the wrapper
 * frame loop, not over the entry chunk. */
void L_0001444922a0(void *cpu) {
  unsigned long long *g = (unsigned long long *)cpu;
  g[4] -= 8; *(unsigned long long *)g[4] = 0x144492280ULL;
  dispatch(cpu, 0x144494ce0ULL);
  g[16] = 0x144492280ULL; return;
}
void L_0001444922b0(void *cpu) {
  unsigned long long *g = (unsigned long long *)cpu;
  g[4] -= 8; *(unsigned long long *)g[4] = 0x144492290ULL;
  dispatch(cpu, 0x144494d00ULL);
  g[16] = 0x144492290ULL; return;
}
void sub_144492134(void *cpu) {
  RECOMP_TODO(div);
  {
    unsigned long long *g = (unsigned long long *)cpu;
    unsigned long long rsp0 = g[4];
    g[3] = 0x1111; g[6] = 0x2222; g[7] = 0x3333; g[12] = 0x4444;
    *(unsigned long long *)((char *)cpu + 184 + 6 * 16) = 0x5555;
    dispatch(cpu, 0x144494c50ULL); /* supplement symbol via self handle */
    if (g[3] != 0x1111 || g[6] != 0x2222 || g[7] != 0x3333 ||
        g[12] != 0x4444) __builtin_trap();
    if (*(unsigned long long *)((char *)cpu + 184 + 6 * 16) != 0x5555)
      __builtin_trap();
    if (g[4] != rsp0 + 8) __builtin_trap();
    /* fallthrough callee */
    g[4] -= 8; *(unsigned long long *)g[4] = 0x144492210ULL;
    dispatch(cpu, 0x144494c60ULL);
    if (g[7] != 0x3333 || g[4] != rsp0 + 8 || g[16] != 0x144492210ULL)
      __builtin_trap();
  }
  /* Import call frame: generated call pushes return address; the
   * shim callee must pop it and preserve callee-saved rbx. Leaking
   * rsp by 8/import shifted epilogue pops on device (rbx=0 fault). */
  {
    unsigned long long *g = (unsigned long long *)cpu; /* rax rcx rdx rbx rsp */
    unsigned long long rsp0 = g[4];
    g[3] = 0x1122334455667788ULL;
    g[4] -= 8; *(unsigned long long *)g[4] = 0x144492200ULL;
    dispatch(cpu, 0x7f1000000000ULL); /* synthetic import slot 0 */
    if (g[4] != rsp0 || g[3] != 0x1122334455667788ULL) __builtin_trap();
    if (g[16] != 0x144492200ULL) __builtin_trap(); /* rip = return addr */
  }
  /* streambuf vtable underflow slot: synthetic VA must name underflow,
   * not whichever IAT binding overwrote its index (device dispatch #22) */
  {
    unsigned long long *g = (unsigned long long *)cpu;
    static unsigned short opt[] = {'-', 'x', 0};
    unsigned long long entries[2] = {0, (unsigned long long)opt};
    g[1] = (unsigned long long)entries;
    g[2] = (unsigned long long)(entries + 2);
    g[4] -= 8; *(unsigned long long *)g[4] = 0x144492220ULL;
    dispatch(cpu, 0x1424a3f00ULL);
    if (!entries[0] || g[0] != 1) __builtin_trap();
  }
  dispatch(cpu, ((unsigned long long *)recomp_data_import(
      "MSVCP140.dll",
      "??_7?$basic_streambuf@_WU?$char_traits@_W@std@@@std@@6B@"))[6]);
  /* GetProcAddress result is a registered guest-fn VA (0x7FF2...):
   * dispatching it must bridge into the shim, not guard-abort
   * (device #5300). LoadLibrary -> GetProcAddress -> call proc. */
  {
    unsigned long long *g = (unsigned long long *)cpu;
    unsigned long long rsp0 = g[4];
    g[1] = (unsigned long long)"kernel32.dll";
    g[4] -= 8; *(unsigned long long *)g[4] = 0x144492230ULL;
    dispatch(cpu, recomp_synthetic_import("kernel32.dll", "LoadLibraryA"));
    if (!g[0] || g[4] != rsp0) __builtin_trap();
    g[1] = g[0];
    g[2] = (unsigned long long)"GetCurrentProcessId";
    g[4] -= 8; *(unsigned long long *)g[4] = 0x144492240ULL;
    dispatch(cpu, recomp_synthetic_import("kernel32.dll", "GetProcAddress"));
    if (g[0] < 0x7FF200000000ULL || g[0] >= 0x7FF300000000ULL)
      __builtin_trap();
    unsigned long long proc = g[0];
    g[4] -= 8; *(unsigned long long *)g[4] = 0x144492250ULL;
    dispatch(cpu, proc);
    if (!g[0] || g[4] != rsp0) __builtin_trap(); /* pid, stack balanced */
  }
  /* Normalize underflow guard (device #5372): memmove(NULL, buf, 0)
   * with ret 0x142533534 and rbx=-(buf) must fix rbx to the buffer
   * length and fill the empty buffer, not fault on terminator. */
  {
    unsigned long long *g = (unsigned long long *)cpu;
    static char nbuf[1024];
    unsigned long long rsp0 = g[4];
    g[1] = 0; g[2] = (unsigned long long)nbuf; g[8] = 0; g[9] = 0;
    g[3] = 0ULL - (unsigned long long)nbuf;
    g[4] -= 8; *(unsigned long long *)g[4] = 0x142533534ULL;
    dispatch(cpu, recomp_synthetic_import("VCRUNTIME140.dll", "memmove"));
    if (g[4] != rsp0) __builtin_trap();
    if (!nbuf[0] || g[3] != __builtin_strlen(nbuf)) __builtin_trap();
  }
  {
    unsigned long long *g = (unsigned long long *)cpu;
    unsigned long long rsp0 = g[4];
    g[0] = 2000000; g[3] = 0x7777;
    g[4] -= 8; *(unsigned long long *)g[4] = 0x144492260ULL;
    dispatch(cpu, 0x144494c70ULL);
    if (g[0] || g[4] != rsp0 || g[3] != 0x7777) __builtin_trap();
  }
  /* Call-loop: 2M iterations of call B -> call C -> tail-jump to
   * loop continuation. Without guest-rsp unwind this recurses
   * 2M host call chains and hits the stack guard. */
  {
    unsigned long long *g = (unsigned long long *)cpu;
    unsigned long long rsp0 = g[4];
    g[0] = 2000000; g[3] = 0x8888; g[5] = 0;
    g[4] -= 8; *(unsigned long long *)g[4] = 0x144492270ULL;
    dispatch(cpu, 0x144494c90ULL);
    if (g[0] || g[4] != rsp0 || g[3] != 0x8888 || g[5] == 0xbad)
      __builtin_trap();
  }
  /* Deep recursion + call-shape loop: explicit-stack collapse. */
  {
    unsigned long long *g = (unsigned long long *)cpu;
    unsigned long long rsp0 = g[4];
    g[0] = 200000; g[10] = 0; g[3] = 0x9999;
    dispatch(cpu, 0x1444922a0ULL);
    if (g[0] || g[10] != 200000 || g[4] != rsp0 || g[3] != 0x9999 ||
        g[5] != 1)
      __builtin_trap();
    g[0] = 200000; g[11] = 0;
    dispatch(cpu, 0x1444922b0ULL);
    if (g[0] || g[11] != 200000 || g[4] != rsp0 || g[5] != 2)
      __builtin_trap();
  }
  recomp_dump_dispatch_ring();
  dispatch(cpu, 0x7f2000000000ULL); /* exit sentinel */
}
int use_it(void) { return helper_ext(); }
EOF2
printf '#define RECOMP_TODO(x) ((void)0)\n' > "$TMP/pcrecomp/cpu64.h"
cc -c -O0 -fPIC "$TMP/generated/chunk-0000.c" -o "$TMP/obj/chunk-0000.o"
printf 'v3 cc=cc opt=-O0 -fPIC -g0 extra=\n' > "$TMP/obj/chunk-0000.o.flags"
# Synthetic PE32+ with one import (KERNEL32!GetCurrentProcessId).
python3 - "$TMP/fake.exe" <<'PY'
import struct, sys
data = bytearray(0x3000)
data[0:2] = b'MZ'
struct.pack_into('<I', data, 0x3c, 0x80)
nt = 0x80
data[nt:nt+4] = b'PE\0\0'
coff = nt + 4
struct.pack_into('<HHIIIHH', data, coff, 0x8664, 2, 0, 0, 0, 240, 0x22)
opt = coff + 20
struct.pack_into('<H', data, opt, 0x20b)
struct.pack_into('<Q', data, opt + 24, 0x140000000)
struct.pack_into('<I', data, opt + 56, 0x3000)   # size_of_image
struct.pack_into('<I', data, opt + 60, 0x400)    # size_of_headers
struct.pack_into('<I', data, opt + 108, 16)      # num dirs
struct.pack_into('<II', data, opt + 112 + 8, 0x2100, 40)  # import dir
sec = opt + 240
for i, (name, va) in enumerate([(b'.text', 0x1000), (b'.rdata', 0x2000)]):
    s = sec + i * 40
    data[s:s+len(name)] = name
    struct.pack_into('<IIII', data, s + 8, 0x1000, va, 0x1000, va)
# import descriptors at RVA 0x2100: MSVCP140 (1 import, triggers
# init_tables via recomp_data_import during bind) then KERNEL32
# (8 imports overwriting the next indices -- the device collision).
struct.pack_into('<IIIII', data, 0x2100, 0x2200, 0, 0, 0x2300, 0x2000)
struct.pack_into('<IIIII', data, 0x2114, 0x2280, 0, 0, 0x2380, 0x2080)
struct.pack_into('<Q', data, 0x2200, 0x2400)     # INT -> hint/name
struct.pack_into('<Q', data, 0x2000, 0x2400)     # IAT
data[0x2300:0x230d] = b'MSVCP140.dll\0'
name = b'??0?$basic_streambuf@_WU?$char_traits@_W@std@@@std@@IEAA@XZ\0'
data[0x2402:0x2402+len(name)] = name
for i in range(8):
    struct.pack_into('<Q', data, 0x2280 + i*8, 0x2500)
    struct.pack_into('<Q', data, 0x2080 + i*8, 0x2500)
data[0x2380:0x238d] = b'KERNEL32.dll\0'
data[0x2502:0x2517] = b'GetCurrentProcessId\0'
open(sys.argv[1], 'wb').write(data)
PY
ENTRY_CALL=1 DMC5RT_DXVK=1 DMC5RT_DXVK_DIR="$TMP/no-dxvk-libs" EXE="$TMP/fake.exe" LIFT_OUT="$TMP" bash tools/link_entry.sh > "$TMP/out.txt"
! grep -q 'WARNING:.*lack -fPIC' "$TMP/out.txt"
python3 - "$TMP/link-summary.json" <<'PY'
import json, sys
s = json.load(open(sys.argv[1]))
assert s['link_rc'] == 0, s
# -llog attempts must fall through on host (no liblog) to a working
# combo; on Termux the -llog combo wins for __android_log_print.
assert 'link_extra_libs' in s and 'link_log_tail' in s, s
assert s['harness_rc'] == '0', s
log = '\n'.join(s['entry_log'])
assert 'image_map=ok' in log and 'bound_shims=9' in log, log
assert 'import #0' in log and 'basic_streambuf@_W' in log, log
assert 'synthetic_import index=' in log and 'underflow@?$basic_streambuf@_W' in log, log
assert 'entry_call=returned' in log, log
assert 'self_handle=registered' in log, log
assert 'probe L_000144494c50 handle=ok' in log, log
assert 'L_000144494c50=resolved via=self_handle' in log, log
assert s['exact_144494c50_defined'] is True, s
assert s['entry_candidates'], s
assert 'entry_log_tail' in s and 'abort_reason' in s, s
assert s['dxvk_env']['enabled'] == '1' and s['dxvk_env']['wsi_driver'] == 'SDL3', s
assert s['dxvk_env']['libs_present'] is False, s
print('link_entry mock OK', s['entry_candidates'])
PY

grep -q 'callee_saved_restore dispatch #0 target=0x144494c50 rbx 0x40->0x1111' "$TMP/out.txt"
grep -q 'fallthrough_return dispatch #1 target=0x144494c60' "$TMP/out.txt"
grep -q 'dispatch_regs dispatch #0 target=0x144494c50 rcx=' "$TMP/out.txt"
grep -q 'argv_scan_null_fix count=1' "$TMP/out.txt"
grep -q 'checkpoint module GetProcAddress kernel32.dll!GetCurrentProcessId .* found' "$TMP/out.txt"
grep -q 'normalize_underflow_fix' "$TMP/out.txt"
grep -q 'normalize_guard' "$TMP/out.txt"
grep -q 'checkpoint tail_unwind unwinds=1 frames=2 target=0x144494ca0' "$TMP/out.txt"
grep -q 'checkpoint stack_collapse collapses=1' "$TMP/out.txt"
grep -q 'postprocess:.*tail_jmp=' "$TMP/out.txt"
grep -q 'dispatch_ring' "$TMP/out.txt"
grep -q 'checkpoint dxvk_env enabled=1 .*libs_present=0 wsi=SDL3' "$TMP/out.txt"
grep -q 'dxvk_env WARNING libs absent' "$TMP/out.txt"
grep -q 'VERDICT link_rc=0' "$TMP/out.txt"
grep -q 'entry trace tail' "$TMP/out.txt"
