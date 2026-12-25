#!/usr/bin/env python3
"""Reconcile pinned census imports + IAT reference map + shim registry.

Metadata only: reads census-real-exe.json, docs/iat-function-map.json and
register_shim("dll","name") literals in runtime/src/*.cpp. No exe bytes.
Classification is static evidence, not reachability proof:
  referenced   = IAT slot has >=1 instruction reference in scanned code
  implemented  = exact dll+symbol pair registered in runtime sources
  path_class   = unknown for every import until caller paths are traced
"""
import json, re, sys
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
    iat = json.loads((root / "docs/iat-function-map.json").read_text())
    refs = {(r["dll"].lower(), r["name"]): r for r in iat["api_function_counts"]}
    reg = registered_pairs(root)
    rows = []
    for source in ("imports", "delay_imports"):
        for dll, names in census[source].items():
            for name in names:
                r = refs.get((dll.lower(), name), {})
                rows.append({
                    "dll": dll, "name": name, "source": source,
                    "iat_rva": r.get("iat_rva"),
                    "instruction_references": r.get("instruction_reference_count", 0),
                    "attributed_functions": r.get("function_count", 0),
                    "referenced": r.get("instruction_reference_count", 0) > 0,
                    "implemented": (dll.lower(), name) in reg,
                    "path_class": "unknown",  # until caller tracing (Phase B.3)
                })
    rows.sort(key=lambda x: (-x["instruction_references"], x["dll"].lower(), x["name"]))
    summary = {
        "pinned_sha256": census["file"]["sha256"],
        "total_imports": len(rows),
        "referenced": sum(r["referenced"] for r in rows),
        "implemented_exact_pairs": sum(r["implemented"] for r in rows),
        "referenced_not_implemented": sum(r["referenced"] and not r["implemented"] for r in rows),
        "registered_pairs_total": len(reg),
        "iat_total_instruction_references": iat["summary"]["total_instruction_references"],
        "iat_slots_with_no_function_attribution": iat["summary"]["slots_with_no_function_attribution"],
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
