#!/usr/bin/env bash
# Build a library the APK can load (on the phone, in Termux).
#   bash tools/build_app_lib.sh --test   # probe, needs no game files
#   bash tools/build_app_lib.sh          # game; run link_entry.sh first
# Output (default /sdcard/Download/dmc5-app): the library plus Termux's
# libc++_shared.so. Both are picked in the app with "Load libs".
set -euo pipefail
ROOT="$(cd "$(dirname "$0")/.." && pwd)"
OUT="${LIFT_OUT:-$HOME/dmc5-lift-local}"
DEST="${APP_OUT:-/sdcard/Download/dmc5-app}"
CC="${CC:-clang}"; CXX="${CXX:-clang++}"
# Runtime (shim) opt: -Os by default (owner 2027-01-01: generated
# code is -Os, runtime must not silently stay -O3). Override only
# explicitly, e.g. RUNTIME_OPT=-O3 for an FPS A/B rollback.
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
RUNTIME_OPT="${RUNTIME_OPT:--Os}"
case "$RUNTIME_OPT" in
  -O0|-O1|-O2|-O3|-Os) ;;
  *) echo "FAIL: RUNTIME_OPT must be -O0/-O1/-O2/-O3/-Os, got $RUNTIME_OPT"; exit 1;;
esac
ENTRY_RVA="${ENTRY_RVA:-4492134}"
TEST=0; [ "${1:-}" = "--test" ] && TEST=1
WORK="$OUT/app-obj"; mkdir -p "$WORK" "$DEST"

RT="log guest win32_shim msvcp_shim win32_window shim_batch3 shim_batch4
    win32_raw_input input audio save gen_loader dx11_vulkan"
srcs=""; for n in $RT; do srcs="$srcs $ROOT/runtime/src/$n.cpp"; done
defs=""
if [ "$TEST" = 1 ]; then
  NAME=libdmc5apptest.so
  srcs="$srcs $ROOT/tools/app_test_entry.cpp"
