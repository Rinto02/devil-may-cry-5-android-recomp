#!/usr/bin/env bash
# Owner-local link + entry checkpoint: link compiled lifted objects
# into a shared lib, census symbols/undefined, locate entry-RVA
# symbol, optionally call it under timeout. Summary ONLY sent back;
# generated code/objects/lib stay on device.
# Usage: bash tools/link_entry.sh   (ENTRY_CALL=1 to attempt call)
set -uo pipefail
# Runtime (shim) opt: -Os default, same as build_app_lib.sh
# (owner 2027-01-01). RUNTIME_OPT=-O3 only for explicit FPS A/B.
RUNTIME_OPT="${RUNTIME_OPT:--Os}"; export RUNTIME_OPT
case "$RUNTIME_OPT" in
  -O0|-O1|-O2|-O3|-Os) ;;
  *) echo "FAIL: RUNTIME_OPT must be -O0/-O1/-O2/-O3/-Os, got $RUNTIME_OPT"; exit 1;;
esac
# Player's own game folder (pak files): GAME_DIR env wins; default
# is his on-device layout (exe + pak together there). Without it
# pak lookup fell to guest_fs and timed out (harness_rc=124) after
# window create on re_chunk_000.pak INVALID.
GAME_DIR="${GAME_DIR:-/sdcard/Download/Maglev/DevilMayCry5}"
export GAME_DIR
if [ -f "$GAME_DIR/re_chunk_000.pak" ]; then _pak=1; else _pak=0; fi
# Exe lives in the same folder: default EXE from GAME_DIR when unset
# (explicit EXE= still wins); all game files track from that folder.
if [ -z "${EXE:-}" ] && [ -f "$GAME_DIR/DevilMayCry5.exe" ]; then
  EXE="$GAME_DIR/DevilMayCry5.exe"; export EXE
fi
# DXVK bridge env passthrough (opt-in, fake-COM gate unchanged):
#   DMC5RT_DXVK=1 DMC5RT_DXVK_DIR=<dir with libdxvk_d3d11.so
#     libdxvk_dxgi.so libSDL3.so> ENTRY_CALL=1 bash tools/link_entry.sh
# Defaults filled here (WSI driver, log path), everything exported
# so the harness/entry child inherits it, and the exact values +
# lib presence are logged. Absent libs = honest guest E_FAIL at
# D3D11/factory creation, never fake success. Termux has no
# ANativeWindow, so swapchain creation fails DXGI_ERROR_UNSUPPORTED
# in bridge mode; swapchain/Present proof needs the APK shell
# window (dxvk_shell_setup). Device/context/factory still bridge.
export DMC5RT_DXVK="${DMC5RT_DXVK:-0}"
export DMC5RT_DXVK_DIR="${DMC5RT_DXVK_DIR:-}"
if [ "$DMC5RT_DXVK" = "1" ]; then
  export DXVK_WSI_DRIVER="${DXVK_WSI_DRIVER:-SDL3}"
  export DXVK_LOG_PATH="${DXVK_LOG_PATH:-${LIFT_OUT:-$HOME/dmc5-lift-local}}"
  _dxvk_libs=1
  for _l in libdxvk_d3d11.so libdxvk_dxgi.so libSDL3.so; do
    [ -f "$DMC5RT_DXVK_DIR/$_l" ] || _dxvk_libs=0
  done
  echo "checkpoint dxvk_env enabled=1 dir=${DMC5RT_DXVK_DIR:-unset} libs_present=$_dxvk_libs wsi=$DXVK_WSI_DRIVER log_path=$DXVK_LOG_PATH host_window=none-termux"
  [ "$_dxvk_libs" = "1" ] || echo "checkpoint dxvk_env WARNING libs absent in DMC5RT_DXVK_DIR; guest D3D11 creation will fail honestly (E_FAIL)"
else
  echo "checkpoint dxvk_env enabled=0 (DMC5RT_DXVK=1 + DMC5RT_DXVK_DIR=<dxvk libs> to bridge)"
