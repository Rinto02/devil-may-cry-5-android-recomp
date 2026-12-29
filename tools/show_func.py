#!/usr/bin/env python3
"""Copy the generated C of one or more guest functions into a text file.

Run on the phone, where the generated code lives (never commit the output,
it is game-derived):  python3 tools/show_func.py 0x140035710
"""
import glob
import os
import re
import sys


def main():
    addrs = [int(a, 16) for a in sys.argv[1:]]
    if not addrs:
        sys.exit('usage: show_func.py ADDR [ADDR ...]')
    src = os.environ.get('LIFT_OUT', os.path.expanduser('~/dmc5-lift-local'))
    out = os.environ.get('SHOW_OUT', '/sdcard/Download/dmc5-func.txt')
    want = {a: re.compile(r'^[\w \t\*]*?\b(?:L|sub)_0*%x\s*\([^;]*$' % a, re.I)
            for a in addrs}
    found = []
    with open(out, 'w') as dst:
        for path in sorted(glob.glob(os.path.join(src, '**', '*.c'),
                                     recursive=True)):
            with open(path, errors='replace') as f:
                body = None
                for line in f:
                    if body is None:
                        for a, pat in want.items():
                            if pat.match(line):
                                body = a
                                dst.write('// %s\n' % os.path.basename(path))
                    if body is not None:
                        dst.write(line)
                        if line.startswith('}'):
                            found.append(body)
                            body = None
    for a in addrs:
        print('sub_%X: %s' % (a, 'found' if a in found else 'NOT FOUND'))
    print('saved:', out, '(%d bytes)' % os.path.getsize(out))


if __name__ == '__main__':
    main()
