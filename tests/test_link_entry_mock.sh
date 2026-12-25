#!/usr/bin/env bash
set -euo pipefail
TMP=$(mktemp -d); trap 'rm -rf "$TMP"' EXIT
mkdir -p "$TMP/obj" "$TMP/generated" "$TMP/pcrecomp"
cat > "$TMP/generated/chunk-0000.c" <<'EOF'
#define RECOMP_TODO(x) ((void)0)
__attribute__((weak)) int helper_ext(void);
void sub_144492134(void *cpu) { (void)cpu; RECOMP_TODO(div); }
int use_it(void) { return helper_ext(); }
EOF
printf '#define RECOMP_TODO(x) ((void)0)\n' > "$TMP/pcrecomp/cpu64.h"
cc -c -O0 -fPIC "$TMP/generated/chunk-0000.c" -o "$TMP/obj/chunk-0000.o"
printf 'v2 cc=cc opt=-O0 -fPIC -g0 extra=\n' > "$TMP/obj/chunk-0000.o.flags"
# ENTRY_CALL=1: harness must build (unistd/_exit) and actually run.
ENTRY_CALL=1 LIFT_OUT="$TMP" bash tools/link_entry.sh > "$TMP/out.txt"
! grep -q 'WARNING:.*lack -fPIC' "$TMP/out.txt"
python3 - "$TMP/link-summary.json" <<'PY'
import json, sys
s = json.load(open(sys.argv[1]))
assert s['link_rc'] == 0, s
assert s['harness_rc'] == '0', s
assert any('entry_call=returned' in l for l in s['entry_log']), s
assert s['entry_candidates'], s
assert s['undefined_unique'] >= 1, s
assert s['todo_kinds']['div'] >= 1, s
assert 'RECOMP_TODO' in s['todo_macro_def'], s
print('link_entry mock OK', s['entry_candidates'], s['undefined_top'])
PY
