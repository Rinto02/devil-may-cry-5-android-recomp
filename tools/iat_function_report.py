#!/usr/bin/env python3
"""Build a function-centric map from census.py --iat-refs JSON."""

import argparse
import collections
import json
import sys


def _rva_key(value):
    return int(value, 16) if isinstance(value, str) else int(value)


def build_function_map(census):
    """Invert IAT-slot references into .pdata function -> imported API rows.

    The source report stores function RVAs per IAT slot, not an instruction
    to function pairing. Therefore this tool reports API presence per
    function, never per-function instruction-reference counts.
    """
    iat = census.get("iat_references")
    if not isinstance(iat, dict) or not isinstance(iat.get("references"), list):
        raise ValueError("input has no iat_references.references array")

    by_function = collections.defaultdict(dict)
    unattributed_slots = []
    api_function_counts = []

    for row in iat["references"]:
        function_rvas = sorted(set(row.get("function_rvas") or []),
                               key=_rva_key)
        slot = row.get("iat_rva")
        api = {
            "dll": row["dll"],
            "name": row["name"],
            "source": row["source"],
            "iat_rva": slot,
        }
        if not function_rvas:
            unattributed_slots.append({
                **api,
                "instruction_reference_count": row.get("reference_count", 0),
                "unique_instruction_count": row.get("unique_instruction_count", 0),
            })
        for function_rva in function_rvas:
            by_function[function_rva][slot] = api

        api_function_counts.append({
            **api,
            "function_count": len(function_rvas),
            "instruction_reference_count": row.get("reference_count", 0),
        })

    functions = []
    dll_function_bindings = collections.Counter()
    dll_functions = collections.Counter()
    import_histogram = collections.Counter()
    for function_rva in sorted(by_function, key=_rva_key):
        imports = sorted(
            by_function[function_rva].values(),
            key=lambda item: (item["dll"].lower(), item["name"].lower(),
                              _rva_key(item["iat_rva"])),
        )
        dlls = {item["dll"] for item in imports}
        for dll in dlls:
            dll_functions[dll] += 1
        for item in imports:
            dll_function_bindings[item["dll"]] += 1
        import_histogram[len(imports)] += 1
        functions.append({
            "function_rva": function_rva,
            "import_count": len(imports),
            "dll_count": len(dlls),
            "imports": imports,
        })

    api_function_counts.sort(
        key=lambda item: (-item["function_count"], item["dll"].lower(),
                          item["name"].lower())
    )
    unattributed_slots.sort(
        key=lambda item: (item["dll"].lower(), item["name"].lower(),
                          _rva_key(item["iat_rva"]))
    )

    summary = {
        "iat_slots_scanned": iat.get("slots_scanned", 0),
        "referenced_iat_slots": iat.get("referenced_slots", 0),
        "total_instruction_references": iat.get("total_references", 0),
        "slots_with_no_function_attribution": len(unattributed_slots),
        "distinct_functions": len(functions),
        "function_import_bindings": sum(item["import_count"] for item in functions),
        "functions_with_multiple_imports": sum(
            item["import_count"] > 1 for item in functions
        ),
        "max_imports_per_function": max(
            (item["import_count"] for item in functions), default=0
        ),
        "functions_by_import_count": {
            str(count): import_histogram[count]
            for count in sorted(import_histogram)
        },
        "functions_by_dll": dict(
            sorted(dll_functions.items(),
                   key=lambda item: (-item[1], item[0].lower()))
        ),
        "function_import_bindings_by_dll": dict(
            sorted(dll_function_bindings.items(),
                   key=lambda item: (-item[1], item[0].lower()))
        ),
    }

    file_info = census.get("file", {})
    pe_info = census.get("pe", {})
    return {
        "schema": "dmc5-recomp-iat-function-map/1",
        "input": {
            "file": file_info.get("name"),
            "size": file_info.get("size"),
            "sha256": file_info.get("sha256"),
            "image_base": pe_info.get("image_base"),
        },
        "method": {
            "engine": iat.get("engine"),
            "section": iat.get("section"),
            "attribution": (
                "An IAT slot is associated with each .pdata function whose "
                "address interval contains at least one parsed instruction "
                "reference to that slot."
            ),
            "limitations": [
                "objdump uses linear disassembly; decoded bytes are not guaranteed to be reachable instructions.",
                "The source schema does not preserve an instruction-RVA to function-RVA pair, so instruction counts are not assigned to individual functions.",
                "An import reference does not prove that the function executes in a normal game session or that the API is mandatory.",
            ],
        },
        "summary": summary,
        "unattributed_slots": unattributed_slots,
        "api_function_counts": api_function_counts,
        "functions": functions,
    }


