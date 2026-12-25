#!/usr/bin/env python3
"""Postprocess owner-local lifted C: implement RECOMP_TODO cases that
are exactly translatable, in place, idempotently.

Why: entry reached WinMain then aborted on
  RECOMP_TODO va=0x144491d68 text=bnd jae 0x144491d82
MPX `bnd` prefix is a no-op for control flow on CPUs without MPX
enabled (and the bound check only faults when MPX is on, which no
Windows process enables by default here): bnd jcc/jmp/call/ret ==
plain jcc/jmp/call/ret, emitted in the lifter's own shapes
(ret: c->rsp += 8+n; return;  call: push64 return, dispatch, rip=next;
jmp: goto in-TU label else dispatch+return). Entry then aborted at
RECOMP_TODO va=0x144491d8f text=bnd ret.
Also implemented exactly:
  - 64-bit div/idiv with a true 128-bit numerator (rdx:rax), via
    __int128, with #DE cases (divisor 0, quotient overflow) still
    aborting honestly through RECOMP_TODO instead of truncating.
  - pmulld xmm, xmm (register form): low 32 bits of signed 32x32
    per lane. Memory form stays RECOMP_TODO (operand address cannot
    be reconstructed from the TODO text safely).
Anything else is left untouched.

Only files whose text changes are rewritten, and only their object
flags stamp is invalidated, so the next compile rebuilds exactly the
affected chunks, not all 179.

Usage: postprocess_generated.py <generated-dir> <obj-dir> [glob]
"""
import glob
import os
import re
import sys

CONDS = {
    'je': 'c->zf', 'jz': 'c->zf', 'jne': '!c->zf', 'jnz': '!c->zf',
    'jbe': '(c->cf || c->zf)', 'jna': '(c->cf || c->zf)',
    'ja': '(!c->cf && !c->zf)', 'jnbe': '(!c->cf && !c->zf)',
    'jb': 'c->cf', 'jc': 'c->cf', 'jnae': 'c->cf',
    'jae': '!c->cf', 'jnb': '!c->cf', 'jnc': '!c->cf',
    'jl': '(c->sf != c->of)', 'jnge': '(c->sf != c->of)',
    'jge': '(c->sf == c->of)', 'jnl': '(c->sf == c->of)',
    'jle': '(c->zf || (c->sf != c->of))', 'jng': '(c->zf || (c->sf != c->of))',
    'jg': '(!c->zf && (c->sf == c->of))', 'jnle': '(!c->zf && (c->sf == c->of))',
    'js': 'c->sf', 'jns': '!c->sf', 'jo': 'c->of', 'jno': '!c->of',
    'jp': 'c->pf', 'jpe': 'c->pf', 'jnp': '!c->pf', 'jpo': '!c->pf',
    'jrcxz': '(c->rcx == 0)', 'jecxz': '(R32(c->rcx) == 0)',
}

# RECOMP_TODO(0x144491D68, "bnd jae 0x144491d82");
JCC_RE = re.compile(
    r'RECOMP_TODO\(\s*(0x[0-9a-fA-F]+)\s*,\s*"(?:bnd\s+)?(j[a-z]+)\s+'
    r'(0x[0-9a-fA-F]+)"\s*\);')

# Lifter 64-bit idiv shape (lift64_cpu.py): guard TODO + 64/64 fallback.
IDIV_RE = re.compile(
    r'\{\s*int64_t _n=\(int64_t\)c->rax, _d=\(int64_t\)\((?P<expr>.+?)\);\s*'
    r'if \(\(c->rdx != 0\) && \(c->rdx != ~\(uint64_t\)0\)\)\s*'
    r'RECOMP_TODO\((?P<va>0x[0-9a-fA-F]+), "idiv: true 128-bit numerator"\);\s*'
    r'c->rax=\(uint64_t\)\(_n/_d\); c->rdx=\(uint64_t\)\(_n%_d\); \}',
    re.S)
DIV_RE = re.compile(
    r'\{\s*uint64_t _n=c->rax, _d=\(uint64_t\)\((?P<expr>.+?)\);\s*'
    r'if \(c->rdx != 0\)\s*'
    r'RECOMP_TODO\((?P<va>0x[0-9a-fA-F]+), "div: true 128-bit numerator"\);\s*'
    r'c->rax=_n/_d; c->rdx=_n%_d; \}',
    re.S)

