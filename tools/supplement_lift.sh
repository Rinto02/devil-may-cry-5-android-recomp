#!/usr/bin/env bash
# Owner-local supplement lift: the disasm64 catalog excludes .pdata
# chained-chunk starts, but guest code dispatches to some of them
# (first hit: entry -> 0x144494c50, a .text CRT helper, not .bind /
# not an import thunk). Scan generated C for literal dispatch targets,
# diff against defined L_<va> symbols, lift+compile the missing ones
# as supp-XXXX chunks. Iterates (supp code may reference more).
# Usage: bash tools/supplement_lift.sh /sdcard/Download/DevilMayCry5.exe
set -uo pipefail
EXE="${1:?usage: supplement_lift.sh <DevilMayCry5.exe>}"
[ -f "$EXE" ] || { echo "FAIL: exe not found: $EXE"; exit 1; }
OUT="${LIFT_OUT:-$HOME/dmc5-lift-local}"
GEN="$OUT/generated"; OBJ="$OUT/obj"; LOG="$OUT/logs"
mkdir -p "$GEN" "$OBJ" "$LOG"
# Device 2026-12-28: 8 parallel lifters (each loads the 136MB exe +
# 364k-line catalog) OOM/heat-crashed Termux mid batch-lift, phone
# hot, battery 14%. Default 2 workers; CHUNK stays 1000 so chunks
# already lifted on device resume-skip instead of relifting shifted.
WORKERS="${WORKERS:-2}"; CHUNK="${CHUNK:-1000}"
CC="${CC:-clang}"; command -v "$CC" >/dev/null || CC=cc
ROOT="$(cd "$(dirname "$0")/.." && pwd)"
PC="${PCRECOMP_DIR:-$OUT/pcrecomp}"
# Same include set as compile_generated.sh: generated C includes
# pcrecomp headers (cpu64.h, guest-TEB patched) by bare name, so
# every pcrecomp header dir must be on the path or supp compile
# fails 'cpu64.h file not found' while chunk compile succeeds.
INCLUDES="-I$ROOT/runtime/include -I$GEN -I$OUT"
if [ -d "$PC" ]; then
  while IFS= read -r d; do [ -n "$d" ] && INCLUDES="$INCLUDES -I$d"; done <<EOF
$(find "$PC" -name '*.h' -exec dirname {} \; 2>/dev/null | sort -u | head -20)
EOF
fi
# Supp chunks must compile at the same OPT as main chunks:
# defaulting -O0 here silently left supplement-lifted aliases
# unoptimized while generated_opt reported -Os (audit 2027-01-02).
if [ -z "${OPT:-}" ] && [ -f "$OUT/opt-level" ]; then OPT="$(cat "$OUT/opt-level")"; fi
OPT="${OPT:--O0}"
# Same x86-semantics safety and size flags as compile_generated.sh.
# Without them an optimised supp build may assume no aliasing/no
# signed overflow/no null access and miscompile lifted code.
if [ "$OPT" != "-O0" ]; then
  OPT="$OPT -fno-strict-aliasing -fwrapv -fno-delete-null-pointer-checks -ffp-contract=off"
