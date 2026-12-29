#!/usr/bin/env python3
"""Turn out-of-body jumps into dispatch_jmp in generated C.

The lifter writes a jcc/jmp/fall-through that leaves its body as
`dispatch(c, X); return;`, which nests a host frame. In a split switch
that happens on every loop turn; dispatch_jmp returns to the trampoline
instead. Calls (`dispatch(c, X); c->rip = ...`) are not touched.
"""
import re
import sys

PAT = re.compile(r'\bdispatch\(c, (0x[0-9A-Fa-f]+ull)\); return;')


def rewrite(text):
    return PAT.sub(r'dispatch_jmp(c, \1); return;', text)


def main(argv):
    for path in argv[1:]:
        try:
            old = open(path, errors='surrogateescape').read()
        except FileNotFoundError:
            continue
        new = rewrite(old)
        if new != old:
            open(path, 'w', errors='surrogateescape').write(new)
    return 0


if __name__ == '__main__':
    sys.exit(main(sys.argv))
