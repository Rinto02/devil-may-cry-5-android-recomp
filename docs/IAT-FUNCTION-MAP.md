# DMC5 IAT function map

## Status

Current status and next steps: [STATUS.md](STATUS.md).

Sections below are a dated record.

The per-function IAT address map is game-derived data and is **not committed**
(purged from history 2026-12-26, takedown-risk cleanup). Regenerate it
locally from your own pinned copy; it stays untracked (`.gitignore`):

```sh
python3 tools/census.py /path/to/DevilMayCry5.exe --no-insns --iat-refs > dmc5-iat-refs.json
python3 tools/iat_function_report.py dmc5-iat-refs.json \
    --json-out docs/iat-function-map.json
```

Aggregate counts measured on the pinned build (SHA-256 in `manifest.txt`):
553 IAT slots scanned, all 553 referenced, 9,054 instruction references,
149 slots with no .pdata attribution, 4,031 distinct functions mapped,
6,797 function-to-import bindings. Reference != reachable; see
`tools/iat_function_report.py` for method and limitations.
