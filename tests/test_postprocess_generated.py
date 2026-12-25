#!/usr/bin/env python3
"""Synthetic test: bnd jcc / div128 / idiv128 / pmulld postprocess.
No game files. Compiles and RUNS the transformed C, checks semantics,
idempotence, and that only changed chunks lose their flags stamp."""
import os
import subprocess
import sys
import tempfile

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
TOOL = os.path.join(ROOT, 'tools', 'postprocess_generated.py')

HEADER = r'''
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
typedef union { int32_t i32[4]; uint32_t u32[4]; } XMM;
typedef struct { uint64_t rax, rdx, rcx, rsp, rip; int cf, zf, sf, of, pf;
                 XMM xmm[16]; } CPU;
#define R32(x) ((uint32_t)(x))
static void recomp_todo_abort(unsigned long long va, const char *t) {
    fprintf(stderr, "TODO %llx %s\n", va, t); abort(); }
#define RECOMP_TODO(va, text) recomp_todo_abort((va), (text))
static uint64_t dispatched, pushed;
static void dispatch(CPU *c, uint64_t t) { (void)c; dispatched = t; }
static void dispatch_jmp(CPU *c, uint64_t t) { (void)c; dispatched = t; }
static void push64(CPU *c, uint64_t v) { c->rsp -= 8; pushed = v; }
static uint64_t rd64(uint64_t a) { return a + 0x1000; }
#define GVA(x) ((uint64_t)(x))
'''

# Chunk with every transform; label target defined in-TU (goto form),
# second bnd jcc target not defined (dispatch form).
CHUNK = HEADER + r'''
int f_bnd(CPU *c) {
    RECOMP_TODO(0x144491D68, "bnd jae 0x144491d82");
    return 1;
L_000144491D82:
    return 2;
}
void f_bnd_far(CPU *c) {  /* lifter functions are void: return; form */
    RECOMP_TODO(0x140001000, "bnd jb 0x140002000");
}
void f_bnd_ret(CPU *c) { RECOMP_TODO(0x144491D8F, "bnd ret"); }
void f_bnd_ret_imm(CPU *c) { RECOMP_TODO(0x140001100, "bnd ret 0x10"); }
void f_bnd_jmp(CPU *c) {
    RECOMP_TODO(0x140001200, "bnd jmp 0x140001280");
    c->rax = 99;
L_000140001280:
    c->rax = 7;
}
void f_bnd_jmp_far(CPU *c) { RECOMP_TODO(0x140001300, "bnd jmp 0x140009000"); }
void f_bnd_jmp_reg(CPU *c) { RECOMP_TODO(0x140001400, "bnd jmp rax"); }
void f_bnd_call(CPU *c) {
    RECOMP_TODO(0x140001500, "bnd call 0x140009100"); /* 000140001506: nop  */
}
void f_bnd_call_mem(CPU *c) {
    RECOMP_TODO(0x140001600, "bnd call qword ptr [rip + 0x100]"); /* 000140001607: nop  */
}
void f_div(CPU *c, uint64_t d) {
    { uint64_t _n=c->rax, _d=(uint64_t)(d);
      if (c->rdx != 0) RECOMP_TODO(0x140003000, "div: true 128-bit numerator");
      c->rax=_n/_d; c->rdx=_n%_d; }
}
void f_idiv(CPU *c, int64_t d) {
    { int64_t _n=(int64_t)c->rax, _d=(int64_t)(d);
      if ((c->rdx != 0) && (c->rdx != ~(uint64_t)0)) RECOMP_TODO(0x140004000, "idiv: true 128-bit numerator");
      c->rax=(uint64_t)(_n/_d); c->rdx=(uint64_t)(_n%_d); }
}
void f_pmulld(CPU *c) { RECOMP_TODO(0x140005000, "pmulld xmm1, xmm2"); }
void f_pmulld_mem(CPU *c) { RECOMP_TODO(0x140005100, "pmulld xmm1, xmmword ptr [rax]"); }
int main(void) {
    CPU c = {0};
    c.cf = 0; if (f_bnd(&c) != 2) return 10;   /* jae taken (cf=0) */
    c.cf = 1; if (f_bnd(&c) != 1) return 11;   /* jae not taken */
    c.cf = 1; f_bnd_far(&c); if (dispatched != 0x140002000ull) return 12;
    c.rsp = 0x1000; f_bnd_ret(&c); if (c.rsp != 0x1008) return 20;
    c.rsp = 0x1000; f_bnd_ret_imm(&c); if (c.rsp != 0x1018) return 21;
    c.rax = 0; f_bnd_jmp(&c); if (c.rax != 7) return 22;
    dispatched = 0; f_bnd_jmp_far(&c);
    if (dispatched != 0x140009000ull) return 23;
    c.rax = 0x14000A000ull; dispatched = 0; f_bnd_jmp_reg(&c);
    if (dispatched != 0x14000A000ull) return 24;
    c.rsp = 0x1000; dispatched = 0; pushed = 0; f_bnd_call(&c);
    if (dispatched != 0x140009100ull || pushed != 0x140001506ull ||
        c.rip != 0x140001506ull || c.rsp != 0xFF8) return 25;
    c.rsp = 0x1000; dispatched = 0; pushed = 0; f_bnd_call_mem(&c);
    if (dispatched != 0x140001707ull + 0x1000 ||
        pushed != 0x140001607ull || c.rip != 0x140001607ull) return 26;
    /* div: (1<<64 | 0) / 3 = 6148914691236517205 r 1 */
    c.rdx = 1; c.rax = 0; f_div(&c, 3);
    if (c.rax != 6148914691236517205ull || c.rdx != 1) return 13;
    /* idiv: -(2^64) / 3, true 128-bit numerator, rdx = -1 sign ext of
       a value whose low half is 0 -> numerator -(2^64) needs rdx=-1,
       rax=0 gives -(2^64)? (-1<<64)|0 = -(2^64). /3 truncates to
       -6148914691236517205, remainder -1. */
    c.rdx = ~(uint64_t)0; c.rax = 0; f_idiv(&c, 3);
    if ((int64_t)c.rax != -6148914691236517205LL || (int64_t)c.rdx != -1) return 14;
    /* idiv plain negative: -7 / 2 = -3 r -1 */
    c.rdx = ~(uint64_t)0; c.rax = (uint64_t)-7; f_idiv(&c, 2);
    if ((int64_t)c.rax != -3 || (int64_t)c.rdx != -1) return 15;
    c.xmm[1].i32[0] = -3; c.xmm[1].i32[1] = 65536;
    c.xmm[1].i32[2] = 7;  c.xmm[1].i32[3] = -1;
    c.xmm[2].i32[0] = 5;  c.xmm[2].i32[1] = 65536;
    c.xmm[2].i32[2] = -6; c.xmm[2].i32[3] = -1;
    f_pmulld(&c);
    if (c.xmm[1].i32[0] != -15 || c.xmm[1].u32[1] != 0 ||
        c.xmm[1].i32[2] != -42 || c.xmm[1].i32[3] != 1) return 16;
    printf("postprocess semantics ok\n");
    return 0;
}
'''

