#!/usr/bin/env python3
"""Scan ALL lifted C (chunk + supp) for code that is not really translated.

Prints counts by kind and a few guest addresses, no game code, so the
output can be pasted back. Usage: python3 tools/scan_generated.py [dir]
"""
import collections
import glob
import os
import re
import sys

TODO = re.compile(r'RECOMP_TODO\(\s*(0x[0-9A-Fa-f]+)\s*,\s*"([^"]*)"')
# Divide-error guards are correct behaviour, not missing translation.
GUARD = re.compile(r'(?:divide by zero|quotient overflow)$')
STD = '/* std (DF=1 unsupported'


def kind(text):
    words = text.replace(':', ' ').split()
    if words and words[0] in ('bnd', 'lock', 'rep', 'repe', 'repne'):
        return ' '.join(words[:2])
    return ' '.join(words[:2]) if text == 'lift error' else (words or ['?'])[0]


def scan(directory):
    counts, samples, files = collections.Counter(), {}, 0
    for path in sorted(glob.glob(os.path.join(directory, '*.c'))):
        files += 1
        with open(path, errors='ignore') as f:
            for line in f:
                if STD in line:
                    counts['std (silently ignored)'] += 1
                for va, text in TODO.findall(line):
                    if GUARD.search(text):
                        continue
                    k = kind(text)
                    counts[k] += 1
                    s = samples.setdefault(k, [])
                    if len(s) < 3:
                        s.append(va)
    return files, counts, samples


def main():
    default = os.path.join(
        os.environ.get('LIFT_OUT', os.path.expanduser('~/dmc5-lift-local')),
        'generated')
    files, counts, samples = scan(sys.argv[1] if len(sys.argv) > 1 else default)
    if not files:
        sys.exit('FAIL: no *.c files to scan')
    print('scanned files=%d untranslated_sites=%d kinds=%d'
          % (files, sum(counts.values()), len(counts)))
    for k, n in counts.most_common(40):
        print('%8d  %-24s %s' % (n, k, ' '.join(samples.get(k, []))))


if __name__ == '__main__':
    main()
