#!/usr/bin/env python3
"""Expand a mid-function dispatch target to every sibling switch case.

Device 2026-12-28: Wwise event switch dispatched to 0x14438aabc
(lifted as a tail alias), next run to 0x14438a934 -- same containing
function, another jump-table case. Harvesting only the latest FATAL
target means one crash + lib rebuild per case. Given the seed target
and the owner's exe, find its containing .pdata function and scan
for jump-table entries pointing into that function (non-exec sections
everywhere, plus .text around the function):
qword VAs and dword RVAs (MSVC/LLVM jump tables store RVA dwords).
Every hit is a case entry that must be lifted in the same batch.

Usage: switch_case_targets.py <exe> <seed-va> [seed-va...]
Output: first line "# fn <start> <end>" per seed with a containing
function, then one hex target per line (sorted, deduped).
"""
import struct
import sys


def parse_pe(data):
    nt = struct.unpack_from('<I', data, 0x3c)[0]
    coff = nt + 4
    nsec = struct.unpack_from('<H', data, coff + 2)[0]
    opt = coff + 20
    opt_size = struct.unpack_from('<H', data, coff + 16)[0]
    base = struct.unpack_from('<Q', data, opt + 24)[0]
    secs = []
    for i in range(nsec):
        s = opt + opt_size + i * 40
        vs, va, rs, rp = struct.unpack_from('<IIII', data, s + 8)
        chars = struct.unpack_from('<I', data, s + 36)[0]
        secs.append((va, vs, rp, rs, chars))

    def rva_off(rva):
        for va, vs, rp, rs, _ch in secs:
            if va <= rva < va + max(vs, rs):
                return rp + (rva - va)
        return None

    exc_rva, exc_sz = struct.unpack_from('<II', data, opt + 112 + 3 * 8)
    sizes = {}
    o = rva_off(exc_rva)
    if o is not None:
        for i in range(exc_sz // 12):
            b, e, _u = struct.unpack_from('<III', data, o + 12 * i)
            if b and e > b:
                sizes[base + b] = e - b
    return base, secs, sizes


def containing(sizes, seed):
    starts = sorted(sizes)
    import bisect
    i = bisect.bisect_right(starts, seed) - 1
    if i >= 0:
        b = starts[i]
        if b <= seed < b + sizes[b]:
            return b, b + sizes[b]
    return None


# MSVC x64 puts switch tables in .text, inside the function or right after
# it, as dword RVAs (lea rdx,[__ImageBase]; mov ecx,[rdx+rax*4+table];
# add rcx,rdx; jmp rcx). Skipping exec sections missed them all, so every
# case cost one crash and one rebuild (device 2026-12-29: 0x142ba4444,
# then 0x142b603f3, both with rdx = image base).
TEXT_TABLE_WINDOW = 0x4000


def text_table_targets(data, base, secs, lo, hi):
    hits = set()
    lo_rva, hi_rva = lo - base, hi - base
    for va, vs, rp, rs, ch in secs:
        if not ch & 0x20000000 or not va <= lo_rva < va + rs:
            continue
        start = (lo_rva + 3) & ~3
        end = min(va + rs, hi_rva + TEXT_TABLE_WINDOW)
        for rva in range(start, end - 3, 4):
            v = struct.unpack_from('<I', data, rp + (rva - va))[0]
            if lo_rva < v < hi_rva:
                hits.add(base + v)
    return hits


def case_targets(data, base, secs, lo, hi):
    hits = text_table_targets(data, base, secs, lo, hi)
    for va, vs, rp, rs, ch in secs:
        if ch & 0x20000000 or not rs:  # exec sections handled above
            continue
        blob = data[rp:rp + rs]
        for off in range(0, len(blob) - 7, 8):
            v = struct.unpack_from('<Q', blob, off)[0]
            if lo < v < hi:
                hits.add(v)
        for off in range(0, len(blob) - 3, 4):
            v = base + struct.unpack_from('<I', blob, off)[0]
            if lo < v < hi:
                hits.add(v)
    return hits


def all_text_cases(data, base, secs, sizes):
    """Every .text switch-table target in the exe, in one pass.

    A dword counts when it points inside (not at the start of) a .pdata
    function that begins before the dword and ends at most
    TEXT_TABLE_WINDOW before it. Returns {target: tail_bytes}."""
    import bisect
    starts = sorted(sizes)
    rvas = [s - base for s in starts]
    out = {}
    for va, vs, rp, rs, ch in secs:
        if not ch & 0x20000000 or not rs:
            continue
        hi_sec = va + max(vs, rs)
        words = memoryview(data)[rp:rp + (rs & ~3)].cast('I')
        for i, v in enumerate(words):
            if not va <= v < hi_sec:
                continue
            k = bisect.bisect_right(rvas, v) - 1
            if k < 0:
                continue
            lo, pos = rvas[k], va + 4 * i
            end = lo + sizes[starts[k]]
            if lo < v < end and lo < pos < end + TEXT_TABLE_WINDOW:
                out[base + v] = end - v
    return out


def main(argv):
    if len(argv) == 3 and argv[2] == '--count':
        data = open(argv[1], 'rb').read()
        base, secs, sizes = parse_pe(data)
        cases = all_text_cases(data, base, secs, sizes)
        print('switch_count functions=%d cases=%d tail_mb=%.1f'
              % (len(sizes), len(cases), sum(cases.values()) / 1e6))
        return 0
    if len(argv) < 3:
        print('usage: switch_case_targets.py <exe> <seed-va>...',
              file=sys.stderr)
        return 2
    data = open(argv[1], 'rb').read()
    base, secs, sizes = parse_pe(data)
    out = set()
    for arg in argv[2:]:
        seed = int(arg, 16)
        out.add(seed)
        fn = containing(sizes, seed)
        if fn:
            lo, hi = fn
            print('# fn 0x%x 0x%x' % (lo, hi))
            out |= case_targets(data, base, secs, lo, hi)
    for t in sorted(out):
        print('0x%x' % t)
    return 0


if __name__ == '__main__':
    sys.exit(main(sys.argv))
