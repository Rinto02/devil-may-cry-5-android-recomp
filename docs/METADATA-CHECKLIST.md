# Metadata checklist — from your own PC copy

Send **metadata only**. Never upload the exe, DLLs, or game files.

Run on the machine that has your Steam install:

```
python3 tools/analyze_pe.py "<Steam>/steamapps/common/Devil May Cry 5/DevilMayCry5.exe" > dmc5-metadata.json
```

Send back `dmc5-metadata.json` plus:

- [ ] Steam build ID (Steam → DMC5 → Properties → Updates, or
      `steamapps/appmanifest_601150.acf` → `buildid`)
- [ ] Game version shown in-game / in exe properties, if any
- [ ] Install size on disk
- [ ] DLC owned (Vergil etc.) — names only
- [ ] Phone free storage (target ~40 GB for game + generated code)

The analyzer prints architecture, section names/sizes, and imported
DLL/function **names** only — no code bytes, no assets.