def to_markdown(report):
    summary = report["summary"]
    lines = [
        "# DMC5 IAT function map",
        "",
        "Generated from dmc5-iat-functions.json for the pinned executable.",
        "",
        "## Summary",
        "",
        "| Metric | Value |",
        "|---|---:|",
        f'| IAT slots scanned | {summary["iat_slots_scanned"]} |',
        f'| Referenced IAT slots | {summary["referenced_iat_slots"]} |',
        f'| Instruction references (slot-wide) | {summary["total_instruction_references"]} |',
        f'| Slots with no .pdata attribution | {summary["slots_with_no_function_attribution"]} |',
        f'| Distinct .pdata functions mapped | {summary["distinct_functions"]} |',
        f'| Function-to-import bindings | {summary["function_import_bindings"]} |',
        f'| Functions with multiple imports | {summary["functions_with_multiple_imports"]} |',
        f'| Maximum imports in one function | {summary["max_imports_per_function"]} |',
        "",
        "## Most widely referenced imports",
        "",
        "Function counts are distinct .pdata ranges associated with each IAT slot. Instruction-reference counts are slot-wide, not per-function.",
        "",
        "| DLL | Import | Functions | Instruction refs |",
        "|---|---|---:|---:|",
    ]
    for item in report["api_function_counts"][:20]:
        lines.append(
            f'| {item["dll"]} | {item["name"]} | '
            f'{item["function_count"]} | {item["instruction_reference_count"]} |'
        )

    lines += [
        "",
        "## Functions with the most imported APIs",
        "",
        "| Function RVA | Imports | Imported APIs |",
        "|---|---:|---|",
    ]
    top_functions = sorted(
        report["functions"],
        key=lambda item: (-item["import_count"], _rva_key(item["function_rva"]))
    )[:20]
    for function in top_functions:
        names = ", ".join(
            f'{item["dll"]}!{item["name"]}' for item in function["imports"]
        )
        lines.append(
            f'| {function["function_rva"]} | {function["import_count"]} | {names} |'
        )

    lines += [
        "",
        "## DLL distribution",
        "",
        "| DLL | Distinct functions | Function/API bindings |",
        "|---|---:|---:|",
    ]
    for dll, count in summary["functions_by_dll"].items():
        bindings = summary["function_import_bindings_by_dll"][dll]
        lines.append(f"| {dll} | {count} | {bindings} |")

    lines += [
        "",
        "## Interpretation limits",
        "",
        *[f"- {item}" for item in report["method"]["limitations"]],
        "",
        "The complete per-function import mapping is in iat-function-map.json.",
        "",
    ]
    return "\n".join(lines)


def main(argv=None):
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("input", help="JSON produced by census.py --iat-refs")
    parser.add_argument("--json-out", help="write the function map JSON here")
    parser.add_argument("--md-out", help="write a Markdown summary here")
    args = parser.parse_args(argv)

    with open(args.input, encoding="utf-8") as handle:
        census = json.load(handle)
    report = build_function_map(census)
    encoded = json.dumps(report, indent=2) + "\n"

    if args.json_out:
        with open(args.json_out, "w", encoding="utf-8") as handle:
            handle.write(encoded)
    else:
        sys.stdout.write(encoded)
    if args.md_out:
        with open(args.md_out, "w", encoding="utf-8") as handle:
            handle.write(to_markdown(report))
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
