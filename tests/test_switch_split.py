#!/usr/bin/env python3
"""Split switch cases: no overlap, closed under jumps, and same result.

The behaviour check needs the pcrecomp lifter (PCRECOMP_DIR) and a C
compiler; without them only the splitting is checked.
"""
import os
import struct
import subprocess
import sys
import tempfile

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, os.path.join(HERE, '..', 'tools'))
import jumps_to_trampoline as j2t  # noqa: E402
import switch_split  # noqa: E402

BASE, RVA, RAW = 0x140000000, 0x1000, 0x400


def build():
    """A looping switch: case1 falls into case2, all share one epilogue."""
    code, at = bytearray(), {}

    def emit(name, hexs):
        at.setdefault(name, len(code))
        code.extend(bytes.fromhex(hexs))

    emit('head', '85c9')                  # test ecx,ecx
    emit('je', '0f8400000000')            # je epi
    emit('lea', '4c8d0500000000')         # lea r8,[image base]
    emit('idx', '89ca83e203')             # mov edx,ecx; and edx,3
    emit('load', '458b8c9000000000')      # mov r9d,[r8+rdx*4+table]
    emit('jmp', '4d01c141ffe1')           # add r9,r8; jmp r9
    emit('c0', '83c001ffc9')              # add eax,1; dec ecx
    emit('j0', 'e900000000')              # jmp head
    emit('c1', '83c00a')                  # add eax,10   (falls into c2)
    emit('c2', '83c064ffc9')              # add eax,100; dec ecx
    emit('j2', 'e900000000')              # jmp head
    emit('c3', 'ffc9')                    # dec ecx
    emit('j3', '0f8500000000')            # jnz head
    emit('epi', '05e8030000c3')           # add eax,1000; ret
    while len(code) % 4:
        code.append(0xCC)
    at['table'] = len(code)
    for c in ('c0', 'c1', 'c2', 'c3'):
        code.extend(struct.pack('<I', RVA + at[c]))

    def rel(name, oplen, dest):
        end = at[name] + oplen
        struct.pack_into('<i', code, end - 4, dest - end)

    rel('je', 6, at['epi'])
    rel('lea', 7, -RVA)
    struct.pack_into('<I', code, at['load'] + 4, RVA + at['table'])
    rel('j0', 5, at['head'])
    rel('j2', 5, at['head'])
    rel('j3', 6, at['head'])
    body_end = at['table'] + 16

    data = bytearray(RAW + 0x200)
    data[:2] = b'MZ'
    struct.pack_into('<I', data, 0x3c, 0x80)
    data[0x80:0x84] = b'PE\0\0'
    struct.pack_into('<HHIIIHH', data, 0x84, 0x8664, 2, 0, 0, 0, 240, 0x22)
    opt = 0x98
    struct.pack_into('<H', data, opt, 0x20b)
    struct.pack_into('<Q', data, opt + 24, BASE)
    struct.pack_into('<I', data, opt + 56, 0x3000)
    struct.pack_into('<II', data, opt + 112 + 24, 0x2000, 12)  # .pdata dir
    s = opt + 240
    for name, va, rp, chars in ((b'.text', RVA, RAW, 0x60000020),
                                (b'.pdata', 0x2000, RAW + 0x100, 0x40000040)):
        struct.pack_into('<8sIIII', data, s, name, 0x100, va, 0x100, rp)
        struct.pack_into('<I', data, s + 36, chars)
        s += 40
    data[RAW:RAW + len(code)] = code
    struct.pack_into('<III', data, RAW + 0x100, RVA, RVA + body_end, 0)
    addr = {k: BASE + RVA + v for k, v in at.items()}
    return bytes(data), addr, BASE + RVA + body_end


def model(pc, ecx, eax):
    while True:
        if pc is None:
            if ecx == 0:
                return eax + 1000
            pc = ecx & 3
        if pc == 0:
            eax, ecx = eax + 1, ecx - 1
        elif pc in (1, 2):
            eax, ecx = eax + (110 if pc == 1 else 100), ecx - 1
        else:
            ecx -= 1
            if ecx == 0:
                return eax + 1000
        pc = None


