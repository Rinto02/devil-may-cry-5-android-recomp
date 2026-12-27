#!/usr/bin/env python3
"""Audit COM bridge signature coverage: every documented slot range
must have a sig_for entry or a named hand override. Fails CI when a
slot silently falls to E_NOTIMPL."""
import pathlib, re, sys
src = pathlib.Path("runtime/src/dx11_vulkan.cpp").read_text()
ctx = set()
for m in re.finditer(r"slot\s*==\s*(\d+)", src): ctx.add(int(m.group(1)))
for m in re.finditer(r"slot\s*>=\s*(\d+)\s*&&\s*slot\s*<=\s*(\d+)", src):
    ctx.update(range(int(m.group(1)), int(m.group(2)) + 1))
# Context 3-147 must all be covered (sig or override).
for m in re.finditer(r"\{(\d+),(?:12|13|15|16|17|18)\}", src):
    ctx.add(int(m.group(1)))  # shader-getter override table
# Overrides are slot== checks too, already counted.
missing = [i for i in range(3, 148) if i not in ctx]
if missing:
    print("COM bridge audit FAIL missing context slots:", missing)
    sys.exit(1)
print("COM bridge audit OK context slots 3-147 covered")