fi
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
SIZE_CFLAGS="-ffunction-sections -fdata-sections -fno-unwind-tables -fno-asynchronous-unwind-tables -fno-ident -fmerge-all-constants -fno-semantic-interposition"
FLAGS_SIG="v7 cc=$CC opt=$OPT -fPIC -g0 target=$TARGET_CFLAGS size=$SIZE_CFLAGS extra=${EXTRA_CFLAGS:-}"
# Closure can need many rounds (owner run: 1827 -> 652 -> 406 after
# 3 rounds, still missing). Iterate until missing=0, stagnation
# (lifter not emitting requested symbols), or MAX_ROUNDS.
MAX_ROUNDS="${MAX_ROUNDS:-16}"
# On failure still write supp-summary.json (error kinds + log tails)
# so the owner sends one file instead of hunting logs.
write_fail_summary() {  # $1=stop_reason $2=log-glob
  python3 - "$OUT" "$1" "$2" <<'PY'
import collections, glob, json, os, re, sys
out, reason, pat = sys.argv[1], sys.argv[2], sys.argv[3]
try:
    s = json.load(open(os.path.join(out, 'supp-scan.json')))
except OSError:
    s = {}
kinds = collections.Counter(); tails = {}
classify = [
 ('missing_header', r'file not found'),
 ('undeclared_identifier', r'undeclared identifier|use of undeclared'),
 ('unknown_type', r'unknown type name'),
 ('implicit_function', r'implicit declaration of function'),
 ('conflicting_types', r'conflicting types'),
 ('inline_asm', r'unknown token in expression|invalid operand'),
 ('syntax', r'expected .* before|expected expression|expected .;'),
 ('other_error', r'error:'),
]
for lp in sorted(glob.glob(os.path.join(out, 'logs', pat))):
    lines = open(lp, errors='ignore').read().splitlines()
    errs = [l for l in lines if 'error:' in l or 'fatal error' in l]
    if not errs:
        continue
    tails[os.path.basename(lp)] = lines[-15:]
    for line in errs:
        for name, rx in classify:
            if re.search(rx, line):
                kinds[name] += 1
                break
s['supp_objects'] = len(glob.glob(os.path.join(out, 'obj', 'supp-*.o')))
s['error_kinds'] = dict(kinds.most_common())
s['log_tails'] = tails
s['stop_reason'] = reason
json.dump(s, open(os.path.join(out, 'supp-summary.json'), 'w'), indent=2)
print('='*60)
print('VERDICT supplement stop=%s missing=%d defined=%d rounds=%d/%d mid_function=%d' % (
    s.get('stop_reason', reason), s.get('missing', 0), s.get('defined', 0),
    s.get('rounds_run', 0), s.get('max_rounds', 16),
    len(s.get('mid_function') or [])))
for m in (s.get('mid_function') or [])[:20]:
    print('  mid %s inside %s' % (m['target'], m['inside']))
if s.get('missing'):
    print('  missing_sample: ' + ' '.join(s.get('missing_sample') or []))
print('='*60)
PY
  echo "DONE (terminal output above is enough; summary file: $OUT/supp-summary.json)"
}
LIFT=$(find "$PC" -name 'lift64_cpu.py' | head -1)
[ -n "$LIFT" ] || { echo "FAIL: lift64_cpu.py not found under $PC"; exit 1; }
[ -s "$OUT/funcs.txt" ] || { echo "FAIL: $OUT/funcs.txt missing (run lift_pipeline first)"; exit 1; }

# Stale-chunk quarantine (device 2026-12-28): crash-batch chunks
# supp-r1-0213/0214.c (214k mid-function labels, unhashed) stayed in
# generated/, got compiled+linked beside the new hashed chunks and
# ld.lld died on duplicate L_ symbols. Any supp chunk whose defined
# L_ symbols duplicate a kept chunk (main chunk-*.c first, then
# hashed supp, then newest) is moved to quarantine/ with its .o --
# never deleted, never compiled/linked again. Orphan supp .o with
# no .c likewise. Unique symbols in a quarantined chunk reappear
# as missing in the next scan and lift properly if actually needed.
quarantine_stale_supp() {
  python3 - "$OUT" <<'PYEOF'
import glob, os, re, shutil, sys
out = sys.argv[1]
gen, obj, quar = (os.path.join(out, d) for d in ('generated', 'obj', 'quarantine'))
os.makedirs(quar, exist_ok=True)
import json
_cache_p = os.path.join(out, 'supp-quarantine-cache.json')
try: _cache = json.load(open(_cache_p))
except (OSError, ValueError): _cache = {}
def syms(path):
    st = os.stat(path); key = os.path.basename(path)
    ent = _cache.get(key)
    if ent and ent[0] == st.st_size and ent[1] == st.st_mtime_ns:
        return set(ent[2])
    ss = set(re.findall(r'(?m)^[A-Za-z_][\w \*]*\b(L_[0-9a-fA-F]{12})\s*\(',
                        open(path, errors='ignore').read()))
    _cache[key] = [st.st_size, st.st_mtime_ns, sorted(ss)]
    return ss
claimed = set()
for cf in sorted(glob.glob(os.path.join(gen, 'chunk-*.c'))):
    claimed |= syms(cf)
def prio(cf):
    name = os.path.basename(cf)
    hashed = 1 if re.search(r'-r\d+-\d{4}-[0-9a-f]{8}(-p\d+)?\.c$', name) else 0
    return (-hashed, -os.path.getmtime(cf), name)
moved = 0
for cf in sorted(glob.glob(os.path.join(gen, 'supp-*.c')), key=prio):
    ss = syms(cf)
    if ss & claimed:
        base = os.path.basename(cf)[:-2]
        for src in (cf, os.path.join(obj, base + '.o'),
                    os.path.join(obj, base + '.o.flags')):
            if os.path.exists(src):
                shutil.move(src, os.path.join(quar, os.path.basename(src)))
        print('supp quarantine stale duplicate %s (%d dup symbols)' %
              (base, len(ss & claimed)))
        moved += 1
    else:
        claimed |= ss
for of in glob.glob(os.path.join(obj, 'supp-*.o')):
    base = os.path.basename(of)[:-2]
    if not os.path.exists(os.path.join(gen, base + '.c')):
        shutil.move(of, os.path.join(quar, os.path.basename(of)))
        print('supp quarantine orphan object %s' % base)
        moved += 1
try: json.dump(_cache, open(_cache_p, 'w'))
except OSError: pass
if moved:
    print('supp quarantine total=%d (in %s, not deleted)' % (moved, quar))
PYEOF
}

