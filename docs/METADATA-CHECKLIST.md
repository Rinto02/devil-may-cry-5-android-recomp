# Metadata checklist — from your own PC copy

## Status

Current status and next steps: [STATUS.md](STATUS.md).

Sections below are a dated record.

Send **metadata only**. Never upload the exe, DLLs, or game files.

Run on the machine that has your Steam install:

```
pip install capstone   # optional, enables instruction census
python3 tools/census.py "<Steam>/steamapps/common/Devil May Cry 5/DevilMayCry5.exe" --md dmc5-census.md > dmc5-census.json
```

Send back `dmc5-census.json` plus:

- [ ] Steam build ID (Steam → DMC5 → Properties → Updates, or
      `steamapps/appmanifest_601150.acf` → `buildid`)
- [ ] Game version shown in-game / in exe properties, if any
- [ ] Install size on disk
- [ ] DLC owned (Vergil etc.) — names only
- [ ] Phone free storage (target ~40 GB for game + generated code)

The census prints hashes, architecture, section names/sizes, imported
DLL/function **names**, and function/instruction **counts** only — no
code bytes, no assets. See `docs/CENSUS.md`.