else
  NAME=libdmc5game.so
  collect_objs() {
    shopt -s nullglob
    objs=("$OUT"/obj/chunk-*.o "$OUT"/obj/supp-*.o)
    shopt -u nullglob
  }
  collect_objs
  [ "${#objs[@]}" -gt 0 ] || { echo "FAIL: no objects in $OUT/obj (run link_entry.sh first)"; exit 1; }
  # TLS model must match across generated+runtime: recomp_guest_tls
  # is defined weak thread-local in generated chunks and extern in
  # gen_runtime_support.c. Linking native-TLS runtime against old
  # emutls (android24) chunk objects fails/mismatches, so refuse
  # and name the recompile instead of producing a broken lib.
  if [ -n "$TARGET_CFLAGS" ]; then
    # Split-parent cleanup: a chunk split into -p1..-p4 parts (OOM
    # abort in supplement, timeout in compile_generated) replaces
    # the parent object. Older supplement runs quarantined only
    # the .c, leaving a stale android24 parent .o that trips this
    # guard forever (device 2027-01-02: supp-r1-0003-ddb5370a.o,
    # parts compiled). If all 4 parts exist, quarantine the parent
    # .o/.flags here so lib build alone finishes -- no supplement
    # rerun for an already-split chunk.
    for _o in "${objs[@]}"; do
      _base="${_o%.o}"
      if [ -s "$_base-p1.o" ] && [ -s "$_base-p2.o" ] && \
         [ -s "$_base-p3.o" ] && [ -s "$_base-p4.o" ]; then
        mkdir -p "$OUT/quarantine"
        mv "$_o" "$OUT/quarantine/" 2>/dev/null || true
        [ -f "$_o.flags" ] && mv "$_o.flags" "$OUT/quarantine/" 2>/dev/null || true
        echo "app_lib: quarantine split parent $(basename "$_o") (parts p1-p4 present)"
      fi
    done
    collect_objs
    _bad=0; _bad_list=""
    for _o in "${objs[@]}"; do
      if ! grep -qF "target=$TARGET_CFLAGS" "$_o.flags" 2>/dev/null; then
        _bad=$((_bad+1)); _bad_list="$_bad_list $(basename "$_o")"
      fi
    done
    if [ "$_bad" -gt 0 ]; then
      echo "FAIL: $_bad/${#objs[@]} generated objects are not $TARGET_CFLAGS (emutls android24 era):$_bad_list"
      echo "Run first (full generated recompile, resumable): bash tools/compile_generated.sh"
      echo "Then supplement objects: bash tools/supplement_lift.sh /sdcard/Download/Maglev/DevilMayCry5/DevilMayCry5.exe"
      echo "Rollback instead: DMC5_ANDROID_API=24 bash tools/build_app_lib.sh"
      exit 1
    fi
  fi
  # Harvest ONLY the latest unresolved dispatch target (last FATAL
  # in the APK run.log, else last in the Termux entry log) BEFORE
  # linking. Device 2026-12-28: presents=240, AK threads alive,
  # GetDefaultAudioEndpoint OK, then computed jump to 0x14438aabc --
  # not a literal/.pdata start, so no L_ symbol in the lib and the
  # app died FATAL unresolved. Rebuilding the lib alone relinked
  # the same objects and could never fix that; the missing target
  # must be supplement-lifted (mid-function tail alias) from the
  # owner's exe first. Harvesting every historical target from both
  # logs + the accumulated unresolved-targets.txt (170 targets on
  # device) re-demanded long-dead targets and FAILed the lib build
  # even after supplement reported missing=0 defined=513167. Old
  # targets are already defined or irrelevant; only the latest
  # FATAL gates this rebuild. Only runs when that target is
  # actually undefined, so normal rebuilds stay fast.
  # SKIP_SUPPLEMENT=1 opts out (lib then still lacks the symbol).
  if [ "${SKIP_SUPPLEMENT:-0}" != 1 ]; then
    mkdir -p "$OUT"
    # Scan run.log AND run.log.prev: START rotates the crash run to
    # .prev, so harvesting run.log alone missed 0x142518a53 twice
    # (device 2026-12-29, status=134 both runs).
    python3 "$ROOT/tools/harvest_unresolved.py" "$OUT" "$DEST"
    # Switch-case batch: expand the latest FATAL to every jump-table
    # case in its containing function (see switch_case_targets.py),
    # so sibling cases lift in THIS rebuild instead of crashing one
    # per run. Needs the exe; without it only the latest gates (and
    # FAILs below if undefined, as before).
    EXE_PATH="${EXE:-${GAME_DIR:-/sdcard/Download/Maglev/DevilMayCry5}/DevilMayCry5.exe}"
    if [ -s "$OUT/unresolved-targets.txt" ] && [ -f "$EXE_PATH" ]; then
      # All seeds (run + prev + entry last-FATALs), not one quoted
      # blob: each seed expands to its containing function's cases.
      python3 "$ROOT/tools/switch_case_targets.py" "$EXE_PATH" \
          $(cat "$OUT/unresolved-targets.txt") \
        | grep '^0x' > "$OUT/unresolved-targets.txt.tmp" || true
      if [ -s "$OUT/unresolved-targets.txt.tmp" ]; then
        mv "$OUT/unresolved-targets.txt.tmp" "$OUT/unresolved-targets.txt"
        echo "app_lib: switch-case batch targets: $(wc -l < "$OUT/unresolved-targets.txt") (all cases in containing function)"
      else
        rm -f "$OUT/unresolved-targets.txt.tmp"
      fi
    fi
    if [ -s "$OUT/unresolved-targets.txt" ]; then
      # Defined check via herestring, NOT `printf | grep -q`: with
      # 513k defined symbols printf fills the pipe, grep -q exits on
      # first match, printf dies SIGPIPE and pipefail reports the
      # pipeline failed -- defined targets looked missing, supplement
      # ran, verify still FAILed (device 2026-12-28, 52 false
      # missing after supplement missing=0).
      is_defined() { grep -qx "$(printf 'l_%012x' "$1")" <<<"$defined_syms"; }
      defined_syms=$(nm -g --defined-only "${objs[@]}" 2>/dev/null \
        | grep -oiE 'L_[0-9a-f]{12}' | tr 'A-Z' 'a-z' | sort -u || true)
      missing=""
      for t in $(cat "$OUT/unresolved-targets.txt"); do
        is_defined "$t" || missing="$missing $t"
      done
      if [ -n "$missing" ]; then
        EXE_PATH="${EXE:-${GAME_DIR:-/sdcard/Download/Maglev/DevilMayCry5}/DevilMayCry5.exe}"
        [ -f "$EXE_PATH" ] || { echo "FAIL: unresolved targets$missing need supplement lift but exe not found: $EXE_PATH (set EXE= or GAME_DIR=)"; exit 1; }
        echo "app_lib: supplement lift for unresolved:$missing"
        WORKERS="${WORKERS:-2}" bash "$ROOT/tools/supplement_lift.sh" "$EXE_PATH"
        collect_objs
        defined_syms=$(nm -g --defined-only "${objs[@]}" 2>/dev/null \
          | grep -oiE 'L_[0-9a-f]{12}' | tr 'A-Z' 'a-z' | sort -u || true)
        still=""
        for t in $missing; do
          is_defined "$t" || still="$still $t"
        done
        [ -z "$still" ] || { echo "FAIL: supplement did not define:$still (see $OUT/supp-summary.json)"; exit 1; }
        echo "app_lib: supplement defined:$missing"
      else
        echo "app_lib: harvested unresolved targets already defined"
      fi
    fi
  fi
  sym=$(nm -g --defined-only "${objs[@]}" | grep -oiE "L_[0-9a-f]*$ENTRY_RVA\$" | sed -n 1p || true)
  [ -n "$sym" ] || { echo "FAIL: entry symbol for rva $ENTRY_RVA not found"; exit 1; }
  defs="-DDMC5_ENTRY_SYMBOL=\"$sym\""
  srcs="$srcs $ROOT/tools/app_entry.cpp $ROOT/tools/gen_runtime_support.c
        $ROOT/tools/gen_image_map.c $ROOT/tools/gen_import_adapter.cpp"
  echo "app_lib: entry=$sym objects=${#objs[@]}"