run_scan() {
  # Missing = literal dispatch targets in generated C with no L_ symbol.
  python3 - "$OUT" "$EXE" <<'PY'
import glob, json, os, re, struct, subprocess, sys
out, exe = sys.argv[1], sys.argv[2]
targets = set(); consts = set()
pat = re.compile(r'dispatch(?:_jmp)?\s*\([^)]*?(0x[0-9a-fA-F]+)')
# Address-taken constants (lea function pointer stored/passed, later
# called indirectly) never appear as dispatch literals; collect
# every hex constant, filter to executable sections after PE parse.
cpat = re.compile(r'0x(14[0-9a-fA-F]{7,9})(?![0-9a-fA-F])')
# Per-file scan cache (device 2026-12-27 auto-closure rounds):
# rescanning every generated chunk + nm over every object + the
# 136MB exe on every round made each round minutes before the game
# even restarted. Stamp = size:mtime_ns; only changed files rescan.
_cache_path = os.path.join(out, 'supp-scan-cache.json')
try:
    _cache = json.load(open(_cache_path))
except (OSError, ValueError):
    _cache = {}
_files = _cache.setdefault('files', {})
_objs = _cache.setdefault('objs', {})
for cf in glob.glob(os.path.join(out, 'generated', '*.c')):
    st = os.stat(cf)
    key = os.path.basename(cf)
    ent = _files.get(key)
    if ent and len(ent) > 3 and ent[0] == st.st_size and ent[1] == st.st_mtime_ns:
        targets.update(ent[2]); consts.update(ent[3])
        continue
    t = open(cf, errors='ignore').read()
    found = sorted({int(m.group(1), 16) for m in pat.finditer(t)})
    cfound = sorted({int(m.group(1), 16) for m in cpat.finditer(t)})
    _files[key] = [st.st_size, st.st_mtime_ns, found, cfound]
    targets.update(found); consts.update(cfound)
# Explicit known first miss + owner extras.
targets.add(0x144494c50)
for x in os.environ.get('EXTRA_TARGETS', '').split():
    targets.add(int(x, 16))
# Runtime-harvested indirect/mid target: computed jumps (jump
# tables, vtable-ish thunks) never appear as literals in generated
# C, so literal scan alone cannot close them (dispatch 2611162 ->
# 0x14251067b). ONLY the latest FATAL target is harvested (last in
# APK run.log, else last in entry log, else last line appended to
# unresolved-targets.txt by link_entry auto-closure). Harvesting
# every historical target (170 on device 2026-12-28) re-demanded
# long-dead targets and FAILed the lib build after supplement had
# already reported missing=0. APK runs write run.log, not
# entry.log: unresolved 0x14438aabc existed only in the APK log.
# Seeds: last FATAL of EACH log (run, run.prev, entry) + every
# token build_app_lib harvested/expanded into unresolved-targets.txt
# + guest caller addresses from unresolved_stack. Device 2026-12-29:
# prev target 0x142518a53 lifted and loading advanced presents
# 2220->2580, then a NEW function target 0x1426f04e2 crashed --
# seeding only the single latest target makes every new function
# cost a crash+rebuild. Batching recent seeds + their callers'
# containing functions lifts the upcoming paths in one pass.
# Defined seeds cost nothing (filtered below).
_seeds = []
def _add_seed(v):
    v = int(v, 16) if isinstance(v, str) else v
    if v not in _seeds:
        _seeds.append(v)
_app_log = os.environ.get('APP_LOG', '/sdcard/Download/dmc5-app/run.log')
for _elog in (_app_log, _app_log + '.prev',
              os.path.join(out, 'link-logs', 'entry.log')):
    if os.path.exists(_elog):
        _text = open(_elog, errors='ignore').read()
        _hits = re.findall(
            r'unresolved dispatch(?:_jmp)? target=(0x[0-9a-fA-F]+)', _text)
        if _hits:
            _add_seed(_hits[-1])
        for _line in _text.splitlines():
            if 'unresolved_stack' in _line:
                for _m in re.findall(r'(0x14[0-9a-fA-F]{7,9})\*', _line):
                    _add_seed(_m)
_harv = os.path.join(out, 'unresolved-targets.txt')
if os.path.exists(_harv):
    for _tok in open(_harv, errors='ignore').read().split():
        if re.fullmatch(r'0x[0-9a-fA-F]+', _tok):
            _add_seed(_tok)
_seeds = _seeds[:64]
for _s in _seeds:
    targets.add(_s)
if _seeds:
    print('supp unresolved seeds=%d %s' % (
        len(_seeds), ' '.join(hex(s) for s in _seeds[:8])))
    # Switch-case batch per seed (device 2026-12-28/29): expand
    # EVERY seed/caller to all jump-table entries in its containing
    # function, plus address-taken constants inside that range.
    _tool = os.path.join(os.environ.get('ROOT', '.'), 'tools',
                         'switch_case_targets.py')
    if os.path.exists(_tool):
        _r = subprocess.run(
            ['python3', _tool, exe] + [hex(s) for s in _seeds],
            capture_output=True, text=True)
        _fns = []; _cases = 0
        for _line in _r.stdout.splitlines():
            if _line.startswith('# fn '):
                _p = _line.split()
                _fns.append((int(_p[2], 16), int(_p[3], 16)))
            elif _line.startswith('0x'):
                _v = int(_line, 16)
                if _v not in targets:
                    targets.add(_v); _cases += 1
        for _lo, _hi in _fns:
            for _v in consts:
                if _lo < _v < _hi and _v not in targets:
                    targets.add(_v); _cases += 1
        if _fns:
            print('supp switch_batch fns=%d cases_added=%d'
                  % (len(_fns), _cases))
defined = set()
for of in sorted(glob.glob(os.path.join(out, 'obj', '*.o'))):
    st = os.stat(of)
    key = os.path.basename(of)
    ent = _objs.get(key)
    if ent and ent[0] == st.st_size and ent[1] == st.st_mtime_ns:
        defined.update(ent[2])
        continue
    nm = subprocess.run(['nm', '-g', '--defined-only', of],
                        capture_output=True, text=True)
    found = sorted({int(m.group(1), 16) for m in
                    re.finditer(r'\bL_([0-9a-fA-F]{12})\b', nm.stdout)})
    _objs[key] = [st.st_size, st.st_mtime_ns, found]
    defined.update(found)
try:
    json.dump(_cache, open(_cache_path, 'w'))
except OSError:
    pass
missing = []  # computed after .pdata parse below (all-pdata targets)
# Sizes from .pdata begin/end when present, else gap to next known start.
data = open(exe, 'rb').read()
nt = struct.unpack_from('<I', data, 0x3c)[0]
coff = nt + 4; nsec = struct.unpack_from('<H', data, coff + 2)[0]
opt = coff + 20; opt_size = struct.unpack_from('<H', data, coff + 16)[0]
base = struct.unpack_from('<Q', data, opt + 24)[0]
secs = []
for i in range(nsec):
    s = opt + opt_size + i * 40
    vs, va, rs, rp = struct.unpack_from('<IIII', data, s + 8)
    chars = struct.unpack_from('<I', data, s + 36)[0]
    secs.append((va, vs, rp, rs, chars))
def rva_off(rva):
    for va, vs, rp, rs, _ch in secs:
        if va <= rva < va + max(vs, rs): return rp + (rva - va)
    return None
exc_rva, exc_sz = struct.unpack_from('<II', data, opt + 112 + 3 * 8)
sizes = {}
o = rva_off(exc_rva)
if o is not None:
    for i in range(exc_sz // 12):
        b, e, _u = struct.unpack_from('<III', data, o + 12 * i)
        if b and e > b: sizes[base + b] = e - b
# Pre-closure (device 2026-12-27: auto-closure round 37, each round
# restarts the game ~80s to reach one new computed target): every
# .pdata function/chunk start is a possible computed dispatch target
# (vtable/jump-table/thunk), so lift ALL undefined .pdata starts in
# this one pass instead of discovering them one restart at a time.
# SUPP_ALL_PDATA=0 restores literal+harvested-only scan.
if os.environ.get('SUPP_ALL_PDATA', '1') != '0':
    targets.update(sizes)
# Batch closure (device 2026-12-28: auto-closure lifted ONE computed
# target per ~60s game restart -- 0x142b603d5, 0x14449a220,
# 0x1444acae0 -- because vtable/function-pointer targets appear
# neither as dispatch literals nor as .pdata starts: leaf functions
# have no unwind entry). Lift every reachable candidate in THIS
# pass: (a) qwords in non-exec sections pointing into exec sections
# (vtables, callback tables, RTTI), (b) address-taken constants in
# generated C pointing into exec sections. Undefined ones lift now;
# defined ones cost nothing. SUPP_BATCH_TARGETS=0 restores old scan.
_batch = 0
if os.environ.get('SUPP_BATCH_TARGETS', '1') != '0':
    _exec = [(base + va, base + va + max(vs, rs))
             for va, vs, rp, rs, ch in secs if ch & 0x20000000]
    def _in_exec(v):
        return any(lo <= v < hi for lo, hi in _exec)
    # Root of the 2026-12-28 crash: most exec-pointing consts/qwords
    # are mid-function basic-block labels (lea/jump-table entries),
    # not function starts -- batch added >214k of them (supp-r1-0214
    # chunks of 1000 in the device screenshot), an impossible lift.
    # A real leaf/vtable target starts outside every .pdata range
    # (.pdata starts are already targets above). Mid-function
    # candidates are skipped here; if guest code actually dispatches
    # to one, runtime harvest + mid-alias handles that single target.
    import bisect as _bb
    _pd = sorted(sizes)
    def _inside_pdata(v):
        i = _bb.bisect_right(_pd, v) - 1
        return i >= 0 and _pd[i] < v < _pd[i] + sizes[_pd[i]]
    _skipped_mid = 0
    for v in consts:
        if _in_exec(v) and v not in targets:
            if _inside_pdata(v):
                _skipped_mid += 1; continue
            targets.add(v); _batch += 1
    for va, vs, rp, rs, ch in secs:
        if ch & 0x20000000 or not rs:
            continue
        blob = data[rp:rp + rs]
        for off in range(0, len(blob) - 7, 8):
            v = struct.unpack_from('<Q', blob, off)[0]
            if _in_exec(v) and v not in targets:
                if _inside_pdata(v):
                    _skipped_mid += 1; continue
                targets.add(v); _batch += 1
    print('supp batch_skipped_mid=%d (mid-function labels, not starts)' % _skipped_mid)
print('supp batch_targets=%d (vtable/const candidates added)' % _batch)
# SPLIT_SWITCHES=1: every .text switch case, each cut at the next entry
# (tools/switch_split.py), so later cases never cost a crash each.
_pieces = {}
if os.environ.get('SPLIT_SWITCHES') == '1':
    sys.path.insert(0, os.path.join(os.environ.get('ROOT', '.'), 'tools'))
    import switch_split
    _pieces = switch_split.pieces(data)
    targets.update(_pieces)
    print('supp split_switches entries=%d code_mb=%.1f'
          % (len(_pieces), sum(_pieces.values()) / 1e6))
missing = sorted(t for t in targets
                 if t not in defined and 0x140001000 <= t < 0x145200000)
# Mid-function targets (jump-table / bnd-jcc labels inside a defined
# .pdata function, e.g. 0x144491d82 inside 0x144491d40, reached at
# runtime dispatch #19) MUST get entry aliases: dispatch resolves
# L_<va> symbols only, so classifying them complete_with_mid left
# them unresolved. Lift each as its own entry function covering
# exactly the containing function's tail (target..containing_end);
# entering mid-function with the guest ctx is precisely what the
# original jump does (prologue already ran / is intentionally
# skipped by the jump). They stay in `missing` until the alias
# symbol is defined; supplement is never complete with unaliased mid.
import bisect as _bis
_starts = sorted(sizes)
def _containing(t):
    i = _bis.bisect_right(_starts, t) - 1
    if i >= 0:
        b = _starts[i]
        if b < t < b + sizes[b] and b in defined:
            return b
    return None
mid = [(t, _containing(t)) for t in missing]
mid_function = [(t, c) for t, c in mid if c]
mid_map = dict(mid_function)
# missing keeps mid targets: they are lifted as tail-entry aliases.
known = sorted(defined | set(sizes))
import bisect
lines = []
for t in missing:
    sz = sizes.get(t)
    if t in _pieces:
        sz = _pieces[t]
    elif t in mid_map:
        c = mid_map[t]
        sz = (c + sizes[c]) - t  # exact tail to containing end
    if not sz:
        i = bisect.bisect_right(known, t)
        sz = (known[i] - t) if i < len(known) else 0x1000
        sz = max(16, min(sz, 0x10000))
    lines.append('0x%X %x sub_%X' % (t, sz, t))
open(os.path.join(out, 'supp-missing.txt'), 'w').write(
    '\n'.join(lines) + ('\n' if lines else ''))
# funcs-supp.txt = catalog + missing (lifter boundary table).
cat = open(os.path.join(out, 'funcs.txt')).read()
open(os.path.join(out, 'funcs-supp.txt'), 'w').write(
    cat + ('\n'.join(lines) + '\n' if lines else ''))
json.dump({'round_targets': len(targets), 'defined': len(defined),
           'missing': len(missing),
           'missing_sample': [hex(t) for t in missing[:20]],
           'exact_144494c50_defined': 0x144494c50 in defined,
           'mid_function': [{'target': hex(t), 'inside': hex(c)}
                            for t, c in mid_function]},
          open(os.path.join(out, 'supp-scan.json'), 'w'), indent=2)
print('supp scan: targets=%d defined=%d missing=%d mid_function=%d exact_144494c50=%s' %
      (len(targets), len(defined), len(missing), len(mid_function),
       'defined' if 0x144494c50 in defined else 'MISSING'))
PY
}
export OUT EXE LIFT INCLUDES FLAGS_SIG CC OPT SIZE_CFLAGS SUPP_EXISTING_ONLY ROOT TARGET_CFLAGS
compile_supp() {  # $1=glob under generated (default all supp)
SUPP_GLOB="${1:-supp-*.c}"; export SUPP_GLOB
# Same RECOMP_TODO postprocess as compile_generated.sh (bnd jcc,
# div/idiv128+narrow, pmulld reg+mem); only changed supp chunks
# lose their stamp.
python3 "$ROOT/tools/postprocess_generated.py" "$GEN" "$OBJ" 'supp-*.c' || exit 1
# Compile supp chunks at $OPT -fPIC (cpu64.h already TEB-patched),
# same flags/includes/stamp as compile_generated.sh. Skip only
# stamp-matching objects; compile via .tmp so a failed compile
# never leaves a partial .o that a rerun would skip.
echo "supp compile: chunks_total=$(ls "$GEN"/$SUPP_GLOB 2>/dev/null | wc -l) workers=$WORKERS (stamp-matching resume-skip)"
if ! ls "$GEN"/$SUPP_GLOB | xargs -P "$WORKERS" -I{} bash -c '
  cf="$1"; base=$(basename "$cf" .c)
  if [ "${SUPP_EXISTING_ONLY:-0}" = 1 ] && [ ! -s "$OUT/obj/$base.o" ]; then exit 0; fi
  if [ -s "$OUT/obj/$base.o" ] && \
     [ "$(cat "$OUT/obj/$base.o.flags" 2>/dev/null)" = "$FLAGS_SIG" ]; then
    exit 0
  fi
  compile_one() {  # $1=c file $2=base; abort -> split into parts
    # shellcheck disable=SC2086
    "$CC" -c $OPT -fPIC -g0 -w -ferror-limit=20 $TARGET_CFLAGS $SIZE_CFLAGS $INCLUDES ${EXTRA_CFLAGS:-} \
      "$1" -o "$OUT/obj/$2.o.tmp" > "$OUT/logs/$2-compile.log" 2>&1
    rc=$?
    if [ $rc -ge 128 ]; then
      # Compiler killed (OOM rc=134 on device): same TU will abort
      # again. Split at L_ boundaries into 4 smaller TUs, compile
      # serially, quarantine the original so it never retries.
      parts=$(python3 "$ROOT/tools/split_supp_chunk.py" "$1" 4) || parts=""
      if [ -n "$parts" ]; then
        echo "compile abort $2 rc=$rc; split into $(echo "$parts" | wc -l) parts"
        mkdir -p "$OUT/quarantine"
        mv "$1" "$OUT/quarantine/" 2>/dev/null || true
        # Drop the stale parent object too: parts replace it, and a
        # leftover android24-era parent .o trips the build_app_lib
        # TLS guard (device 2027-01-02: supp-r1-0003-ddb5370a.o).
        rm -f "$OUT/obj/$2.o.tmp" "$OUT/obj/$2.o" "$OUT/obj/$2.o.flags"
        ok=1
        for pf in $parts; do
          pb=$(basename "$pf" .c)
          compile_one "$pf" "$pb" || ok=0
        done
        [ $ok -eq 1 ] && return 0
        return 1
      fi
    fi
    if [ $rc -ne 0 ] || [ ! -s "$OUT/obj/$2.o.tmp" ]; then
      rm -f "$OUT/obj/$2.o.tmp"
      echo "FAIL compile $2 rc=$rc (see logs/$2-compile.log)"
      return 1
    fi
    mv "$OUT/obj/$2.o.tmp" "$OUT/obj/$2.o"
    printf "%s\n" "$FLAGS_SIG" > "$OUT/obj/$2.o.flags"
    echo "compiled $2"
  }
  compile_one "$cf" "$base" || exit 1
' _ {}; then
  echo "FAIL: supplement compile round $round"
  for lf in "$LOG"/supp-*-compile.log; do
    grep -q 'error:' "$lf" 2>/dev/null || continue
    echo "--- tail $lf"; tail -15 "$lf"
  done
  write_fail_summary compile_fail 'supp-*-compile.log'
  exit 1
fi
}
# Existing supp chunks may carry postprocessable TODOs even when
# missing=0 already (closure done): postprocess+compile them too,
# only stamp-invalidated (changed) ones actually rebuild.
quarantine_stale_supp
if ls "$GEN"/supp-*.c >/dev/null 2>&1; then SUPP_EXISTING_ONLY=1 compile_supp; fi
PREV_MISSING=-1; PREV_DEFINED=-1; ROUNDS_RUN=0; NO_PROGRESS=0
for round in $(seq 1 "$MAX_ROUNDS"); do
  run_scan
  MISSING=$(wc -l < "$OUT/supp-missing.txt")
  DEFINED=$(python3 -c "import json,sys; print(json.load(open(sys.argv[1]))['defined'])" "$OUT/supp-scan.json")
  ROUNDS_RUN=$round
  echo "supplement round $round/$MAX_ROUNDS: missing=$MISSING defined=$DEFINED"
  [ "$MISSING" -eq 0 ] && break
  if [ "$MISSING" -eq "$PREV_MISSING" ] && [ "$DEFINED" -eq "$PREV_DEFINED" ]; then
    NO_PROGRESS=1
    echo "STOP: no progress (missing/defined unchanged); lifter is not emitting some requested symbols - see missing_sample in summary"
    break
  fi
  PREV_MISSING=$MISSING; PREV_DEFINED=$DEFINED
  rm -f "$OUT"/suppchunk-*
  split -l "$CHUNK" -d -a 4 "$OUT/supp-missing.txt" "$OUT/suppchunk-"
  # Every round gets its own prefix. Reusing supp-0000 across runs
  # made the lift skip check reuse stale C for a shifted missing
  # list (owner run: 1827 missing, supp-0000/0001 already existed
  # with the old 1175, so 652 targets were never lifted that round).
  SUPP_PREFIX="supp-r$round"
  TOTAL_CHUNKS=$(ls "$OUT"/suppchunk-* | wc -l)
  echo "supp progress: missing_total=$MISSING chunks_total=$TOTAL_CHUNKS chunk_size=$CHUNK workers=$WORKERS (finished chunks resume-skip)"
  rm -f "$GEN"/supp-*.c.tmp.* "$OUT/.supp-done-count"
  echo 0 > "$OUT/.supp-done-count"
  export OUT EXE LIFT INCLUDES FLAGS_SIG CC SUPP_PREFIX TOTAL_CHUNKS
  if ! ls "$OUT"/suppchunk-* | xargs -P "$WORKERS" -I{} bash -c '
    cf="$1"; base="$SUPP_PREFIX-$(basename "$cf" | sed "s/suppchunk-//")"
    out_c="$OUT/generated/$base.c"
    progress() {  # atomic counter via mkdir lock; prints done/total
      while ! mkdir "$OUT/.supp-count.lock" 2>/dev/null; do sleep 0.05; done
      n=$(( $(cat "$OUT/.supp-done-count" 2>/dev/null || echo 0) + 1 ))
      echo "$n" > "$OUT/.supp-done-count"; rmdir "$OUT/.supp-count.lock"
      echo "supp progress: chunks $n/$TOTAL_CHUNKS $1 $base"
    }
    # Skip lift only if existing C defines EVERY requested symbol;
    # an existing file for a shifted chunk list is stale, not done.
    if [ -s "$out_c" ]; then
      complete=1
      for a in $(awk "{print \$1}" "$cf"); do
        name=$(printf "L_%012x" "$a")
        grep -qi "void $name(" "$out_c" || { complete=0; break; }
      done
      [ "$complete" -eq 1 ] && { progress resume-skip; exit 0; }
      hash=$(cksum "$cf" | awk "{printf \"%08x\", \$1}")
      base="$base-$hash"; out_c="$OUT/generated/$base.c"
      if [ -s "$out_c" ]; then
        complete=1
        for a in $(awk "{print \$1}" "$cf"); do
          name=$(printf "L_%012x" "$a")
          grep -qi "void $name(" "$out_c" || { complete=0; break; }
        done
        [ "$complete" -eq 1 ] && { progress resume-skip; exit 0; }
      fi
      echo "stale supp C for $cf; lifting to $base.c"
    fi
    addrs=$(awk "{print \$1}" "$cf" | tr "\n" " ")
    # Atomic: lift to .tmp, rename on success. Termux crash/OOM mid
    # lift leaves only a .tmp (ignored by compile glob), never a
    # partial .c that a rerun would compile or skip as done.
    tmp_c="$out_c.tmp.$$"
    timeout 600 python3 "$LIFT" "$EXE" "$OUT/funcs-supp.txt" "$tmp_c" $addrs \
      > "$OUT/logs/$base.log" 2>&1 || { rm -f "$tmp_c"; echo "FAIL lift $base"; exit 1; }
    mv "$tmp_c" "$out_c"
    progress lifted
  ' _ {}; then
    echo "FAIL: supplement lift round $round"
    for lf in "$LOG"/supp-*.log; do
      case "$lf" in *-compile.log) continue;; esac
      echo "--- tail $lf"; tail -15 "$lf"
    done
    write_fail_summary lift_fail 'supp-*.log'
    exit 1
  fi
  quarantine_stale_supp
  if [ "${SPLIT_SWITCHES:-0}" = 1 ]; then
    python3 "$ROOT/tools/jumps_to_trampoline.py" "$GEN"/supp-r$round*.c
  fi
  SUPP_EXISTING_ONLY=0 compile_supp "supp-r$round*.c"