fi
_T0=$(date +%s)
echo "checkpoint game_dir=$GAME_DIR pak_present=$_pak exe=${EXE:-unset}"
# Indirect/mid closure automation: a computed jump target that is
# not a literal in generated C (dispatch 2611162 -> 0x14251067b)
# cannot be closed by the supplement literal scan. Harvest it,
# supplement-lift it (tail-entry alias when mid-function), relink
# and rerun -- all in this one command, up to AUTO_CLOSURE_ROUNDS
# (default 24). Stops on any other fault, on stagnation (same
# target twice), or when EXE is unset. AUTO_CLOSURE=0 disables.
if [ "${AUTO_CLOSURE:-1}" != "0" ] && [ -z "${_AUTO_CLOSURE_INNER:-}" ] \
   && [ -n "${ENTRY_CALL:-}" ] && [ -n "${EXE:-}" ]; then
  _OUT="${LIFT_OUT:-$HOME/dmc5-lift-local}"
  mkdir -p "$_OUT/link-logs"
  # Pre-closure: lift every undefined .pdata start ONCE before the
  # first entry run (supplement SUPP_ALL_PDATA), so computed targets
  # resolve without restart-per-target auto-closure rounds (round 37
  # device 2026-12-27, ~80s per round). Stamp/cached scan makes
  # later runs cheap; PRE_CLOSURE=0 skips.
  if [ "${PRE_CLOSURE:-1}" != "0" ]; then
    echo "checkpoint pre_closure supplement all-pdata pass"
    LIFT_OUT="$_OUT" bash "$(dirname "$0")/supplement_lift.sh" "$EXE" || \
      echo "checkpoint pre_closure supplement failed; continuing to entry"
  fi
  _seen=""
  for _round in $(seq 1 "${AUTO_CLOSURE_ROUNDS:-24}"); do
    _AUTO_CLOSURE_INNER=1 bash "$0" "$@"
    _tgt=$(grep -oE 'unresolved dispatch(_jmp)? target=0x[0-9a-fA-F]+' \
             "$_OUT/link-logs/entry.log" 2>/dev/null | tail -1 | \
             grep -oE '0x[0-9a-fA-F]+$')
    [ -n "$_tgt" ] || break
    case " $_seen " in *" $_tgt "*)
      echo "auto-closure STOP: $_tgt still unresolved after supplement (stagnation)"
      break;; esac
    _seen="$_seen $_tgt"
    echo "auto-closure round $_round: unresolved $_tgt -> supplement lift + relink + rerun"
    grep -qix "$_tgt" "$_OUT/unresolved-targets.txt" 2>/dev/null || \
      echo "$_tgt" >> "$_OUT/unresolved-targets.txt"
    if ! LIFT_OUT="$_OUT" bash "$(dirname "$0")/supplement_lift.sh" "$EXE"; then
      echo "auto-closure STOP: supplement failed for $_tgt"
      break
    fi
  done
  exit 0
fi
OUT="${LIFT_OUT:-$HOME/dmc5-lift-local}"
OBJ="$OUT/obj"; GEN="$OUT/generated"; LOG="$OUT/link-logs"
mkdir -p "$LOG"
# Postprocess + incremental recompile BEFORE linking (device
# 2026-12-27 dispatch #12174243, tail_trampoline hops=1): link_entry
# alone never ran postprocess, so dispatch+return chunks were never
# converted to dispatch_jmp and the loop recursed host frames to the
# 64MB guard. Only changed chunks lose their stamp and recompile
# (compile_generated.sh skips valid chunks); no change = no compile.
if [ "${SKIP_POSTPROCESS:-0}" != "1" ] && [ -d "$GEN" ]; then
  _pp_root="$(cd "$(dirname "$0")/.." && pwd)"
  _pp_out=$(python3 "$_pp_root/tools/postprocess_generated.py" \
              "$GEN" "$OBJ" 'chunk-*.c') || {
    echo "FAIL: postprocess chunk-*.c"; exit 1; }
  echo "$_pp_out"
  _pp_changed=$(printf '%s' "$_pp_out" |
                sed -n 's/.*changed_files=\([0-9]*\).*/\1/p')
  if [ "${_pp_changed:-0}" -gt 0 ]; then
    echo "checkpoint postprocess changed=$_pp_changed recompiling changed chunks only"
    LIFT_OUT="$OUT" bash "$_pp_root/tools/compile_generated.sh" || {
      echo "FAIL: compile_generated after postprocess"; exit 1; }
  fi
  if ls "$GEN"/supp-*.c >/dev/null 2>&1; then
    _pp_out=$(python3 "$_pp_root/tools/postprocess_generated.py" \
                "$GEN" "$OBJ" 'supp-*.c') || {
      echo "FAIL: postprocess supp-*.c"; exit 1; }
    echo "$_pp_out"
    _pp_changed=$(printf '%s' "$_pp_out" |
                  sed -n 's/.*changed_files=\([0-9]*\).*/\1/p')
    if [ "${_pp_changed:-0}" -gt 0 ] && [ -n "${EXE:-}" ]; then
      echo "checkpoint postprocess supp changed=$_pp_changed recompiling supplement"
      LIFT_OUT="$OUT" bash "$_pp_root/tools/supplement_lift.sh" "$EXE" || {
        echo "FAIL: supplement compile after postprocess"; exit 1; }
    fi
  fi
fi
# Duplicate-symbol guard (device 2026-12-28): stale crash-batch
# supp objects beside new hashed ones killed ld.lld. Quarantine
# (never delete) any supp .o duplicating a kept object's L_ symbol,
# hashed/newest first, so link proceeds even if supplement failed.
python3 - "$OUT" <<'PYEOF'
import glob, os, re, shutil, subprocess, sys
out = sys.argv[1]; obj = os.path.join(out, 'obj')
quar = os.path.join(out, 'quarantine'); os.makedirs(quar, exist_ok=True)
import json
try:
    _objs = json.load(open(os.path.join(out, 'supp-scan-cache.json'))).get('objs', {})
except (OSError, ValueError):
    _objs = {}
def syms(of):
    st = os.stat(of); ent = _objs.get(os.path.basename(of))
    if ent and ent[0] == st.st_size and ent[1] == st.st_mtime_ns:
        return {'L_%012x' % v for v in ent[2]}
    nm = subprocess.run(['nm', '-g', '--defined-only', of],
                        capture_output=True, text=True)
    return set(re.findall(r'\b(L_[0-9a-fA-F]{12})\b', nm.stdout))
claimed = set()
for of in sorted(glob.glob(os.path.join(obj, 'chunk-*.o'))):
    claimed |= syms(of)
def prio(of):
    name = os.path.basename(of)
    hashed = 1 if re.search(r'-r\d+-\d{4}-[0-9a-f]{8}(-p\d+)?\.o$', name) else 0
    return (-hashed, -os.path.getmtime(of), name)