# RECOMP_TODO(0x..., "pmulld xmm1, xmm2"); register form only.
PMULLD_RE = re.compile(
    r'RECOMP_TODO\(\s*0x[0-9a-fA-F]+\s*,\s*"pmulld xmm(\d+),\s*xmm(\d+)"\s*\);')


def fix_jcc(text, counts):
    def repl(m):
        va, mnem, target = m.group(1), m.group(2), int(m.group(3), 16)
        cond = CONDS.get(mnem)
        if cond is None:
            return m.group(0)
        counts['bnd_jcc'] += 1
        label = 'L_%012X' % target
        # Goto only if this TU defines the label; else the lifter's own
        # cross-function form (dispatch + return) is the exact shape.
        if re.search(r'\b%s\s*:' % label, text, re.I):
            return ('/* postprocess: bnd %s == plain %s */ '
                    'if (%s) goto %s;' % (mnem, mnem, cond, label))
        return ('/* postprocess: bnd %s == plain %s */ '
                'if (%s) { dispatch(c, 0x%Xull); return; }'
                % (mnem, mnem, cond, target))
    return JCC_RE.sub(repl, text)

# RECOMP_TODO(0x144491D8F, "bnd ret"); / "bnd ret 0x10"
BND_RET_RE = re.compile(
    r'RECOMP_TODO\(\s*(0x[0-9a-fA-F]+)\s*,\s*"bnd\s+ret(?:n)?'
    r'(?:\s+(0x[0-9a-fA-F]+|\d+))?"\s*\);')
# "bnd jmp/call 0xTARGET" | "bnd jmp/call rax" |
# "bnd jmp/call qword ptr [rip + 0x1234]" (also [rip - 0x..])
BND_XFER_RE = re.compile(
    r'RECOMP_TODO\(\s*(0x[0-9a-fA-F]+)\s*,\s*"bnd\s+(jmp|call)\s+'
    r'(0x[0-9a-fA-F]+|[a-z][a-z0-9]*|'
    r'qword ptr \[rip\s*([+-])\s*(0x[0-9a-fA-F]+)\])"\s*\);')
REGS = {'rax','rbx','rcx','rdx','rsi','rdi','rbp','rsp',
        'r8','r9','r10','r11','r12','r13','r14','r15'}


def _next_va(text, m, va):
    """Return address = next instruction VA from the lifter's per-line
    /* VA: mnemonic */ comment following this TODO; fallback va+6
    (F2 E8/E9 rel32, the only direct bnd call/jmp encoding MSVC emits
    for far targets)."""
    mm = re.search(r'/\*\s*([0-9a-fA-F]{12}):', text[m.end():m.end()+4000])
    if mm:
        nxt = int(mm.group(1), 16)
        if va < nxt <= va + 16:
            return nxt
    return va + 6


def fix_bnd(text, counts):
    def ret_repl(m):
        counts['bnd_ret'] += 1
        n = int(m.group(2), 0) if m.group(2) else 0
        return ('/* postprocess: bnd ret == plain ret */ '
                'c->rsp += %d; return;' % (8 + n))
    text = BND_RET_RE.sub(ret_repl, text)

    def xfer_repl(m):
        va = int(m.group(1), 16)
        mnem, operand = m.group(2), m.group(3)
        nxt = _next_va(text, m, va)
        if operand.startswith('0x'):
            target = int(operand, 16)
            if mnem == 'jmp':
                counts['bnd_jmp'] += 1
                label = 'L_%012X' % target
                if re.search(r'\b%s\s*:' % label, text, re.I):
                    return ('/* postprocess: bnd jmp == plain jmp */ '
                            'goto %s;' % label)
                return ('/* postprocess: bnd jmp == plain jmp */ '
                        'dispatch(c, 0x%Xull); return;' % target)
            counts['bnd_call'] += 1
            return ('/* postprocess: bnd call == plain call */ '
                    'push64(c, 0x%Xull); dispatch(c, 0x%Xull); '
                    'c->rip = 0x%Xull;' % (nxt, target, nxt))
        if operand in REGS:
            expr = 'c->' + operand
        elif m.group(4):  # rip-relative memory
            disp = int(m.group(5), 16)
            if m.group(4) == '-':
                disp = -disp
            expr = 'rd64(GVA(0x%Xull))' % (nxt + disp)
        else:
            return m.group(0)  # unknown operand shape: honest TODO
        if mnem == 'jmp':
            counts['bnd_jmp'] += 1
            return ('/* postprocess: bnd jmp == plain jmp */ '
                    'dispatch_jmp(c, %s); return;' % expr)
        counts['bnd_call'] += 1
        return ('/* postprocess: bnd call == plain call */ '
                '{ uint64_t _ct = %s; push64(c, 0x%Xull); '
                'dispatch(c, _ct); } c->rip = 0x%Xull;' % (expr, nxt, nxt))
    return BND_XFER_RE.sub(xfer_repl, text)


