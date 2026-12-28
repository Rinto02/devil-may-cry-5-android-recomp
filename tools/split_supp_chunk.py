#!/usr/bin/env python3
"""Split a generated supp chunk into smaller TUs after compiler abort.

Device 2026-12-28: clang aborted (rc=134, OOM) compiling stale
1000-function supp chunks; retrying the same TU never succeeds.
Split at top-level L_<va> function boundaries, preserving the
preamble (includes/decls) in every part. Prints part paths.
Usage: split_supp_chunk.py <chunk.c> <parts>
"""
import os
import re
import sys

src, nparts = sys.argv[1], int(sys.argv[2])
text = open(src, errors='ignore').read()
# Top-level L_ definitions: start of line, brace-balanced body.
starts = [m.start() for m in re.finditer(r'(?m)^[A-Za-z_][\w \*]*\bL_[0-9a-fA-F]{12}\s*\(', text)]
if len(starts) < 2:
    sys.exit(1)
preamble = text[:starts[0]]
funcs = []
for i, s in enumerate(starts):
    e = starts[i + 1] if i + 1 < len(starts) else len(text)
    funcs.append(text[s:e])
base = src[:-2] if src.endswith('.c') else src
per = (len(funcs) + nparts - 1) // nparts
parts = []
for k in range(nparts):
    chunk = funcs[k * per:(k + 1) * per]
    if not chunk:
        break
    path = '%s-p%d.c' % (base, k + 1)
    tmp = path + '.tmp'
    with open(tmp, 'w') as f:
        f.write(preamble)
        f.write(''.join(chunk))
    os.replace(tmp, path)
    parts.append(path)
print('\n'.join(parts))