for of in sorted(glob.glob(os.path.join(obj, 'supp-*.o')), key=prio):
    ss = syms(of)
    if ss & claimed:
        print('checkpoint quarantine stale duplicate object %s' % os.path.basename(of))
        shutil.move(of, os.path.join(quar, os.path.basename(of)))
    else:
        claimed |= ss
PYEOF
ls "$OBJ"/chunk-*.o >/dev/null 2>&1 || { echo "FAIL: no objects in $OBJ (compile first)"; exit 1; }
shopt -s nullglob
OBJ_ARR=("$OBJ"/chunk-*.o "$OBJ"/supp-*.o)
OBJS="${OBJ_ARR[*]}"
CC="${CC:-clang}"; command -v "$CC" >/dev/null || CC=cc
# Native ELF TLS (TLSDESC) needs API 29+: Termux clang defaults to
# aarch64-unknown-linux-android24 (owner clang 21.1.8, phone SDK 37),
# so every thread_local -- guest TEB/TLS in generated code, COM/TLS
# counters in runtime -- compiled to a __emutls_get_address() call.
# Host-proven: android24/26/28 emit emutls calls, android29+ emits
# TLSDESC relocations (mrs tpidr + cached offset, no call). Only
# retarget when the compiler already targets Android (host CI stays
# native); DMC5_ANDROID_API=24 rolls back (full recompile either way).
ANDROID_API="${DMC5_ANDROID_API:-29}"
TARGET_CFLAGS=""
case "$("$CC" -dumpmachine 2>/dev/null)" in
  *android*) TARGET_CFLAGS="--target=aarch64-linux-android$ANDROID_API";;
esac
ENTRY_RVA="${ENTRY_RVA:-4492134}"
echo "link: objects=$(ls $OBJS 2>/dev/null | wc -l) cc=$CC entry_rva=0x$ENTRY_RVA"
# Pre-PIC objects (no -fPIC flags stamp from compile_generated.sh)
# fail ld.lld on emutls TEB relocations; name that before linking.
STALE=0
for o in $OBJS; do
  [ -f "$o" ] || continue
  grep -q -- '-fPIC' "$o.flags" 2>/dev/null || STALE=$((STALE+1))
done
[ "$STALE" -gt 0 ] && echo "WARNING: $STALE objects lack -fPIC stamp; run tools/compile_generated.sh first (stale objects recompile in place)"
# Symbol census (names only, no game code leaves device in summary
# beyond counts + entry candidate + top undefined names).
_manifest=$(ls -l $OBJS 2>/dev/null | md5sum | cut -d' ' -f1)
if [ -f "$LOG/nm.stamp" ] && [ "$(cat "$LOG/nm.stamp")" = "$_manifest" ] && [ -s "$LOG/defined.txt" ]; then
  echo "checkpoint nm_census cached=1"
else
  nm -g --defined-only $OBJS > "$LOG/defined.txt" 2>/dev/null || true
  nm -u $OBJS > "$LOG/undefined.txt" 2>/dev/null || true
  echo "$_manifest" > "$LOG/nm.stamp"
fi
# Link shared lib with runtime support (dispatch/dispatch_jmp/
# g_image_delta). Atomics/emutls come from libatomic/compiler-rt;
# try each, first that links wins.
SCRIPT_DIR="$(cd "$(dirname "$0")" && pwd)"
ROOT="$(cd "$SCRIPT_DIR/.." && pwd)"
CXX="${CXX:-c++}"
# Shim registry sources (host/Termux-safe subset; vulkan excluded).
# log.cpp uses __android_log_print under __ANDROID__, which Termux
# clang defines, so the link needs -llog there or dlopen fails with
# 'cannot locate symbol __android_log_print'. Adapter binds
# synthetic IAT VAs to find_shim().
RT_SRC="$ROOT/runtime/src/log.cpp $ROOT/runtime/src/guest.cpp $ROOT/runtime/src/win32_shim.cpp
$ROOT/runtime/src/msvcp_shim.cpp $ROOT/runtime/src/win32_window.cpp
$ROOT/runtime/src/shim_batch3.cpp $ROOT/runtime/src/shim_batch4.cpp
$ROOT/runtime/src/win32_raw_input.cpp $ROOT/runtime/src/input.cpp
$ROOT/runtime/src/audio.cpp $ROOT/runtime/src/save.cpp
$ROOT/runtime/src/gen_loader.cpp $ROOT/runtime/src/dx11_vulkan.cpp"
LINK_RC=1; USED_EXTRA=""
# Speed batch 2026-12-27: runtime/support compiled -O2 ONCE to
# stamped objects in parallel (was serial -O0 recompile of 16 files
# every round, up to 7x on EXTRA fallthrough). Winning EXTRA cached.
# 2027-01-01: runtime -Os (owner order, was -O3); per-opt stamp
# forces rebuild of cached objects. Generated OPT is separate.
RT_OBJ="$OUT/rt-obj"; mkdir -p "$RT_OBJ"
_rt_srcs="$SCRIPT_DIR/gen_runtime_support.c $SCRIPT_DIR/gen_image_map.c $SCRIPT_DIR/gen_import_adapter.cpp $RT_SRC"
_rt_objs=""; _rt_pending=""
for _f in $_rt_srcs; do
  _o="$RT_OBJ/$(basename "$_f").o"; _rt_objs="$_rt_objs $_o"
  # A changed runtime header must rebuild too, not only the source file.
  if [ ! -f "$_o" ] || [ "$_f" -nt "$_o" ] || [ ! -f "$_o.opt$RUNTIME_OPT" ] || [ ! -f "$_o.size2" ] || [ ! -f "$_o.tls$ANDROID_API" ] \
     || [ -n "$(find "$ROOT/runtime/include" -name '*.h' -newer "$_o")" ]; then
    _rt_pending="$_rt_pending $_f"
  fi