def fix_idiv(text, counts):
    def repl(m):
        counts['idiv128'] += 1
        return ('{ int64_t _d=(int64_t)(%s); '
                '__int128 _n=(__int128)(((unsigned __int128)c->rdx<<64)'
                '|(unsigned __int128)c->rax); '
                'if (_d==0) RECOMP_TODO(%s, "idiv: divide by zero"); '
                '__int128 _q=_n/_d; '
                'if (_q>9223372036854775807LL || '
                '_q<(-9223372036854775807LL-1)) '
                'RECOMP_TODO(%s, "idiv: quotient overflow"); '
                'c->rax=(uint64_t)(int64_t)_q; '
                'c->rdx=(uint64_t)(int64_t)(_n%%_d); }'
                % (m.group('expr'), m.group('va'), m.group('va')))
    return IDIV_RE.sub(repl, text)


def fix_div(text, counts):
    def repl(m):
        counts['div128'] += 1
        return ('{ uint64_t _d=(uint64_t)(%s); '
                'unsigned __int128 _n=(((unsigned __int128)c->rdx<<64)'
                '|(unsigned __int128)c->rax); '
                'if (_d==0) RECOMP_TODO(%s, "div: divide by zero"); '
                'unsigned __int128 _q=_n/_d; '
                'if (_q>0xFFFFFFFFFFFFFFFFull) '
                'RECOMP_TODO(%s, "div: quotient overflow"); '
                'c->rax=(uint64_t)_q; c->rdx=(uint64_t)(_n%%_d); }'
                % (m.group('expr'), m.group('va'), m.group('va')))
    return DIV_RE.sub(repl, text)


def fix_pmulld(text, counts):
    def repl(m):
        counts['pmulld'] += 1
        d, s = int(m.group(1)), int(m.group(2))
        lanes = ' '.join(
            'c->xmm[%d].u32[%d]=(uint32_t)((int64_t)_d.i32[%d]*_s.i32[%d]);'
            % (d, i, i, i) for i in range(4))
        return ('{ XMM _d=c->xmm[%d], _s=c->xmm[%d]; %s }' % (d, s, lanes))
    return PMULLD_RE.sub(repl, text)


def main():
    gen, obj = sys.argv[1], sys.argv[2]
    pattern = sys.argv[3] if len(sys.argv) > 3 else '*.c'
    counts = {'bnd_jcc': 0, 'bnd_ret': 0, 'bnd_jmp': 0,
              'bnd_call': 0, 'div128': 0, 'idiv128': 0, 'pmulld': 0}
    changed = []
    for cf in sorted(glob.glob(os.path.join(gen, pattern))):
        text = open(cf, errors='ignore').read()
        new = fix_pmulld(fix_div(fix_idiv(fix_bnd(fix_jcc(text, counts), counts), counts),
                                 counts), counts)
        if new == text:
            continue
        with open(cf, 'w') as f:
            f.write(new)
        changed.append(os.path.basename(cf))
        # Invalidate only this chunk's stamp: next compile rebuilds
        # exactly the affected chunks.
        stamp = os.path.join(obj, os.path.basename(cf)[:-2] + '.o.flags')
        try:
            os.remove(stamp)
        except OSError:
            pass
    print('postprocess: bnd_jcc=%d bnd_ret=%d bnd_jmp=%d bnd_call=%d '
          'div128=%d idiv128=%d pmulld=%d changed_files=%d%s' % (
              counts['bnd_jcc'], counts['bnd_ret'], counts['bnd_jmp'],
              counts['bnd_call'], counts['div128'], counts['idiv128'],
              counts['pmulld'], len(changed),
              (' (' + ' '.join(changed[:20]) + ')') if changed else ''))
    return 0


if __name__ == '__main__':
    sys.exit(main())