PLAIN = 'int g(void){return 7;}\n'


def main():
    with tempfile.TemporaryDirectory() as t:
        gen, obj = os.path.join(t, 'generated'), os.path.join(t, 'obj')
        os.makedirs(gen); os.makedirs(obj)
        open(os.path.join(gen, 'chunk-0000.c'), 'w').write(CHUNK)
        open(os.path.join(gen, 'chunk-0001.c'), 'w').write(PLAIN)
        for b in ('chunk-0000', 'chunk-0001'):
            open(os.path.join(obj, b + '.o.flags'), 'w').write('v4 stamp\n')
        out = subprocess.run([sys.executable, TOOL, gen, obj],
                             capture_output=True, text=True, check=True).stdout
        print(out.strip())
        assert 'bnd_jcc=2' in out and 'bnd_ret=2' in out, out
        assert 'bnd_jmp=3' in out and 'bnd_call=2' in out, out
        assert 'div128=1' in out, out
        assert 'idiv128=1' in out and 'pmulld=1' in out, out
        assert 'changed_files=1' in out, out
        # Only the changed chunk loses its stamp.
        assert not os.path.exists(os.path.join(obj, 'chunk-0000.o.flags'))
        assert os.path.exists(os.path.join(obj, 'chunk-0001.o.flags'))
        text = open(os.path.join(gen, 'chunk-0000.c')).read()
        assert 'goto L_000144491D82' in text
        assert 'dispatch(c, 0x140002000ull)' in text
        assert '__int128' in text
        # Memory-form pmulld stays an honest TODO.
        assert 'pmulld xmm1, xmmword ptr [rax]' in text
        # Idempotent: second run changes nothing.
        out2 = subprocess.run([sys.executable, TOOL, gen, obj],
                              capture_output=True, text=True, check=True).stdout
        assert 'changed_files=0' in out2, out2
        # Compile + run semantics.
        exe = os.path.join(t, 'prog')
        subprocess.run(['cc', '-O0', '-w', os.path.join(gen, 'chunk-0000.c'),
                        '-o', exe], check=True)
        r = subprocess.run([exe], capture_output=True, text=True)
        assert r.returncode == 0, (r.returncode, r.stdout, r.stderr)
        assert 'postprocess semantics ok' in r.stdout
    print('test_postprocess_generated: PASS')
    return 0


if __name__ == '__main__':
    sys.exit(main())