done
if [ -n "$_rt_pending" ]; then
  echo "checkpoint rt_compile pending=$(echo $_rt_pending | wc -w) opt=$RUNTIME_OPT"
  export TARGET_CFLAGS ANDROID_API
  printf '%s\n' $_rt_pending | xargs -P "${WORKERS:-8}" -I{} sh -c '
    o="$1/$(basename "$2").o"
    case "$2" in *.c) cc="${CC:-clang}"; std="-std=c11";; *) cc="${CXX:-c++}"; std="-std=c++17";; esac
    "$cc" -c -fPIC $TARGET_CFLAGS "$RUNTIME_OPT" -g0 -w -ffunction-sections -fdata-sections -fno-ident -fno-math-errno $std -I"$3/runtime/include" "$2" -o "$o" && touch "$o.opt$RUNTIME_OPT" "$o.size2" "$o.tls$ANDROID_API"
  ' _ "$RT_OBJ" {} "$ROOT" || { echo "FAIL: rt_compile (see compiler errors above); not linking stale/missing runtime objects"; exit 1; }
fi
# Device 2026-12-27 regression: an absent/empty extra.stamp made the
# FIRST candidate "" (no libs). A shared link succeeds with undefined
# symbols, so "" "won", stamped itself, and dlopen then failed with
# 'cannot locate symbol __android_log_print'. Empty stamp = no cache;
# "none" sentinel = empty EXTRA genuinely won (host, no liblog).
_cached_extra=$(cat "$LOG/extra.stamp" 2>/dev/null || true)
[ "$_cached_extra" = "none" ] && _cached_extra=""
# Cached winner first, but only when a real stamp exists.
if [ -n "$_cached_extra" ]; then
  set -- "$_cached_extra" "-llog -latomic" "-llog -latomic -lgcc" "-llog" \
         "-latomic" "-latomic -lgcc" "-lgcc" ""
else
  set -- "-llog -latomic" "-llog -latomic -lgcc" "-llog" \
         "-latomic" "-latomic -lgcc" "-lgcc" ""
fi
for _try in "$@"; do
  # shellcheck disable=SC2086
  # Size flags first (packed relocs/ICF/gnu-hash/gc, see
  # build_app_lib.sh); plain link is the fallback candidate.
  for _size in "-Wl,--pack-dyn-relocs=android -Wl,--icf=all -Wl,--hash-style=gnu -Wl,-z,noseparate-code -Wl,--gc-sections" ""; do
  # shellcheck disable=SC2086
  if "$CXX" -shared -fPIC $TARGET_CFLAGS "$RUNTIME_OPT" -g0 -w -std=c++17 $_size \
       $OBJS $_rt_objs \
       -o "$OUT/libdmc5gen.so" -lm -ldl $_try > "$LOG/link.log" 2>&1; then
    # Link success is not enough: reject a lib that still needs
    # __android_log_print without -llog (dlopen would fail).
    if nm -D -u "$OUT/libdmc5gen.so" 2>/dev/null | grep -q __android_log_print \
       && ! readelf -d "$OUT/libdmc5gen.so" 2>/dev/null | grep -q 'liblog\.so'; then
      echo "checkpoint link_reject extra='${_try:-none}' reason=android_log_unbound"
      continue 2
    fi
    LINK_RC=0; USED_EXTRA="$_try"
    echo "${_try:-none}" > "$LOG/extra.stamp"
    echo "link extra libs: ${_try:-none} size_flags=${_size:-none} size_bytes=$(stat -c%s "$OUT/libdmc5gen.so" 2>/dev/null || echo unknown)"; break 2
  fi
  done
done
echo "link rc=$LINK_RC $([ $LINK_RC -eq 0 ] && echo OK || echo FAIL) lib=$OUT/libdmc5gen.so"
if [ $LINK_RC -ne 0 ]; then
  echo "--- tail $LOG/link.log (last attempt)"; tail -15 "$LOG/link.log"
fi
# Harness: dlopen, find entry candidate, optional guarded call.
cat > "$LOG/harness.c" <<'EOF'
#define _GNU_SOURCE
#include <dlfcn.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <ucontext.h>
#include <unistd.h>
#include <sys/syscall.h>
#include <pthread.h>
static unsigned char *g_cpu;
static void *g_lib;
/* Dump entry points resolved ONCE after dlopen: dlsym() inside a
 * signal handler can malloc/lock and crash the handler itself --
 * device 2026-12-26 harness_rc=139 (SIGSEGV) with NO FATAL/
 * fault_summary line at all after the pump batch. */
static uint64_t (*p_last_disp)(void);
static unsigned long (*p_last_no)(void);
static const char *(*p_last_imp)(void);
static void (*p_dump[16])(void);
static void (*p_dump_forensics)(long, uint64_t);
static volatile sig_atomic_t g_in_fault;
/* Async-signal-safe line writer (write(2) only, own hex fmt): the
 * first fault line must land even if the faulting thread died
 * holding the stderr/malloc lock or overflowed its stack. */