def behaviour(data, addr, sizes, pc_dir):
    lift = os.path.join(pc_dir, 'tools', 'lift', 'lift64_cpu.py')
    inc = os.path.join(pc_dir, 'runtime', 'recomp64_cpu')
    if not os.path.exists(lift):
        print('switch_split behaviour check skipped (no lifter)')
        return
    with tempfile.TemporaryDirectory() as tmp:
        exe = os.path.join(tmp, 'f.exe')
        open(exe, 'wb').write(data)
        funcs = os.path.join(tmp, 'funcs.txt')
        open(funcs, 'w').write(''.join(
            '0x%X %x sub_%X\n' % (a, s, a) for a, s in sorted(sizes.items())))
        gen = os.path.join(tmp, 'gen.c')
        subprocess.run([sys.executable, lift, exe, funcs, gen], check=True,
                       capture_output=True)
        text = j2t.rewrite(open(gen).read())
        assert 'RECOMP_TODO' not in text, text
        assert ' dispatch(c, 0x' not in text, 'jump left as a call'
        open(gen, 'w').write(text)
        cases = [(k, a) for k, a in ((n, addr['c%d' % n]) for n in range(4))]
        table = ''.join('{0x%xull, L_%012X},' % (a, a) for a in sorted(sizes))
        runs = [(n, a, ecx) for n, a in cases for ecx in (1, 2, 7, 100001)]
        main_c = os.path.join(tmp, 'main.c')
        open(main_c, 'w').write('''#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include "cpu64.h"
%s
static struct { uint64_t va; void (*fn)(CPU *); } T[] = {%s};
int64_t g_image_delta = 0;
static uint64_t pending;
static void one(CPU *c, uint64_t t) {
    for (unsigned i = 0; i < sizeof T / sizeof T[0]; i++)
        if (T[i].va == t) { T[i].fn(c); return; }
    fprintf(stderr, "unresolved %%llx\\n", (unsigned long long)t); exit(3);
}
void dispatch_jmp(CPU *c, uint64_t t) { (void)c; pending = t; }
void dispatch(CPU *c, uint64_t t) { (void)c; (void)t; exit(4); }
static void run(uint64_t va, uint32_t ecx) {
    static uint64_t stack[64]; CPU c; memset(&c, 0, sizeof c);
    c.rsp = (uint64_t)(uintptr_t)&stack[32]; c.rcx = ecx;
    pending = va;
    while (pending) { uint64_t t = pending; pending = 0; one(&c, t); }
    printf("%%u\\n", (unsigned)c.rax);
}
static const unsigned char image[] = {%s};
int main(void) {
    void *m = mmap((void *)0x140001000ull, 0x1000, PROT_READ | PROT_WRITE,
                   MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED, -1, 0);
    if (m == MAP_FAILED) return 2;
    memcpy(m, image, sizeof image);  /* the jump table lives in .text */
    %s return 0;
}
''' % (''.join('void L_%012X(CPU *);\n' % a for a in sizes), table,
            ','.join(map(str, data[RAW:RAW + 0x100])),
            ''.join('run(0x%xull, %du);' % (a, e) for _n, a, e in runs)))
        out = os.path.join(tmp, 't')
        cc = subprocess.run(
            [os.environ.get('CC', 'cc'), '-O1', '-w', '-I' + inc, gen, main_c,
             '-o', out], capture_output=True, text=True)
        assert cc.returncode == 0, cc.stderr[-3000:]
        r = subprocess.run([out], capture_output=True, text=True)
        assert r.returncode == 0, (r.returncode, r.stderr)
        got = [int(x) for x in r.stdout.split()]
        want = [model(n, e, 0) for n, _a, e in runs]
        assert got == want, (got, want)
    print('switch_split behaviour OK (%d runs)' % len(runs))


def main():
    data, addr, end = build()
    sizes = switch_split.pieces(data)
    for n in range(4):
        assert addr['c%d' % n] in sizes, sizes
    assert addr['head'] in sizes and addr['epi'] in sizes, sizes
    spans = sorted((a, a + s) for a, s in sizes.items())
    for (_a, e), (b, _e) in zip(spans, spans[1:]):
        assert e <= b, 'overlap ' + str([tuple(map(hex, x)) for x in spans])
    assert spans[-1][1] <= end
    assert j2t.rewrite('push64(c, 0x1ull); dispatch(c, 0x2ull); c->rip = 0x1ull;') \
        == 'push64(c, 0x1ull); dispatch(c, 0x2ull); c->rip = 0x1ull;'
    print('switch_split pieces OK (%d entries)' % len(sizes))
    behaviour(data, addr, sizes,
              os.environ.get('PCRECOMP_DIR', '/tmp/lift/pcrecomp'))


if __name__ == '__main__':
    main()
