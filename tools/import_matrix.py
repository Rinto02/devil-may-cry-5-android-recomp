#!/usr/bin/env python3
"""Reconcile pinned census imports + shim registry (+ optional local IAT map).

Metadata only: reads census-real-exe.json (stripped: file identity + imported
API names) and register_shim("dll","name") literals in runtime/src/*.cpp.
The per-function IAT reference map is game-derived address data: it is
regenerated locally from the player's own copy (tools/census.py --iat-refs +
tools/iat_function_report.py), kept untracked, and only read here if present
at docs/iat-function-map.json or $DMC5_IAT_MAP. No exe bytes, no addresses
are written to the committed matrix.
Classification is static evidence, not reachability proof:
  referenced   = IAT slot has >=1 instruction reference in scanned code
  implemented  = exact dll+symbol pair registered in runtime sources
  path_class   = unknown for every import until caller paths are traced
"""
import json, os, re, sys
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent

def registered_pairs(root=ROOT):
    pairs = set()
    for src in sorted((root / "runtime/src").glob("*.cpp")):
        text = src.read_text(errors="replace")
        for dll, name in re.findall(r'register_shim\("([^"]+)",\s*"([^"]+)"', text):
            pairs.add((dll.lower(), name))
        # CRT loop: for (const char* dll : {"a.dll", "b.dll"}) register_shim(dll, "x")
        for block in re.findall(r'for \(const char\* dll : \{([^}]+)\}\) \{([^}]+)\}', text, re.S):
            dlls = re.findall(r'"([^"]+)"', block[0])
            names = re.findall(r'register_shim\(dll,\s*"([^"]+)"', block[1])
            for d in dlls:
                for n in names:
                    pairs.add((d.lower(), n))
    return pairs

def build_matrix(root=ROOT):
    census = json.loads((root / "census-real-exe.json").read_text())
    iat_path = Path(os.environ.get("DMC5_IAT_MAP",
                                   root / "docs/iat-function-map.json"))
    iat = json.loads(iat_path.read_text()) if iat_path.exists() else None
    refs = ({(r["dll"].lower(), r["name"]): r
             for r in iat["api_function_counts"]} if iat else {})
    reg = registered_pairs(root)
    rows = []
    for source in ("imports", "delay_imports"):
        for dll, names in census[source].items():
            for name in names:
                r = refs.get((dll.lower(), name), {})
                rows.append({
                    "dll": dll, "name": name, "source": source,
                    "instruction_references": (r.get("instruction_reference_count")
                                               if iat else None),
                    "attributed_functions": (r.get("function_count")
                                             if iat else None),
                    "referenced": (r.get("instruction_reference_count", 0) > 0
                                   if iat else None),
                    "implemented": (dll.lower(), name) in reg,
                    "path_class": "unknown",  # until caller tracing (Phase B.3)
                })
    rows.sort(key=lambda x: (-(x["instruction_references"] or 0), x["dll"].lower(), x["name"]))
    summary = {
        "pinned_sha256": census["file"]["sha256"],
        "total_imports": len(rows),
        "referenced": (sum(r["referenced"] for r in rows) if iat else None),
        "implemented_exact_pairs": sum(r["implemented"] for r in rows),
        "referenced_not_implemented": (sum(r["referenced"] and not r["implemented"] for r in rows) if iat else None),
        "registered_pairs_total": len(reg),
        "iat_total_instruction_references": (iat["summary"]["total_instruction_references"] if iat else None),
        "iat_slots_with_no_function_attribution": (iat["summary"]["slots_with_no_function_attribution"] if iat else None),
        "note": "Static classification only; reference != reachable, "
                "registered != semantics-validated, path_class unknown until traced.",
    }
    return {"schema": "dmc5-recomp-import-matrix/1", "summary": summary, "imports": rows}

if __name__ == "__main__":
    m = build_matrix()
    out = ROOT / "docs/import-matrix.json"
    out.write_text(json.dumps(m, indent=1) + "\n")
    print(json.dumps(m["summary"], indent=1))
    print("wrote", out.relative_to(ROOT))
