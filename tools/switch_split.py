#!/usr/bin/env python3
"""Lift every .text switch case once, without copying function tails.

A tail alias per case (target..function end) costs 160 MB on DMC5
(9678 cases). Instead each case is cut where the next entry begins.
Anything a piece branches or falls through to outside itself becomes an
entry too, until the set is closed, so no byte is lifted twice along a
path and no piece jumps to a missing symbol.

pieces() -> {va: size}. Entries that already have a symbol are simply
not lifted again by the caller.
"""
import os
import sys

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import switch_case_targets as sct  # noqa: E402

STOP = ('ret', 'retn', 'retf', 'jmp', 'int3', 'ud2', 'hlt', 'iretq')


def _decoder():
    from capstone import Cs, CS_ARCH_X86, CS_MODE_64
    md = Cs(CS_ARCH_X86, CS_MODE_64)

    def decode(code, va):
        for _a, size, mn, op in md.disasm_lite(code, va, 1):
            return size, mn.split()[-1], op
        return None
    return decode


def scan_piece(decode, read, start, hi, leaders):
    """Walk from start. Returns (end, targets outside [start, end))."""
    va, reach, branches, falls = start, start, [], True
    while va < hi:
        if va != start and va in leaders:
            break
        ins = decode(read(va, 15), va)
        if ins is None:
            falls = False
            break
        size, mn, op = ins
        if (mn.startswith('j') or mn.startswith('loop')) and op.startswith('0x'):
            t = int(op, 16)
            branches.append(t)
            if start < t < hi:
                reach = max(reach, t)
        va += size
        # Nothing branches past this terminator, so what follows is another
        # block, padding or a jump table: leave it out.
        if mn in STOP and va > reach:
            falls = False
            break
    if falls:
        branches.append(va)
    return va, {t for t in branches if not start <= t < va}


def split_function(decode, read, lo, hi, cases):
    """{entry: size} for one .pdata range."""
    leaders = set(cases)
    while True:
        done, out, new = {}, set(), set()
        work = sorted(leaders)
        for a in work:
            end, targets = scan_piece(decode, read, a, hi, leaders)
            done[a] = end - a
            out |= targets
        new = {t for t in out if lo <= t < hi} - leaders
        if not new:
            return {a: s for a, s in done.items() if s > 0}
        leaders |= new


def pieces(data, decode=None):
    base, secs, sizes = sct.parse_pe(data)
    decode = decode or _decoder()

    def read(va, n):
        rva = va - base
        for vsa, vs, rp, rs, _ch in secs:
            if vsa <= rva < vsa + max(vs, rs):
                off = rp + rva - vsa
                return data[off:off + n]
        return b''

    import bisect
    starts = sorted(sizes)
    by_fn = {}
    for t in sct.all_text_cases(data, base, secs, sizes):
        k = bisect.bisect_right(starts, t) - 1
        by_fn.setdefault(starts[k], []).append(t)
    out = {}
    for lo, cases in by_fn.items():
        out.update(split_function(decode, read, lo, lo + sizes[lo], cases))
    return out


def main(argv):
    if len(argv) != 2:
        print('usage: switch_split.py <exe>', file=sys.stderr)
        return 2
    p = pieces(open(argv[1], 'rb').read())
    print('switch_split entries=%d code_mb=%.1f'
          % (len(p), sum(p.values()) / 1e6))
    return 0


if __name__ == '__main__':
    sys.exit(main(sys.argv))
