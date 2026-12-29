#!/usr/bin/env python3
"""Switch tables inside .text must yield every case (synthetic PE)."""
import os
import struct
import sys

sys.path.insert(0, os.path.join(os.path.dirname(__file__), '..', 'tools'))
import switch_case_targets as sct  # noqa: E402

BASE = 0x140000000
TEXT_RVA, TEXT_RAW = 0x1000, 0x400


def main():
    text = bytearray(0x200)
    cases = [0x1010, 0x1023, 0x1040]
    # table right after the function body [0x1000, 0x1080)
    for i, c in enumerate(cases):
        struct.pack_into('<I', text, 0x80 + 4 * i, c)
    struct.pack_into('<I', text, 0x90, 0x1100)  # outside the function
    data = bytearray(TEXT_RAW) + text
    secs = [(TEXT_RVA, len(text), TEXT_RAW, len(text), 0x60000020)]
    lo, hi = BASE + 0x1000, BASE + 0x1080
    got = sct.case_targets(bytes(data), BASE, secs, lo, hi)
    assert got == {BASE + c for c in cases}, sorted(map(hex, got))
    every = sct.all_text_cases(bytes(data), BASE, secs, {lo: hi - lo})
    assert every == {BASE + c: hi - BASE - c for c in cases}, every
    print('switch_case_targets test OK')


if __name__ == '__main__':
    main()