fi

# Lib build stamp (git rev + harvested unresolved seeds), printed
# as checkpoint lib_build at START so a device log proves which
# lib ran and which seeds it was built to lift.
STAMP="git-$(git -C "$ROOT" rev-parse --short HEAD 2>/dev/null || echo nogit)"
if [ "$TEST" != 1 ] && [ -s "$OUT/unresolved-targets.txt" ]; then
  STAMP="$STAMP+seeds-$(paste -sd, "$OUT/unresolved-targets.txt")"
fi
defs="$defs -DDMC5_LIB_STAMP=\"$STAMP\""
echo "app_lib: stamp=$STAMP"
# Stamp comes from HEAD at build time (no cache): print the commit
# subject and warn when this clone is behind origin/main or dirty,
# so a stale-clone build is visible in the terminal instead of
# only in the device log after a wasted test (2027-01-02: pull
# done, log stamp still previous commit).
git -C "$ROOT" log -1 --format='app_lib: HEAD %h %s' 2>/dev/null || true
behind=$(git -C "$ROOT" rev-list --count HEAD..origin/main 2>/dev/null || echo 0)
[ "$behind" != 0 ] && echo "app_lib: WARN clone is $behind commit(s) behind origin/main -- git pull first, stamp will be old"
[ -n "$(git -C "$ROOT" status --porcelain 2>/dev/null)" ] && \
  echo "app_lib: WARN working tree dirty -- stamp names HEAD, not the dirty code"
echo "app_lib: target=${TARGET_CFLAGS:-host} runtime_opt=$RUNTIME_OPT generated_opt=$(cat "$OUT/opt-level" 2>/dev/null || echo unknown)"
rt_objs=()
for f in $srcs; do
  o="$WORK/$(basename "$f").o"; rt_objs+=("$o")
  case "$f" in *.c) comp=$CC; std=-std=c11;; *) comp=$CXX; std=-std=c++17;; esac
  echo "app_lib: compile $(basename "$f") opt=$RUNTIME_OPT"
  "$comp" -c -fPIC $TARGET_CFLAGS "$RUNTIME_OPT" -g0 -w -ffunction-sections -fdata-sections -fno-ident -fno-math-errno $std -I"$ROOT/runtime/include" $defs "$f" -o "$o"
done
[ "$TEST" = 1 ] && objs=()

LIBS="-lm -ldl"
# Termux/Android: log.cpp needs liblog.
[ -n "${PREFIX:-}" ] && LIBS="-llog $LIBS"
# -Wl,-s drops .symtab/debug only (size); .dynsym stays, so dlsym of L_*
# symbols and dmc5_app_run still works.
# Size link flags (2027-01-01, lib 950MB): packed Android relocs,
# ICF-fold identical lifted functions (needs -ffunction-sections
# objects; no-op on old objects), gnu hash only, no separate-code
# padding, gc dead runtime sections. L_* exports are gc roots, so
# dlsym dispatch targets stay. GNU ld rejects lld flags, so probe
# by trying size flags first and falling back to the plain link.
linked=0; size_flags_used=""
for size_flags in "-Wl,--pack-dyn-relocs=android -Wl,--icf=all -Wl,--hash-style=gnu -Wl,-z,noseparate-code -Wl,--gc-sections" ""; do
  for extra in "-latomic" ""; do
    # shellcheck disable=SC2086
    if "$CXX" -shared -fPIC $TARGET_CFLAGS -Wl,-Bsymbolic -Wl,-z,defs -Wl,-s $size_flags ${objs[@]+"${objs[@]}"} "${rt_objs[@]}" \
         -o "$WORK/$NAME" $LIBS -lpthread $extra 2>"$WORK/link.log"; then
      linked=1; size_flags_used="$size_flags"; break 2
    fi
  done
