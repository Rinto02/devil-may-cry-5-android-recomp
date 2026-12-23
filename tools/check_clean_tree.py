#!/usr/bin/env python3
"""Fail if game files / generated code / signing material are tracked."""
import subprocess, sys

BAD_SUFFIX = (".exe", ".dll", ".pak", ".nup", ".keystore", ".jks", ".apk")
BAD_PREFIX = ("generated/", "game/", "saves/", "shader-cache/")

files = subprocess.check_output(
    ["git", "ls-files"], text=True).splitlines()
bad = [f for f in files
       if f.lower().endswith(BAD_SUFFIX) or f.startswith(BAD_PREFIX)]
if bad:
    print("clean-tree check FAILED, tracked forbidden files:")
    print("\n".join(bad))
    sys.exit(1)
print(f"clean-tree check OK ({len(files)} tracked files)")
