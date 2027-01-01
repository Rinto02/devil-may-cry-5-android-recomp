#!/usr/bin/env python3
"""Synthetic test: bnd jcc / div/idiv (128 + narrow #DE) / pmulld
(reg + mem) postprocess. Shapes copied from pcrecomp rev 8988811
lift64_cpu.py emission, including its per-line /* VA: ... */ comments
(the comment-less shapes alone let a never-firing div128 matcher
pass). No game files. Compiles and RUNS the transformed C, checks
semantics, #DE abort paths, idempotence, and stamp scope."""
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
#include <string.h>
typedef union { int32_t i32[4]; uint32_t u32[4]; } XMM;
typedef struct { uint64_t rax, rdx, rcx, rbx, rbp, rsp, rip;
                 int cf, zf, sf, of, pf; XMM xmm[16]; } CPU;
#define R32(x) ((uint32_t)(x))
#define R16(x) ((uint16_t)(x))
#define R8L(x) ((uint8_t)(x))
#define SET8L(r, v) ((r) = ((r) & ~(uint64_t)0xFFu) | (uint64_t)(uint8_t)(v))
#define SET8H(r, v) ((r) = ((r) & ~(uint64_t)0xFF00u) | ((uint64_t)(uint8_t)(v) << 8))
#define SET16(r, v) ((r) = ((r) & ~(uint64_t)0xFFFFu) | (uint64_t)(uint16_t)(v))
#define SET32(r, v) ((r) = (uint64_t)(uint32_t)(v))
static XMM rdxm(uint64_t a) { XMM x; memcpy(&x, (const void *)(uintptr_t)a, 16); return x; }
static void recomp_todo_abort(unsigned long long va, const char *t) {
    fprintf(stderr, "TODO %llx %s\n", va, t); abort(); }