done
echo "app_lib: size_flags=${size_flags_used:-none} size_bytes=$(stat -c%s "$WORK/$NAME" 2>/dev/null || echo unknown)"
[ "$linked" = 1 ] || { echo "FAIL: link"; tail -20 "$WORK/link.log"; exit 1; }
# Atomic publish: copy beside, verify size, then rename. A direct
# cp overwrote the destination in place, so Load libs during (or
# after an interrupted) 900MB+ copy could import a partial/old
# mix under the new name with no error anywhere.
# Cost: DEST needs one extra lib-size of free space during the
# copy. A failed cp (ENOSPC) used to leave the partial .tmp
# behind eating that space, so every retry failed the same way
# and only the old libs sat in DEST (device 2027-01-02: "only
# libc++_shared built, libdmc5 did not"). Clean our tmp first,
# check space up front, and never leave a partial tmp.
rm -f "$DEST/$NAME.tmp"
src_size=$(stat -c%s "$WORK/$NAME")
avail_kb=$(df -kP "$DEST" 2>/dev/null | awk 'NR==2 {print $4}')
if [ -n "$avail_kb" ] && [ "$avail_kb" -lt $((src_size / 1024 + 10240)) ]; then
  echo "FAIL: not enough free space in $DEST for atomic publish: need $((src_size / 1048576))MB free, have $((avail_kb / 1024))MB (old lib left in place)"
  exit 1
fi
if ! cp "$WORK/$NAME" "$DEST/$NAME.tmp"; then
  echo "FAIL: copy to $DEST/$NAME.tmp failed (old lib left in place)"
  rm -f "$DEST/$NAME.tmp"; exit 1
fi
dst_size=$(stat -c%s "$DEST/$NAME.tmp")
if [ "$src_size" != "$dst_size" ]; then
  echo "FAIL: copy size mismatch src=$src_size dst=$dst_size (old lib left in place)"
  rm -f "$DEST/$NAME.tmp"; exit 1
fi
if ! mv -f "$DEST/$NAME.tmp" "$DEST/$NAME"; then
  echo "FAIL: rename $DEST/$NAME.tmp -> $DEST/$NAME failed (old lib left in place)"
  rm -f "$DEST/$NAME.tmp"; exit 1
fi
# /sdcard FUSE rename-over can keep the old file's mtime, making a
# fresh lib look unbuilt in a file listing (device 2027-01-02:
# stamp built=09:12, ls showed 08:26). Touch so the listing
# agrees with the stamp; verify the published size too.
touch "$DEST/$NAME" 2>/dev/null || true
final_size=$(stat -c%s "$DEST/$NAME")
if [ "$src_size" != "$final_size" ]; then
  echo "FAIL: published size mismatch src=$src_size dst=$final_size"
  exit 1
fi
# Sidecar so the phone can prove which build sits in DEST without
# starting the game: cat Download/dmc5-app/libdmc5game.stamp.txt
printf 'stamp=%s\nsize=%s\nbuilt=%s\n' "$STAMP" "$dst_size" \
  "$(date '+%Y-%m-%d %H:%M:%S')" > "$DEST/${NAME%.so}.stamp.txt"
# Shared copy is last and warn-only: the game lib above is the
# deliverable, a shared-copy hiccup must not hide its OK line.
if [ -n "${PREFIX:-}" ] && [ -f "$PREFIX/lib/libc++_shared.so" ]; then
  if cp "$PREFIX/lib/libc++_shared.so" "$DEST/"; then
    echo "app_lib: libc++_shared.so copied"
  else
    echo "app_lib: WARN libc++_shared.so copy failed (game lib OK)"
  fi
fi
command -v readelf >/dev/null && readelf -d "$DEST/$NAME" | grep NEEDED || true
# Proof the emutls hot path is gone from the shipped lib.
echo "app_lib: emutls_refs=$(nm -D -u "$DEST/$NAME" 2>/dev/null | grep -c __emutls || true) target=${TARGET_CFLAGS:-host}"
echo "app_lib: OK $DEST/$NAME stamp=$STAMP size=$dst_size"
# Terminal proof both libs + stamp, so "which one built" is
# answered by this listing, not file-manager timestamps.
ls -l "$DEST/$NAME" "$DEST/${NAME%.so}.stamp.txt" \
  ${PREFIX:+"$DEST/libc++_shared.so"} 2>/dev/null || true
cat "$DEST/${NAME%.so}.stamp.txt"
