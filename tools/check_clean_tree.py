#!/usr/bin/env python3
"""Fail if game files / generated code / signing material are tracked."""
import subprocess, sys

BAD_SUFFIX = (".exe", ".dll", ".pak", ".nup", ".keystore", ".jks", ".apk")
BAD_PREFIX = ("generated/", "game/", "saves/", "shader-cache/")
# Game-derived address maps / full census dumps: regenerate locally from the
# player's own copy, never commit (takedown risk, purged from history).
BAD_EXACT = {"census.json", "dmc5-iat-refs.json", "dmc5-iat-functions.json",
             "docs/iat-function-map.json", "census-rerun.json"}

files = subprocess.check_output(
    ["git", "ls-files"], text=True).splitlines()
bad = [f for f in files
       if f.lower().endswith(BAD_SUFFIX) or f.startswith(BAD_PREFIX)
       or f in BAD_EXACT]
if bad:
    print("clean-tree check FAILED, tracked forbidden files:")
    print("\n".join(bad))
    sys.exit(1)
print(f"clean-tree check OK ({len(files)} tracked files)")
