#!/usr/bin/env python3
"""Synthetic tests for the IAT function report."""
import os
import sys

sys.path.insert(0, os.path.join(os.path.dirname(__file__), "..", "tools"))
from iat_function_report import build_function_map, to_markdown


def test_build_function_map():
    census = {
        "schema": "dmc5-recomp-census/1",
        "file": {"name": "synthetic.exe", "size": 123, "sha256": "abc"},
        "pe": {"image_base": "0x140000000"},
        "iat_references": {
            "engine": "objdump",
            "section": ".text",
            "slots_scanned": 3,
            "referenced_slots": 3,
            "total_references": 5,
            "references": [
                {
                    "dll": "KERNEL32.dll", "name": "CreateThread",
                    "source": "import", "iat_rva": "0x3000",
                    "reference_count": 3, "unique_instruction_count": 3,
                    "function_rvas": ["0x1010", "0x1000"],
                },
                {
                    "dll": "USER32.dll", "name": "CreateWindowExW",
                    "source": "import", "iat_rva": "0x3008",
                    "reference_count": 1, "unique_instruction_count": 1,
                    "function_rvas": ["0x1000"],
                },
                {
                    "dll": "SHELL32.dll", "name": "ShellExecuteW",
                    "source": "delay_import", "iat_rva": "0x3010",
                    "reference_count": 1, "unique_instruction_count": 1,
                    "function_rvas": [],
                },
            ],
        },
    }
    report = build_function_map(census)
    summary = report["summary"]

    assert summary["distinct_functions"] == 2, summary
    assert summary["function_import_bindings"] == 3, summary
    assert summary["functions_with_multiple_imports"] == 1, summary
    assert summary["max_imports_per_function"] == 2, summary
    assert summary["slots_with_no_function_attribution"] == 1, summary
    assert report["functions"][0]["function_rva"] == "0x1000"
    assert report["functions"][0]["import_count"] == 2
    assert report["functions"][1]["function_rva"] == "0x1010"
    assert report["functions"][1]["import_count"] == 1
    assert report["unattributed_slots"][0]["name"] == "ShellExecuteW"

    markdown = to_markdown(report)
    assert "DMC5 IAT function map" in markdown
    assert "CreateWindowExW" in markdown
    assert "not per-function" in markdown
    print("IAT function report test OK")


if __name__ == "__main__":
    test_build_function_map()