static char *put_str(char *o, const char *t) { while (*t) *o++ = *t++; return o; }
static char *put_hex(char *o, uint64_t v) {
    o = put_str(o, "0x");
    if (!v) { *o++ = '0'; return o; }
    char tmp[16]; int n = 0;
    while (v) { tmp[n++] = "0123456789abcdef"[v & 15]; v >>= 4; }
    while (n) *o++ = tmp[--n];
    return o;
}
static char *put_dec(char *o, long v) {
    if (v < 0) { *o++ = '-'; v = -v; }
    char tmp[20]; int n = 0;
    if (!v) tmp[n++] = '0';
    while (v) { tmp[n++] = (char)('0' + v % 10); v /= 10; }
    while (n) *o++ = tmp[--n];
    return o;
}
static void host_fault_line(int sig, siginfo_t *si, uint64_t pc,
                            uint64_t lr, long tid) {
    char buf[320]; char *o = buf;
    o = put_str(o, "checkpoint host_fault sig="); o = put_dec(o, sig);
    o = put_str(o, " si_code="); o = put_dec(o, si ? si->si_code : 0);
    o = put_str(o, " fault_addr=");
    o = put_hex(o, (uint64_t)(uintptr_t)(si ? si->si_addr : 0));
    o = put_str(o, " host_pc="); o = put_hex(o, pc);
    o = put_str(o, " host_lr="); o = put_hex(o, lr);
    o = put_str(o, " tid="); o = put_dec(o, tid);
    o = put_str(o, "\ncheckpoint fault_summary host=1 sig=");
    o = put_dec(o, sig);
    o = put_str(o, " fault_addr=");
    o = put_hex(o, (uint64_t)(uintptr_t)(si ? si->si_addr : 0));
    o = put_str(o, " host_pc="); o = put_hex(o, pc);
    o = put_str(o, " tid="); o = put_dec(o, tid);
    if (sig == 6) {
        o = put_str(o, "\ncheckpoint abort_summary source=host_sigabrt sig=6 tid=");
        o = put_dec(o, tid);
    }
    *o++ = '\n';
    ssize_t w = write(2, buf, (size_t)(o - buf)); (void)w;
}
static void on_fault(int sig, siginfo_t *si, void *uc) {
    /* Host pc + faulting tid: the cpu regs below are the MAIN
     * thread's struct, but the fault can be on the pak-load guest
     * thread (dispatch #11950603 fault_addr=0x9 after patch_008);
     * without tid/host-pc the dump named the wrong thread. */
    uint64_t host_pc = 0, host_lr = 0;
#if defined(__aarch64__)
    if (uc) { host_pc = ((ucontext_t *)uc)->uc_mcontext.pc;
              host_lr = ((ucontext_t *)uc)->uc_mcontext.regs[30]; }
#elif defined(__x86_64__)
    if (uc) host_pc = ((ucontext_t *)uc)->uc_mcontext.gregs[REG_RIP];
#endif
    long fault_tid = (long)syscall(SYS_gettid);
    if (g_in_fault) {  // handler itself faulted: say so, die 139
        static const char m[] = "checkpoint host_fault reentry=1\n";
        ssize_t w = write(2, m, sizeof m - 1); (void)w;
        _exit(139);
    }
    g_in_fault = 1;
    if (sig == SIGTERM || sig == SIGINT) {
        /* Timeout stall (harness_rc=124, no crash, dispatch frozen
         * after WMI release): dump thread/wait/dispatch state
         * instead of dying silent. alarm bounds dump deadlock. */
        static const char m[] =
            "checkpoint stall_summary timeout=1 dumping state\n";
        ssize_t w = write(2, m, sizeof m - 1); (void)w;
        alarm(15);
    }
    host_fault_line(sig, si, host_pc, host_lr, fault_tid);
    fprintf(stderr, "checkpoint FATAL host tid=%ld host_pc=0x%llx "
            "host_lr=0x%llx si_code=%d\n", fault_tid,
            (unsigned long long)host_pc, (unsigned long long)host_lr,
            si ? si->si_code : 0);
    uint64_t *g = (uint64_t *)g_cpu;  // rax rcx rdx rbx rsp.. rip@+128
    fprintf(stderr, "checkpoint FATAL signal=%d fault_addr=%p "
            "guest_rip=0x%llx rax=0x%llx rcx=0x%llx rdx=0x%llx rsp=0x%llx\n",
            sig, si ? si->si_addr : (void*)0,
            g ? (unsigned long long)g[16] : 0,
            g ? (unsigned long long)g[0] : 0,
            g ? (unsigned long long)g[1] : 0,
            g ? (unsigned long long)g[2] : 0,
            g ? (unsigned long long)g[4] : 0);
    if (g) fprintf(stderr, "checkpoint FATAL regs rbx=0x%llx rbp=0x%llx rsi=0x%llx rdi=0x%llx r8=0x%llx r9=0x%llx r10=0x%llx r11=0x%llx r12=0x%llx r13=0x%llx r14=0x%llx r15=0x%llx\n",
            (unsigned long long)g[3],(unsigned long long)g[5],(unsigned long long)g[6],(unsigned long long)g[7],
            (unsigned long long)g[8],(unsigned long long)g[9],(unsigned long long)g[10],(unsigned long long)g[11],
            (unsigned long long)g[12],(unsigned long long)g[13],(unsigned long long)g[14],(unsigned long long)g[15]);
    if (g_lib) {
        fprintf(stderr, "checkpoint FATAL last_dispatch=#%lu target=0x%llx "
                "last_import=%s\n",
                p_last_no ? p_last_no() : 0,
                p_last_disp ? (unsigned long long)p_last_disp() : 0,
                p_last_imp ? p_last_imp() : "-");
        /* Ring FIRST, forensics LAST: the user sends only the
         * terminal tail (~40 lines); ring-after-forensics pushed
         * the FAULTING line out of the tail (2026-12-26). */
        for (int i = 0; i < 16; i++) if (p_dump[i]) p_dump[i]();
        if (p_dump_forensics)
            p_dump_forensics(fault_tid,
                             (uint64_t)(uintptr_t)(si ? si->si_addr : 0));
    }
    fflush(stderr);
    _exit(sig == SIGTERM || sig == SIGINT ? 124 : sig == 6 ? 134 : 4);
}
struct recomp_entry_args { int (*run)(void *, void *); void *fn; void *cpu; int ret; };
void *recomp_entry_tramp(void *a) {
    struct recomp_entry_args *ea = a;
    static unsigned char alt_stack[65536];
    stack_t ss; ss.ss_sp = alt_stack; ss.ss_size = sizeof alt_stack;
    ss.ss_flags = 0; sigaltstack(&ss, NULL);
    ea->ret = ea->run ? ea->run(ea->fn, ea->cpu)
                      : (((void (*)(void *))ea->fn)(ea->cpu), 0);
    return NULL;
}
int main(int argc, char **argv) {
    /* Alt signal stack: a stack-overflow fault (deep lifted
     * recursion on a 1MB bionic thread stack) cannot run the
     * handler on the dead stack -- kernel kills with SIGSEGV and
     * zero output, exactly the harness_rc=139/no-fault_summary
     * device result. SA_ONSTACK + sigaltstack fixes capture. */
    static unsigned char alt_stack[65536];
    stack_t ss; ss.ss_sp = alt_stack; ss.ss_size = sizeof alt_stack;
    ss.ss_flags = 0; sigaltstack(&ss, NULL);
    struct sigaction sa; memset(&sa, 0, sizeof sa);
    sa.sa_sigaction = on_fault; sa.sa_flags = SA_SIGINFO | SA_ONSTACK;
    sigemptyset(&sa.sa_mask);
    sigaction(SIGSEGV, &sa, NULL); sigaction(SIGBUS, &sa, NULL);
    sigaction(SIGABRT, &sa, NULL); sigaction(SIGILL, &sa, NULL);
    sigaction(SIGFPE, &sa, NULL);
    sigaction(SIGTERM, &sa, NULL); sigaction(SIGINT, &sa, NULL);
    void *h = dlopen(argv[1], RTLD_NOW | RTLD_GLOBAL);
    g_lib = h;
    printf("checkpoint dlopen=%s err=%s\n", h ? "ok" : "fail",
           h ? "-" : dlerror());
    if (!h) return 2;
    /* Register dlopen handle for dispatch resolution: bionic
     * RTLD_DEFAULT does not reliably find dlopened-lib symbols,
     * which left entry dispatch #0 UNRESOLVED on device. */
    void (*set_self)(void *) =
        (void (*)(void *))dlsym(h, "recomp_set_self_handle");
    if (set_self) set_self(h);
    p_last_disp = (uint64_t (*)(void))dlsym(h, "recomp_last_dispatch");
    p_last_no = (unsigned long (*)(void))dlsym(h, "recomp_last_dispatch_no");
    p_last_imp = (const char *(*)(void))dlsym(h, "recomp_last_import");
    { static const char *names[16] = {
        "recomp_dump_dispatch_ring", "recomp_dump_post_rtv",
        "recomp_dump_com_fails",
        "recomp_dump_audio_attempts", "recomp_dump_wwise_gate",
        "recomp_dump_opens",
        "recomp_dump_wwise_dispatch", "recomp_dump_main_trace",
        "recomp_dump_pump_summary", "recomp_dump_shutdown",
        "recomp_dump_waits", NULL };
      for (int i = 0; names[i]; i++)
          p_dump[i] = (void (*)(void))dlsym(h, names[i]); }
    p_dump_forensics = (void (*)(long, uint64_t))dlsym(
        h, "recomp_dump_fault_forensics");
    printf("checkpoint self_handle=%s\n", set_self ? "registered" : "unavailable");
    /* Probe the known first dispatch target both ways so the log
     * separates 'not defined/exported' from 'RTLD_DEFAULT blind'. */
    {
        const char *probe = getenv("PROBE_SYMBOL");
        if (!probe || !*probe) probe = "L_000144494c50";
        void *via_handle = dlsym(h, probe);
        void *via_default = dlsym(RTLD_DEFAULT, probe);
        printf("checkpoint probe %s handle=%s default=%s\n", probe,
               via_handle ? "ok" : "null", via_default ? "ok" : "null");
        fflush(stdout);
    }
    void *fn = NULL; const char *found = NULL;
    for (int i = 2; i < argc && !fn; i++) {
        fn = dlsym(h, argv[i]);
        if (fn) found = argv[i];
    }
    printf("checkpoint entry_symbol=%s addr=%p\n",
           found ? found : "none", fn);
    const char *exe = getenv("EXE");
    if (exe && *exe) {
        uint64_t (*map_image)(const char *) =
            (uint64_t (*)(const char *))dlsym(h, "recomp_map_image");
        if (map_image) map_image(exe);
        else printf("checkpoint image_map=unavailable\n");
        fflush(stdout);
    }
    if (fn && getenv("ENTRY_CALL")) {
        static unsigned char cpu[65536];
        g_cpu = cpu;
        static unsigned char stack[16 << 20];
        /* CPU layout: rax,rcx,rdx,rbx,rsp,... rsp at offset 32.
         * Guest stack grows down from a real host buffer. */
        *(uint64_t *)(cpu + 32) = (uint64_t)(stack + sizeof stack - 64) & 0x00FFFFFFFFFFFFFFull;
        printf("checkpoint entry_call=attempt rsp=guest-stack\n");
        fflush(stdout);
        int (*run_entry)(void *, void *) =
            (int (*)(void *, void *))dlsym(h, "recomp_run_entry");
        /* Entry host stack 64MB via pthread (see guest threads):
         * lifted recursion exhausted bionic 1MB default stack,
         * fault_addr=cpu-0xf8288 at rip=0x1424cf394, 3x device. */
        static struct { int (*run)(void *, void *); void *fn; void *cpu; int ret; } ea;
        ea.run = run_entry; ea.fn = fn; ea.cpu = cpu; ea.ret = 0;
        extern void *recomp_entry_tramp(void *);
        pthread_attr_t attr; pthread_attr_init(&attr);
        pthread_attr_setstacksize(&attr, 64u << 20);
        pthread_t eth;
        int returned;
        if (pthread_create(&eth, &attr, recomp_entry_tramp, &ea) == 0) {
            printf("checkpoint entry host_stack=64MB\n"); fflush(stdout);
            pthread_join(eth, NULL); returned = ea.ret;
        } else {
            returned = run_entry ? run_entry(fn, cpu)
                                 : (((void (*)(void *))fn)(cpu), 0);
        }
        pthread_attr_destroy(&attr);
        printf("checkpoint entry_call=%s\n",
               returned ? "returned" : "fell_through");
        /* Teardown: detached guest/timer threads may still be
         * exiting. Returning from main runs exit()/static dtors
         * (mutexes, maps, CVs in the dlopened lib) underneath them
         * -> host_fault sig11 fault_addr=heap during thread-exit
         * teardown (device 2026-12-26, pump post=2 get=1
         * dispatch=1). Wait for guest threads to drain (bounded),
         * then _exit: no static destruction under live threads. */
        {
            int (*thread_count)(void) =
                (int (*)(void))dlsym(h, "recomp_guest_thread_count");
            int waited_ms = 0;
            while (thread_count && thread_count() > 0 && waited_ms < 30000) {
                if (waited_ms % 5000 == 0)
                    printf("checkpoint teardown waiting guest_threads=%d\n",
                           thread_count());
                fflush(stdout);
                usleep(100000); waited_ms += 100;
            }
            printf("checkpoint teardown guest_threads=%d waited_ms=%d\n",
                   thread_count ? thread_count() : -1, waited_ms);
            fflush(stdout); fflush(stderr);
            _exit(0);
        }
    } else {
        printf("checkpoint entry_call=skipped (ENTRY_CALL=1 to attempt)\n");
    }
    return 0;
}
EOF
if "$CC" -O2 -g0 -w "$LOG/harness.c" -o "$LOG/harness" -ldl -lpthread 2>"$LOG/harness-build.log"; then
  HARNESS_RC=skip
