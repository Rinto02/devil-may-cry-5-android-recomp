#!/usr/bin/env python3
import sys
from pathlib import Path
sys.path.insert(0, str(Path(__file__).resolve().parent.parent / "tools"))
from import_matrix import build_matrix

m = build_matrix()
s = m["summary"]
assert s["pinned_sha256"] == "1ba17bb03b4666be03e42fe04f214bea23898765a2d37934da73b045320ac6d5", s
assert s["total_imports"] == 553, s
# referenced/instruction counts need the local (untracked) IAT map; without
# it they are honestly None, never fabricated.
assert s["referenced"] in (None, 553), s
assert s["implemented_exact_pairs"] >= 30, s
assert s["referenced_not_implemented"] in (None, 553 - s["implemented_exact_pairs"]), s
assert all(r["path_class"] == "unknown" for r in m["imports"])
assert all("iat_rva" not in r for r in m["imports"])  # no addresses committed
if s["referenced"] is not None:
    top = m["imports"][0]
    assert top["name"] == "LeaveCriticalSection" and top["implemented"], top
print("import matrix test OK:", s)
