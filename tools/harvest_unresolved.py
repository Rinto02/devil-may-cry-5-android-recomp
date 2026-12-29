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


def seed_targets(paths):
    # Last FATAL per log file (run, prev, entry): device 2026-12-29
    # run.log FATAL was a NEW target 0x1426f04e2 (presents=2580)
    # while run.log.prev held the previous 0x142518a53 (presents=
    # 2220, now defined). Seeding only the newest means each new
    # function costs a crash+rebuild; seeding the last target of
    # every log (max 3, defined ones filtered later) batches the
    # whole recent chain into one supplement pass. All historical
    # targets in one file are NOT taken (170-target failure).
    seeds = []
    for path in paths:
        try:
            text = open(path, errors='ignore').read()
        except OSError:
            continue
        hits = re.findall(
            r'unresolved dispatch(?:_jmp)? target=(0x[0-9a-fA-F]+)', text)
        if hits and hits[-1].lower() not in [s for s, _ in seeds]:
            seeds.append((hits[-1].lower(), path))
    return seeds


def main():
    out, dest = sys.argv[1], sys.argv[2]
    paths = [os.path.join(dest, 'run.log'),
             os.path.join(dest, 'run.log.prev'),
             os.path.join(out, 'link-logs', 'entry.log')]
    seeds = seed_targets(paths)
    with open(os.path.join(out, 'unresolved-targets.txt'), 'w') as f:
        for seed, _src in seeds:
            f.write(seed + '\n')
    if seeds:
        print('app_lib: harvested latest unresolved target: %s (from %s)'
              % (seeds[0][0], os.path.basename(seeds[0][1])))
        if len(seeds) > 1:
            print('app_lib: harvested unresolved seed batch: %s'
                  % ' '.join(s for s, _ in seeds))


if __name__ == '__main__':
    main()