else
  HARNESS_RC=build_fail
  echo "harness build FAIL (see $LOG/harness-build.log):"
  tail -5 "$LOG/harness-build.log"
fi
if [ $LINK_RC -eq 0 ] && [ -x "$LOG/harness" ]; then
  CANDS=$(grep -oiE "[A-Za-z_][A-Za-z0-9_]*$ENTRY_RVA[A-Za-z0-9_]*" "$LOG/defined.txt" | sort -u | head -5)
  echo "entry candidates: ${CANDS:-none}"
  # Pak load (33GB) + title path needs minutes, not 60s: default
  # 300s (ENTRY_TIMEOUT overrides). Stream live so the runtime
  # heartbeat (dispatch/file/thread/wait state every 10s) is
  # visible during the run, not only after a silent timeout.
  echo "checkpoint entry_timeout=${ENTRY_TIMEOUT:-300} heartbeat=${DMC5RT_HEARTBEAT_SEC:-10}"
  timeout "${ENTRY_TIMEOUT:-300}" "$LOG/harness" "$OUT/libdmc5gen.so" $CANDS 2>&1 | tee "$LOG/entry.log"
  HARNESS_RC=${PIPESTATUS[0]}
fi
python3 - "$OUT" "$LINK_RC" "$HARNESS_RC" "$ENTRY_RVA" "$USED_EXTRA" <<'PY'
import collections, glob, json, os, re, sys
out, link_rc, harness_rc, entry_rva = sys.argv[1], int(sys.argv[2]), sys.argv[3], sys.argv[4]
used_extra = sys.argv[5] if len(sys.argv) > 5 else ''
log = os.path.join(out, 'link-logs')
def read(p):
    try: return open(p, errors='ignore').read()
    except OSError: return ''
