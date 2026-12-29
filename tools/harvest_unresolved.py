#!/usr/bin/env python3
"""Harvest the latest unresolved dispatch target for supplement lift.

Device 2026-12-29: loading progressed to presents=2220/shader=2596,
then FATAL unresolved dispatch_jmp target=0x142518a53, abort
status=134 -- the SAME target that crashed the previous run
(presents=1560). The lib rebuild between runs never lifted it:
build_app_lib.sh harvested only $DEST/run.log, but START rotates
the crash run to run.log.prev and the mirror overwrites run.log
with the relaunched (FATAL-free) run, so the harvest found nothing
and relinked the same objects. Scan run.log first, then
run.log.prev, then the Termux entry log; the defined-symbol check
in build_app_lib.sh keeps a stale prev target from gating a
rebuild once it is lifted.

Usage: harvest_unresolved.py <out_dir> <dest_dir>
Writes <out_dir>/unresolved-targets.txt (overwrite, never
accumulate) and prints the harvested target + source log.
"""
import os
import re
import sys


def latest_target(paths):
    for path in paths:
        try:
            text = open(path, errors='ignore').read()
        except OSError:
            continue
        hits = re.findall(
            r'unresolved dispatch(?:_jmp)? target=(0x[0-9a-fA-F]+)', text)
        if hits:
            return hits[-1].lower(), path
    return None, None


def main():
    out, dest = sys.argv[1], sys.argv[2]
    paths = [os.path.join(dest, 'run.log'),
             os.path.join(dest, 'run.log.prev'),
             os.path.join(out, 'link-logs', 'entry.log')]
    latest, source = latest_target(paths)
    with open(os.path.join(out, 'unresolved-targets.txt'), 'w') as f:
        if latest:
            f.write(latest + '\n')
    if latest:
        print('app_lib: harvested latest unresolved target: %s (from %s)'
              % (latest, os.path.basename(source)))


if __name__ == '__main__':
    main()