done
# Final rescan: summary must reflect post-lift state, not the
# pre-lift scan of the last round.
run_scan
python3 - "$OUT" "$ROUNDS_RUN" "$MAX_ROUNDS" "$NO_PROGRESS" <<'PY'
import glob, json, os, sys
out = sys.argv[1]
s = json.load(open(os.path.join(out, 'supp-scan.json')))
s['supp_objects'] = len(glob.glob(os.path.join(out, 'obj', 'supp-*.o')))
s['rounds_run'] = int(sys.argv[2]); s['max_rounds'] = int(sys.argv[3])
s['no_progress'] = bool(int(sys.argv[4]))
s['stop_reason'] = ('complete' if s['missing'] == 0 and not s.get('mid_function') else
                    'no_progress' if s['no_progress'] else 'missing_remain')
json.dump(s, open(os.path.join(out, 'supp-summary.json'), 'w'), indent=2)
print('='*60)
print('VERDICT supplement stop=%s missing=%d defined=%d rounds=%d/%d mid_function=%d' % (
    s['stop_reason'], s['missing'], s['defined'],
    s['rounds_run'], s['max_rounds'],
    len(s.get('mid_function') or [])))
for m in (s.get('mid_function') or [])[:20]:
    print('  mid %s inside %s' % (m['target'], m['inside']))
if s.get('missing'):
    print('  missing_sample: ' + ' '.join(s.get('missing_sample') or []))
print('='*60)
PY
echo "DONE (terminal output above is enough; summary file: $OUT/supp-summary.json)"
echo "Next: ENTRY_CALL=1 EXE=$EXE bash tools/link_entry.sh"