defined = re.findall(r'\b[TDBR]\s+(\S+)', read(os.path.join(log,'defined.txt')))
undef = re.findall(r'\b[Uw]\s+(\S+)', read(os.path.join(log,'undefined.txt')))
undef_top = collections.Counter(undef)
entry_cands = sorted({s for s in defined if entry_rva.lower() in s.lower()})[:5]
# TODO triage: kinds in generated + lifter macro definition (pcrecomp
# MIT header line only, not game code) so helper patch can be written.
todo = collections.Counter()
# Opt-in only: scanning all 179 chunks here taxed every auto-closure
# round (2026-12-27). TODO_SCAN=1 restores the census.
if os.environ.get('TODO_SCAN') == '1':
    for cf in glob.glob(os.path.join(out,'generated','chunk-*.c')):
        t = read(cf)
        for k in ('div','idiv','pmulld','x87','vex','gs'):
            todo[k] += len(re.findall(r'RECOMP_TODO[^\n]*\b'+k+r'\b', t))
macro_def = ''
for hdr in glob.glob(os.path.join(out,'pcrecomp','**','*.h'), recursive=True):
    for line in read(hdr).splitlines():
        if '#define RECOMP_TODO' in line:
            macro_def = line.strip()[:200]; break
    if macro_def: break