#define RECOMP_TODO(va, text) recomp_todo_abort((va), (text))
static uint64_t dispatched, pushed;
static void dispatch(CPU *c, uint64_t t) { (void)c; dispatched = t; }
static void dispatch_jmp(CPU *c, uint64_t t) { (void)c; dispatched = t; }
static void push64(CPU *c, uint64_t v) { c->rsp -= 8; pushed = v; }
/* guest VA (0x140...) -> stub value for bnd-call test; host ptr -> load */
static uint64_t rd64(uint64_t a) { return (a > 0x100000000ull && a < 0x200000000ull)
    ? a + 0x1000 : *(uint64_t *)(uintptr_t)a; }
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
void f_tail_lit(CPU *c) {
    dispatch(c, 0x14000B000ull); /* 000140001700: jmp 0x14000b000 */ return;
}
void f_tail_var(CPU *c) { dispatch(c, c->rax); return; }
void f_tail_rip(CPU *c) { dispatch(c, 0x14000B300ull); c->rip = 0x14000B300ull; return; }
void f_tail_cond(CPU *c) { if (c->zf) { dispatch(c, 0x14000B100ull); return; } }
void f_call_shape(CPU *c) {
    push64(c, 0x140001800ull); dispatch(c, 0x14000B200ull); c->rip = 0x140001800ull;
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

/* Realistic lifter shape: three lines, each with its VA comment. */
void f_div_c(CPU *c) {
    { uint64_t _n=c->rax, _d=(uint64_t)(rd64((c->rbx)));                 /* 000140003100: div qword ptr [rbx] */
      if (c->rdx != 0) RECOMP_TODO(0x140003100, "div: true 128-bit numerator"); /* 000140003100: div qword ptr [rbx] */
      c->rax=_n/_d; c->rdx=_n%_d; }                              /* 000140003100: div qword ptr [rbx] */
}
void f_idiv_c(CPU *c) {
    { int64_t _n=(int64_t)c->rax, _d=(int64_t)(c->rcx);          /* 000140004100: idiv rcx */
      if ((c->rdx != 0) && (c->rdx != ~(uint64_t)0)) RECOMP_TODO(0x140004100, "idiv: true 128-bit numerator"); /* 000140004100: idiv rcx */
      c->rax=(uint64_t)(_n/_d); c->rdx=(uint64_t)(_n%_d); }      /* 000140004100: idiv rcx */
}
void f_div32(CPU *c) { { uint64_t _n=((uint64_t)R32(c->rdx)<<32)|R32(c->rax); uint32_t _d=(uint32_t)(R32(c->rcx)); SET32(c->rax,(uint32_t)(_n/_d)); SET32(c->rdx,(uint32_t)(_n%_d)); } /* 000140006000: div ecx */ }
void f_idiv32(CPU *c) { { int64_t _n=(int64_t)(((uint64_t)R32(c->rdx)<<32)|R32(c->rax)); int32_t _d=(int32_t)(R32(c->rcx)); SET32(c->rax,(uint32_t)(_n/_d)); SET32(c->rdx,(uint32_t)(_n%_d)); } /* 000140006100: idiv ecx */ }
void f_div16(CPU *c) { { uint32_t _n=((uint32_t)R16(c->rdx)<<16)|R16(c->rax); uint16_t _d=(uint16_t)(R16(c->rcx)); SET16(c->rax,_n/_d); SET16(c->rdx,_n%_d); } /* 000140006200: div cx */ }
void f_idiv16(CPU *c) { { int32_t _n=(int32_t)(((uint32_t)R16(c->rdx)<<16)|R16(c->rax)); int16_t _d=(int16_t)(R16(c->rcx)); SET16(c->rax,(uint16_t)(int16_t)(_n/_d)); SET16(c->rdx,(uint16_t)(int16_t)(_n%_d)); } /* 000140006300: idiv cx */ }
void f_div8(CPU *c) { { uint16_t _n=R16(c->rax); uint8_t _d=(uint8_t)(R8L(c->rcx)); SET8L(c->rax,_n/_d); SET8H(c->rax,_n%_d); } /* 000140006400: div cl */ }
void f_idiv8(CPU *c) { { int16_t _n=(int16_t)R16(c->rax); int8_t _d=(int8_t)(R8L(c->rcx)); SET8L(c->rax,(uint8_t)(int8_t)(_n/_d)); SET8H(c->rax,(uint8_t)(int8_t)(_n%_d)); } /* 000140006500: idiv cl */ }
void f_pmulld_mem1(CPU *c) { RECOMP_TODO(0x140007000, "pmulld xmm3, xmmword ptr [rbx]"); }
void f_pmulld_mem2(CPU *c) { RECOMP_TODO(0x140007100, "pmulld xmm4, xmmword ptr [rbx + rcx*4 + 0x10]"); }
void f_pmulld_mem3(CPU *c) { RECOMP_TODO(0x140007200, "pmulld xmm5, xmmword ptr [rbp - 0x20]"); }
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
    dispatched = 0; f_tail_lit(&c);
    if (dispatched != 0x14000B000ull) return 25;
    c.rax = 0x14000B300ull; dispatched = 0; f_tail_var(&c);
    if (dispatched != 0x14000B300ull) return 26;
    c.zf = 1; dispatched = 0; f_tail_cond(&c);
    if (dispatched != 0x14000B100ull) return 27;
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

    /* commented div64, memory divisor via rd64 load */
    { uint64_t dv = 3; c.rbx = (uint64_t)(uintptr_t)&dv;
      c.rdx = 1; c.rax = 0; f_div_c(&c);
      if (c.rax != 6148914691236517205ull || c.rdx != 1) return 30; }
    /* idiv64 inconsistent sign-extension: rdx=0, rax=-6 pattern is
       the positive 128-bit value 2^64-6; /2 = 9223372036854775805 */
    c.rdx = 0; c.rax = (uint64_t)-6; c.rcx = 2; f_idiv_c(&c);
    if (c.rax != 9223372036854775805ull || c.rdx != 0) return 31;
    /* div32: 0x1_00000000/3, SET32 zero-extends */
    c.rax = 0xAAAAAAAA00000000ull; c.rdx = 0xBBBBBBBB00000001ull; c.rcx = 3;
    f_div32(&c);
    if (c.rax != 1431655765ull || c.rdx != 1) return 32;
    /* idiv32: -7/2 = -3 r -1 */
    c.rax = 0xAAAAAAAAFFFFFFF9ull; c.rdx = 0xBBBBBBBBFFFFFFFFull; c.rcx = 2;
    f_idiv32(&c);
    if (c.rax != 0xFFFFFFFDull || c.rdx != 0xFFFFFFFFull) return 33;
    /* div16: 0x10000/3 = 21845 r 1, SET16 preserves high bits */
    c.rax = 0xAAAAAAAAAAAA0000ull; c.rdx = 0xBBBBBBBBBBBB0001ull; c.rcx = 3;
    f_div16(&c);
    if (c.rax != (0xAAAAAAAAAAAA0000ull | 21845) ||
        c.rdx != (0xBBBBBBBBBBBB0000ull | 1)) return 34;
    /* idiv16: -7/2 = -3 r -1 */
    c.rax = 0xAAAAAAAAAAAAFFF9ull; c.rdx = 0xBBBBBBBBBBBBFFFFull; c.rcx = 2;
    f_idiv16(&c);
    if (c.rax != (0xAAAAAAAAAAAA0000ull | 0xFFFD) ||
        c.rdx != (0xBBBBBBBBBBBB0000ull | 0xFFFF)) return 35;
    /* div8: 1000/7 = 142 r 6 in AL/AH, high bits preserved */
    c.rax = 0xAAAAAAAAAAAA03E8ull; c.rcx = 7; f_div8(&c);
    if (c.rax != (0xAAAAAAAAAAAA0000ull | 0x068E)) return 36;
    /* idiv8: -7/2 = -3 r -1 in AL/AH */
    c.rax = 0xAAAAAAAAAAAAFFF9ull; c.rcx = 2; f_idiv8(&c);
    if (c.rax != (0xAAAAAAAAAAAA0000ull | 0xFFFD)) return 37;
    /* pmulld memory forms */
    { int32_t src[4] = {2, -3, 65536, -1};
      c.xmm[3].i32[0] = 10; c.xmm[3].i32[1] = 10;
      c.xmm[3].i32[2] = 65536; c.xmm[3].i32[3] = 5;
      c.rbx = (uint64_t)(uintptr_t)src; f_pmulld_mem1(&c);
      if (c.xmm[3].i32[0] != 20 || c.xmm[3].i32[1] != -30 ||
          c.xmm[3].u32[2] != 0 || c.xmm[3].i32[3] != -5) return 38; }
    { int32_t src2[9] = {0,0,0,0,0, 3,3,3,3};
      c.xmm[4].i32[0] = c.xmm[4].i32[1] = c.xmm[4].i32[2] = c.xmm[4].i32[3] = 4;
      c.rbx = (uint64_t)(uintptr_t)src2; c.rcx = 1; f_pmulld_mem2(&c);
      if (c.xmm[4].i32[0] != 12 || c.xmm[4].i32[3] != 12) return 39; }
    { int32_t src3[4] = {-2, -2, -2, -2};
      c.xmm[5].i32[0] = c.xmm[5].i32[1] = c.xmm[5].i32[2] = c.xmm[5].i32[3] = 7;
      c.rbp = (uint64_t)(uintptr_t)src3 + 0x20; f_pmulld_mem3(&c);
      if (c.xmm[5].i32[0] != -14 || c.xmm[5].i32[3] != -14) return 40; }
    printf("postprocess semantics ok\n");
    return 0;
}
'''


# #DE cases must abort through RECOMP_TODO, never silently wrap.
ABORT_CHUNK = HEADER + r"""
void a_div32_zero(CPU *c) { { uint64_t _n=((uint64_t)R32(c->rdx)<<32)|R32(c->rax); uint32_t _d=(uint32_t)(R32(c->rcx)); SET32(c->rax,(uint32_t)(_n/_d)); SET32(c->rdx,(uint32_t)(_n%_d)); } /* 000140008000: div ecx */ }
void a_div32_ovf(CPU *c) { { uint64_t _n=((uint64_t)R32(c->rdx)<<32)|R32(c->rax); uint32_t _d=(uint32_t)(R32(c->rcx)); SET32(c->rax,(uint32_t)(_n/_d)); SET32(c->rdx,(uint32_t)(_n%_d)); } /* 000140008100: div ecx */ }
void a_idiv32_ovf(CPU *c) { { int64_t _n=(int64_t)(((uint64_t)R32(c->rdx)<<32)|R32(c->rax)); int32_t _d=(int32_t)(R32(c->rcx)); SET32(c->rax,(uint32_t)(_n/_d)); SET32(c->rdx,(uint32_t)(_n%_d)); } /* 000140008200: idiv ecx */ }
void a_idiv8_ovf(CPU *c) { { int16_t _n=(int16_t)R16(c->rax); int8_t _d=(int8_t)(R8L(c->rcx)); SET8L(c->rax,(uint8_t)(int8_t)(_n/_d)); SET8H(c->rax,(uint8_t)(int8_t)(_n%_d)); } /* 000140008300: idiv cl */ }
void a_div8_ovf(CPU *c) { { uint16_t _n=R16(c->rax); uint8_t _d=(uint8_t)(R8L(c->rcx)); SET8L(c->rax,_n/_d); SET8H(c->rax,_n%_d); } /* 000140008400: div cl */ }
void a_div64_zero(CPU *c) {
    { uint64_t _n=c->rax, _d=(uint64_t)(c->rbx);                 /* 000140008500: div rbx */
      if (c->rdx != 0) RECOMP_TODO(0x140008500, "div: true 128-bit numerator"); /* 000140008500: div rbx */
      c->rax=_n/_d; c->rdx=_n%_d; }                              /* 000140008500: div rbx */
}
void a_idiv64_ovf(CPU *c) {
    { int64_t _n=(int64_t)c->rax, _d=(int64_t)(c->rcx);          /* 000140008600: idiv rcx */
      if ((c->rdx != 0) && (c->rdx != ~(uint64_t)0)) RECOMP_TODO(0x140008600, "idiv: true 128-bit numerator"); /* 000140008600: idiv rcx */
      c->rax=(uint64_t)(_n/_d); c->rdx=(uint64_t)(_n%_d); }      /* 000140008600: idiv rcx */
}
void f_pmulld_rip(CPU *c) { RECOMP_TODO(0x140002000, "pmulld xmm3, xmmword ptr [rip + 0x100]"); /* 000140002000: pmulld xmm3, xmmword ptr [rip + 0x100] */
    c->rax = 1; /* 000140002009: mov eax, 1 */ }
void f_pmulld_abs(CPU *c) { RECOMP_TODO(0x140002100, "pmulld xmm3, xmmword ptr [0x140003000]"); }
void f_pmulld_gs(CPU *c) { RECOMP_TODO(0x140002200, "pmulld xmm3, xmmword ptr gs:[0x58]"); }
int main(int argc, char **argv) {
    CPU c = {0};
    switch (argc > 1 ? atoi(argv[1]) : 0) {
    case 1: c.rax = 10; c.rcx = 0; a_div32_zero(&c); break;
    case 2: c.rdx = 1; c.rax = 0; c.rcx = 1; a_div32_ovf(&c); break;
    case 3: c.rdx = 0x80000000ull; c.rax = 0; c.rcx = 0xFFFFFFFFull;
            a_idiv32_ovf(&c); break;
    case 4: c.rax = 1000; c.rcx = 1; a_idiv8_ovf(&c); break;
    case 5: c.rax = 0xFFFF; c.rcx = 1; a_div8_ovf(&c); break;
    case 6: c.rax = 10; c.rbx = 0; a_div64_zero(&c); break;
    case 7: c.rdx = 1; c.rax = 0; c.rcx = 1; a_idiv64_ovf(&c); break;
    }
    return 0;  /* reaching here in cases 1-7 = #DE guard missing */
}
"""

PLAIN = 'int g(void){return 7;}\n'



ATOMIC_IN = """\
    { uint64_t _t = rd32((c->rcx + 0x3Cull)); wr32((c->rcx + 0x3Cull), (uint32_t)(R32(c->rax))); SET32(c->rax, _t); } /* 000140001000: xchg dword ptr [rcx + 0x3c], eax */
    wr32((c->rbx + c->rax*8), (uint32_t)(flags_incs(c, rd32((c->rbx + c->rax*8)), 4))); /* 000140001007: lock inc dword ptr [rbx + rax*8] */
    wr32((c->rbx), (uint32_t)(flags_incs(c, rd32((c->rbx)), 4))); /* 00014000100B: inc dword ptr [rbx] */
"""


def check_atomics():
    with tempfile.TemporaryDirectory() as tmp:
        gen, obj = os.path.join(tmp, 'gen'), os.path.join(tmp, 'obj')
        os.makedirs(gen)
        os.makedirs(obj)
        path = os.path.join(gen, 'chunk-0000.c')
        with open(path, 'w') as f:
            f.write(ATOMIC_IN)
        cmd = [sys.executable, os.path.join(os.path.dirname(__file__), '..',
               'tools', 'postprocess_generated.py'), gen, obj]
        out = subprocess.check_output(cmd, text=True)
        assert 'atomic_xchg=1 atomic_lock=1 atomic_left=0' in out, out
        text = open(path).read()
        assert '__atomic_exchange_n' in text
        assert 'flags_incs(c, _o, 4)' in text
        # the unlocked inc stays a plain store
        assert '\n    wr32((c->rbx), (uint32_t)(flags_incs' in text
        os.remove(os.path.join(obj, 'chunk-0000.ppstamp'))
        subprocess.check_output(cmd, text=True)
        assert open(path).read() == text, 'atomics rewrite not idempotent'


def check_bittest():
    # Memory bit tests with a register index must move the address.
    sys.path.insert(0, os.path.join(os.path.dirname(os.path.abspath(__file__)),
                                    '..', 'tools'))
    import postprocess_generated as pp
    src = ('    op_bt(c, rd32((c->rsi + 0x8ull)), R32(c->rbx), 4);'
           '           /* 000140007B80: bt dword ptr [rsi + 8], ebx */\n'
           '    SET16(c->rax, op_bts(c, R16(c->rax), R16(c->rbx), 2));'
           '       /* 000140005000: bts ax, bx */\n')
    counts = {'bittest': 0}
    out = pp.fix_bittest(src, counts)
    assert counts['bittest'] == 2, counts
    assert '(int32_t)(R32(c->rbx)) >> 5) * 4' in out, out
    assert '((R16(c->rbx)) & 15u), 2)' in out, out
    assert pp.fix_bittest(out, counts) == out, 'not idempotent'


def main():
    check_bittest()
    check_atomics()
    with tempfile.TemporaryDirectory() as t:
        gen, obj = os.path.join(t, 'generated'), os.path.join(t, 'obj')
        os.makedirs(gen); os.makedirs(obj)
        open(os.path.join(gen, 'chunk-0000.c'), 'w').write(CHUNK)
        open(os.path.join(gen, 'chunk-0001.c'), 'w').write(PLAIN)
        open(os.path.join(gen, 'chunk-0002.c'), 'w').write(ABORT_CHUNK)
        for b in ('chunk-0000', 'chunk-0001', 'chunk-0002'):
            open(os.path.join(obj, b + '.o.flags'), 'w').write('v4 stamp\n')
        out = subprocess.run([sys.executable, TOOL, gen, obj],
                             capture_output=True, text=True, check=True).stdout
        print(out.strip())
        assert 'bnd_jcc=2' in out and 'bnd_ret=2' in out, out
        assert 'bnd_jmp=3' in out and 'bnd_call=2' in out, out
        assert 'div128=3' in out, out
        assert 'idiv128=3' in out and 'pmulld=1' in out, out
        assert 'div_narrow=6' in out and 'idiv_narrow=5' in out, out
        assert 'pmulld_mem=5' in out, out
        assert 'tail_jmp=6' in out, out
        assert 'changed_files=2' in out, out
        # Only changed chunks lose their stamp.
        assert not os.path.exists(os.path.join(obj, 'chunk-0000.o.flags'))
        assert not os.path.exists(os.path.join(obj, 'chunk-0002.o.flags'))
        assert os.path.exists(os.path.join(obj, 'chunk-0001.o.flags'))
        text = open(os.path.join(gen, 'chunk-0000.c')).read()
        assert 'goto L_000144491D82' in text
        assert 'dispatch_jmp(c, 0x140002000ull)' in text
        assert 'dispatch_jmp(c, 0x14000B000ull)' in text
        assert 'dispatch_jmp(c, c->rax)' in text
        assert 'dispatch_jmp(c, 0x14000B100ull)' in text
        assert 'dispatch_jmp(c, 0x14000B300ull)' in text
        # Call shape (push + dispatch + rip=next) is NOT a tail jump.
        assert 'dispatch(c, 0x14000B200ull); c->rip' in text
        assert '__int128' in text
        # Memory-form pmulld in CHUNK is implemented via rdxm.
        assert 'rdxm((c->rbx))' in text
        assert 'rdxm((c->rbx + c->rcx*4 + 0x10ull))' in text
        assert 'rdxm((c->rbp + (int64_t)(-32)))' in text
        text2 = open(os.path.join(gen, 'chunk-0002.c')).read()
        # rip-relative: next-insn VA 0x140002009 + 0x100.
        assert 'rdxm(GVA(0x140002109))' in text2, text2
        # Absolute and gs: forms stay honest TODOs.
        assert 'pmulld xmm3, xmmword ptr [0x140003000]' in text2
        assert 'pmulld xmm3, xmmword ptr gs:[0x58]' in text2
        # Idempotent: second run changes nothing.
        out2 = subprocess.run([sys.executable, TOOL, gen, obj],
                              capture_output=True, text=True, check=True).stdout
        assert 'changed_files=0' in out2, out2
        # Stamp skip: unchanged files are not rescanned at all.
        assert 'skipped_files=3' in out2, out2
        # Compile + run semantics.
        exe = os.path.join(t, 'prog')
        subprocess.run(['cc', '-O0', '-w', os.path.join(gen, 'chunk-0000.c'),
                        '-o', exe], check=True)
        r = subprocess.run([exe], capture_output=True, text=True)
        assert r.returncode == 0, (r.returncode, r.stdout, r.stderr)
        assert 'postprocess semantics ok' in r.stdout
        # #DE abort paths: each case must die via RECOMP_TODO abort
        # naming the case, not return 0 with a wrapped result.
        exe2 = os.path.join(t, 'prog2')
        subprocess.run(['cc', '-O0', '-w', os.path.join(gen, 'chunk-0002.c'),
                        '-o', exe2], check=True)
        cases = {1: 'div32: divide by zero', 2: 'div32: quotient overflow',
                 3: 'idiv32: quotient overflow', 4: 'idiv8: quotient overflow',
                 5: 'div8: quotient overflow', 6: 'div: divide by zero',
                 7: 'idiv: quotient overflow'}
        for n, want in cases.items():
            r = subprocess.run([exe2, str(n)], capture_output=True, text=True)
            assert r.returncode < 0, (n, r.returncode, r.stdout, r.stderr)
            assert want in r.stderr, (n, want, r.stderr)
    print('test_postprocess_generated: PASS')
    return 0


if __name__ == '__main__':
    sys.exit(main())