s = {
 'objects': len(glob.glob(os.path.join(out,'obj','chunk-*.o')))+len(glob.glob(os.path.join(out,'obj','supp-*.o'))),
 'defined_symbols': len(set(defined)),
 'undefined_unique': len(undef_top),
 'undefined_top': dict(undef_top.most_common(30)),
 'entry_rva': '0x'+entry_rva,
 'entry_candidates': entry_cands,
 'exact_144494c50_defined': any(s.lower() == 'l_000144494c50' for s in defined),
 'link_rc': link_rc,
 'link_extra_libs': used_extra,
 'link_log_tail': read(os.path.join(log,'link.log')).splitlines()[-15:],
 'harness_rc': harness_rc,
 'entry_log': read(os.path.join(log,'entry.log')).splitlines()[-400:],
 'entry_log_lines': len(read(os.path.join(log,'entry.log')).splitlines()),
 'entry_log_tail': read(os.path.join(log,'entry.log')).splitlines()[-30:],
 'abort_reason': next((l for l in reversed(read(os.path.join(log,'entry.log')).splitlines()) if 'FATAL' in l), ''),
 'todo_kinds': dict(todo),
 'todo_macro_def': macro_def,
 'stop_reason': 'link_ok' if link_rc == 0 else 'link_fail',
 'dxvk_env': {
   'enabled': os.environ.get('DMC5RT_DXVK', '0'),
   'dir': os.environ.get('DMC5RT_DXVK_DIR', ''),
   'wsi_driver': os.environ.get('DXVK_WSI_DRIVER', ''),
   'libs_present': all(os.path.isfile(os.path.join(
       os.environ.get('DMC5RT_DXVK_DIR', ''), n)) for n in
       ('libdxvk_d3d11.so', 'libdxvk_dxgi.so', 'libSDL3.so')),
 },
}
json.dump(s, open(os.path.join(out,'link-summary.json'),'w'), indent=2)
# Terminal-first verdict: owner reads terminal, not log files.
print('='*60)
print('VERDICT link_rc=%s harness_rc=%s defined=%d imports_bound=%s' % (
    s['link_rc'], s['harness_rc'], s['defined_symbols'],
    next((l.split('bound_shims=')[-1] for l in s['entry_log']
          if 'bound_shims=' in l), '?')))
print('entry_log_lines=%d' % s['entry_log_lines'])
if s['abort_reason']:
    print('ABORT_REASON: ' + s['abort_reason'])
print('--- entry trace tail (last 40 lines) ---')
for l in s['entry_log'][-40:]:
    print(l)
# Gate/steam verdict section LAST, extracted from the whole log:
# atexit/milestone spam after DestroyWindow pushed gate_dump out of
# the 40-line tail, so one 1-round run could not prove the gate.
_all = read(os.path.join(log,'entry.log')).splitlines()
_keys = ('gate_dump','post_rtv_hist','com_fail_summary','steam_init',
         'steam_call name=SteamAPI_Init','steam_interface',
         'destroy_window','milestone_summary','open_dump')
_gate = [l for l in _all if any(k in l for k in _keys)]
# Wwise gate sequence from seq0 (scheduler-filtered dump): the
# f39069b tail showed only seq52+ (WMI+scheduler), cutting off the
# verify/load/proc steps that name where sink init stopped.
_ww = [l for l in _all if 'wwise_gate_dump' in l or 'wwise_gate_total' in l]
print('--- wwise gate sequence (%d lines) ---' % len(_ww))
for l in _ww:
    print(l)
_wd = [l for l in _all if 'wwise_dispatch' in l or 'wwise_term_guard' in l]
print('--- wwise dispatch (first 60 of %d lines) ---' % len(_wd))
for l in _wd[:60]:
    print(l)
print('--- gate/steam summary (last %d of %d lines) ---' %
      (min(len(_gate), 60), len(_gate)))
for l in _gate[-60:]:
    print(l)
print('='*60)
PY
echo "checkpoint timing total_secs=$(( $(date +%s) - _T0 ))"
echo "DONE (terminal output above is enough; summary file: $OUT/link-summary.json)"
