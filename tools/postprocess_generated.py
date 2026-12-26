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
Also implemented exactly (shapes verified against pcrecomp rev
8988811 lift64_cpu.py emission + cpu64.h, 2026-12-25):
  - 64-bit div/idiv with a true 128-bit numerator (rdx:rax), via
    __int128, with #DE cases (divisor 0, quotient overflow) still
    aborting honestly through RECOMP_TODO instead of truncating.
    The lifter emits this as three lines, each suffixed with a
    /* VA: mnemonic op_str */ comment; the matcher must skip those
    comments or it never fires on real generated C (the first
    version matched only comment-less synthetic text: div128=0 on
    realistic lifter output, proven host-side).
  - 8/16/32-bit div/idiv: the lifter emits these directly with NO
    #DE guard, so divisor 0 / quotient overflow was C UB (silently
    0/wrapped on ARM64) instead of x86 #DE. Rewritten with the same
    abort-on-#DE guards; quotient/remainder placement unchanged
    (AL/AH, AX/DX, EAX/EDX via the lifter's SET8L/8H/16/32).
  - pmulld xmm, xmm and xmm, xmmword ptr [addr]: low 32 bits of
    signed 32x32 per lane. Memory address is parsed strictly from
    the capstone op_str in the TODO text (base/index*scale/disp,
    rip-relative via the next instruction's VA comment); any shape
    that does not parse exactly (absolute, gs:, 32-bit addr regs)
    stays RECOMP_TODO.
  Flags: div/idiv leave CF/OF/SF/ZF/AF/PF undefined on x86; the
  lifter leaves them untouched and so do these rewrites.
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

# Between the lifter's emitted lines sits its per-line comment
# (lift_function: '    %-60s /* %012X: %s %s */'). A matcher that
# allows only whitespace between lines never fires on real chunks.
SEP = r'(?:\s|/\*[^*]*\*/)*'

# Lifter 64-bit idiv shape (lift64_cpu.py): guard TODO + 64/64 fallback.
IDIV_RE = re.compile(
    r'\{\s*int64_t _n=\(int64_t\)c->rax, _d=\(int64_t\)\((?P<expr>.+?)\);' + SEP +
    r'if \(\(c->rdx != 0\) && \(c->rdx != ~\(uint64_t\)0\)\)\s*'
    r'RECOMP_TODO\((?P<va>0x[0-9a-fA-F]+), "idiv: true 128-bit numerator"\);' + SEP +
    r'c->rax=\(uint64_t\)\(_n/_d\); c->rdx=\(uint64_t\)\(_n%_d\); \}',
    re.S)
DIV_RE = re.compile(
    r'\{\s*uint64_t _n=c->rax, _d=\(uint64_t\)\((?P<expr>.+?)\);' + SEP +
    r'if \(c->rdx != 0\)\s*'
    r'RECOMP_TODO\((?P<va>0x[0-9a-fA-F]+), "div: true 128-bit numerator"\);' + SEP +
    r'c->rax=_n/_d; c->rdx=_n%_d; \}',
    re.S)

# Lifter narrow div/idiv shapes (single line, no #DE guard emitted).
# The trailing /* VA: ... */ comment is captured by lookahead (not
# consumed) so the abort can name the guest VA and the comment stays.
_VA = r'(?:(?=\s*/\*\s*(?P<va>[0-9a-fA-F]{12}):))?'
NARROW = [
    # (mnemonic, bits, regex, body-template with {expr} {va})
    ('div', 32, re.compile(
        r'\{\s*uint64_t _n=\(\(uint64_t\)R32\(c->rdx\)<<32\)\|R32\(c->rax\);'
        r' uint32_t _d=\(uint32_t\)\((?P<expr>.+?)\);'
        r' SET32\(c->rax,\(uint32_t\)\(_n/_d\)\);'
        r' SET32\(c->rdx,\(uint32_t\)\(_n%_d\)\); \}' + _VA, re.S),
     '{ uint64_t _n=((uint64_t)R32(c->rdx)<<32)|R32(c->rax);'
     ' uint32_t _d=(uint32_t)({expr});'
     ' if (_d==0) RECOMP_TODO({va}, "div32: divide by zero");'
     ' uint64_t _q=_n/_d;'
     ' if (_q>0xFFFFFFFFull) RECOMP_TODO({va}, "div32: quotient overflow");'
     ' SET32(c->rax,(uint32_t)_q); SET32(c->rdx,(uint32_t)(_n%_d)); }'),
    ('idiv', 32, re.compile(
        r'\{\s*int64_t _n=\(int64_t\)\(\(\(uint64_t\)R32\(c->rdx\)<<32\)'
        r'\|R32\(c->rax\)\);'
        r' int32_t _d=\(int32_t\)\((?P<expr>.+?)\);'
        r' SET32\(c->rax,\(uint32_t\)\(_n/_d\)\);'
        r' SET32\(c->rdx,\(uint32_t\)\(_n%_d\)\); \}' + _VA, re.S),
     '{ int64_t _n=(int64_t)(((uint64_t)R32(c->rdx)<<32)|R32(c->rax));'
     ' int32_t _d=(int32_t)({expr});'
     ' if (_d==0) RECOMP_TODO({va}, "idiv32: divide by zero");'
     ' if (_n==(-9223372036854775807LL-1) && _d==-1)'
     ' RECOMP_TODO({va}, "idiv32: quotient overflow");'
     ' int64_t _q=_n/_d;'
     ' if (_q>2147483647LL || _q<(-2147483647LL-1))'
     ' RECOMP_TODO({va}, "idiv32: quotient overflow");'
     ' SET32(c->rax,(uint32_t)(int32_t)_q);'
     ' SET32(c->rdx,(uint32_t)(int32_t)(_n%_d)); }'),
    ('div', 16, re.compile(
        r'\{\s*uint32_t _n=\(\(uint32_t\)R16\(c->rdx\)<<16\)\|R16\(c->rax\);'
        r' uint16_t _d=\(uint16_t\)\((?P<expr>.+?)\);'
        r' SET16\(c->rax,_n/_d\); SET16\(c->rdx,_n%_d\); \}' + _VA, re.S),
     '{ uint32_t _n=((uint32_t)R16(c->rdx)<<16)|R16(c->rax);'
     ' uint16_t _d=(uint16_t)({expr});'
     ' if (_d==0) RECOMP_TODO({va}, "div16: divide by zero");'
     ' uint32_t _q=_n/_d;'
     ' if (_q>0xFFFFu) RECOMP_TODO({va}, "div16: quotient overflow");'
     ' SET16(c->rax,_q); SET16(c->rdx,_n%_d); }'),
    ('idiv', 16, re.compile(
        r'\{\s*int32_t _n=\(int32_t\)\(\(\(uint32_t\)R16\(c->rdx\)<<16\)'
        r'\|R16\(c->rax\)\);'
        r' int16_t _d=\(int16_t\)\((?P<expr>.+?)\);'
        r' SET16\(c->rax,\(uint16_t\)\(int16_t\)\(_n/_d\)\);'
        r' SET16\(c->rdx,\(uint16_t\)\(int16_t\)\(_n%_d\)\); \}' + _VA, re.S),
     '{ int32_t _n=(int32_t)(((uint32_t)R16(c->rdx)<<16)|R16(c->rax));'
     ' int16_t _d=(int16_t)({expr});'
     ' if (_d==0) RECOMP_TODO({va}, "idiv16: divide by zero");'
     ' if (_n==(-2147483647-1) && _d==-1)'
     ' RECOMP_TODO({va}, "idiv16: quotient overflow");'
     ' int32_t _q=_n/_d;'
     ' if (_q>32767 || _q<-32768)'
     ' RECOMP_TODO({va}, "idiv16: quotient overflow");'
     ' SET16(c->rax,(uint16_t)(int16_t)_q);'
     ' SET16(c->rdx,(uint16_t)(int16_t)(_n%_d)); }'),
    ('div', 8, re.compile(
        r'\{\s*uint16_t _n=R16\(c->rax\);'
        r' uint8_t _d=\(uint8_t\)\((?P<expr>.+?)\);'
        r' SET8L\(c->rax,_n/_d\); SET8H\(c->rax,_n%_d\); \}' + _VA, re.S),
     '{ uint16_t _n=R16(c->rax);'
     ' uint8_t _d=(uint8_t)({expr});'
     ' if (_d==0) RECOMP_TODO({va}, "div8: divide by zero");'
     ' uint16_t _q=_n/_d;'
     ' if (_q>0xFFu) RECOMP_TODO({va}, "div8: quotient overflow");'
     ' SET8L(c->rax,_q); SET8H(c->rax,_n%_d); }'),
    ('idiv', 8, re.compile(
        r'\{\s*int16_t _n=\(int16_t\)R16\(c->rax\);'
        r' int8_t _d=\(int8_t\)\((?P<expr>.+?)\);'
        r' SET8L\(c->rax,\(uint8_t\)\(int8_t\)\(_n/_d\)\);'
        r' SET8H\(c->rax,\(uint8_t\)\(int8_t\)\(_n%_d\)\); \}' + _VA, re.S),
     '{ int16_t _n=(int16_t)R16(c->rax);'
     ' int8_t _d=(int8_t)({expr});'
     ' if (_d==0) RECOMP_TODO({va}, "idiv8: divide by zero");'
     ' if (_n==-32768 && _d==-1)'
     ' RECOMP_TODO({va}, "idiv8: quotient overflow");'
     ' int16_t _q=_n/_d;'
     ' if (_q>127 || _q<-128)'
     ' RECOMP_TODO({va}, "idiv8: quotient overflow");'
     ' SET8L(c->rax,(uint8_t)(int8_t)_q);'
     ' SET8H(c->rax,(uint8_t)(int8_t)(_n%_d)); }'),
]

# RECOMP_TODO(0x..., "pmulld xmm1, xmm2"); register form.
PMULLD_RE = re.compile(
    r'RECOMP_TODO\(\s*0x[0-9a-fA-F]+\s*,\s*"pmulld xmm(\d+),\s*xmm(\d+)"\s*\);')
# RECOMP_TODO(0x..., "pmulld xmm3, xmmword ptr [rax + rcx*4 + 0x10]");
PMULLD_MEM_RE = re.compile(
    r'RECOMP_TODO\(\s*(0x[0-9a-fA-F]+)\s*,\s*"pmulld xmm(\d+),\s*'
    r'xmmword ptr \[([^\]]+)\]"\s*\);')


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


def fix_narrow(text, counts):
    for mnem, _bits, rx, tmpl in NARROW:
        def repl(m, mnem=mnem, tmpl=tmpl):
            counts[mnem + '_narrow'] += 1
            va = '0x%X' % int(m.group('va'), 16) if m.group('va') else '0'
            return tmpl.replace('{expr}', m.group('expr')).replace('{va}', va)
        text = rx.sub(repl, text)
    return text


_ADDR_REGS = REGS  # 64-bit names only; 32-bit addr regs stay TODO


def _pmulld_addr(text, m, va, addr):
    """Capstone op_str address -> lifter-style C address expression,
    or None if the shape is not exactly reconstructable. Mirrors
    lift64_cpu.addr_expr: base, index*scale, disp terms joined by +,
    negative disp as (int64_t)(-N), rip-relative as GVA(target)."""
    terms = re.findall(r'([+-]?)\s*([^+-]+)', addr.strip())
    if not terms or ''.join(s + t for s, t in terms).replace(' ', '') \
            != addr.replace(' ', ''):
        return None
    out, seen_reg = [], False
    for sign, term in terms:
        term = term.strip()
        if sign == '-' and not out:
            return None
        mm = re.fullmatch(r'([a-z][a-z0-9]*)(?:\*(\d+))?', term)
        if mm and sign != '-':
            reg, scale = mm.group(1), mm.group(2)
            if reg == 'rip' and not scale and not out and len(terms) <= 2:
                # Target = next-insn VA + disp; next VA is the first
                # per-line comment after this one with a larger VA.
                nxt = None
                for cm in re.finditer(r'/\*\s*([0-9a-fA-F]{12}):',
                                      text[m.end():m.end() + 4000]):
                    cand = int(cm.group(1), 16)
                    if va < cand <= va + 16:
                        nxt = cand
                        break
                    if cand > va + 16:
                        break
                if nxt is None:
                    return None
                disp = 0
                if len(terms) == 2:
                    s2, t2 = terms[1]
                    if not re.fullmatch(r'0x[0-9a-fA-F]+|\d+', t2.strip()):
                        return None
                    disp = int(t2.strip(), 0)
                    if s2 == '-':
                        disp = -disp
                return 'GVA(0x%X)' % (nxt + disp)
            if reg not in _ADDR_REGS:
                return None
            if scale and scale not in ('1', '2', '4', '8'):
                return None
            seen_reg = True
            out.append('c->%s%s' % (reg, ('*' + scale) if scale else ''))
            continue
        if re.fullmatch(r'0x[0-9a-fA-F]+|\d+', term):
            if not seen_reg:
                return None  # absolute: GVA-or-raw unknowable here
            val = int(term, 0)
            out.append('(int64_t)(-%d)' % val if sign == '-'
                       else '0x%Xull' % val)
            continue
        return None
    if not out:
        return None
    return '(' + ' + '.join(out) + ')'


def fix_pmulld(text, counts):
    def lanes(d):
        return ' '.join(
            'c->xmm[%d].u32[%d]=(uint32_t)((int64_t)_d.i32[%d]*_s.i32[%d]);'
            % (d, i, i, i) for i in range(4))

    def repl(m):
        d, s = int(m.group(1)), int(m.group(2))
        if d > 15 or s > 15:
            return m.group(0)
        counts['pmulld'] += 1
        return ('{ XMM _d=c->xmm[%d], _s=c->xmm[%d]; %s }' % (d, s, lanes(d)))
    text = PMULLD_RE.sub(repl, text)

    def repl_mem(m):
        va, d = int(m.group(1), 16), int(m.group(2))
        if d > 15:
            return m.group(0)
        addr = _pmulld_addr(text, m, va, m.group(3))
        if addr is None:
            return m.group(0)  # unparsed shape: honest TODO
        counts['pmulld_mem'] += 1
        return ('{ XMM _d=c->xmm[%d], _s=rdxm(%s); %s }'
                % (d, addr, lanes(d)))
    return PMULLD_MEM_RE.sub(repl_mem, text)


# `dispatch(c, X); return;` is a guest jump, not a call: the call
# shape is push64 + dispatch + rip=next, never an immediate return.
# Allow the lifter's per-line /* VA: ... */ comments and an
# ES3_EH_LEAVE between dispatch and return, literal or simple
# register/variable/indirect targets, c or cpu parameter name.
TAIL_RE = re.compile(
    r'\bdispatch\((c|cpu),\s*'
    r'(0x[0-9A-Fa-f]+[uU][lL][lL]|c->[a-z][a-z0-9]*|cpu->[a-z][a-z0-9]*'
    r'|_[a-z][a-z0-9_]*|rd64\((?:[^()]|\([^()]*\))*\))\);'
    r'((?:\s|/\*[^*]*\*/|ES3_EH_LEAVE\(\);'
    r'|(?:c|cpu)->rip\s*=\s*[^;]+;)*return\s*;)')


def fix_tail(text, counts):
    text, n = TAIL_RE.subn(r'dispatch_jmp(\1, \2);\3', text)
    counts['tail_jmp'] += n
    return text


def main():
    gen, obj = sys.argv[1], sys.argv[2]
    pattern = sys.argv[3] if len(sys.argv) > 3 else '*.c'
    counts = {'bnd_jcc': 0, 'bnd_ret': 0, 'bnd_jmp': 0,
              'bnd_call': 0, 'div128': 0, 'idiv128': 0,
              'div_narrow': 0, 'idiv_narrow': 0,
              'pmulld': 0, 'pmulld_mem': 0, 'tail_jmp': 0}
    changed = []
    for cf in sorted(glob.glob(os.path.join(gen, pattern))):
        text = open(cf, errors='ignore').read()
        new = fix_pmulld(fix_narrow(
            fix_div(fix_idiv(fix_bnd(fix_jcc(text, counts), counts), counts),
                    counts), counts), counts)
        new = fix_tail(new, counts)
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
          'div128=%d idiv128=%d div_narrow=%d idiv_narrow=%d '
          'pmulld=%d pmulld_mem=%d tail_jmp=%d changed_files=%d%s' % (
              counts['bnd_jcc'], counts['bnd_ret'], counts['bnd_jmp'],
              counts['bnd_call'], counts['div128'], counts['idiv128'],
              counts['div_narrow'], counts['idiv_narrow'],
              counts['pmulld'], counts['pmulld_mem'], counts['tail_jmp'],
              len(changed),
              (' (' + ' '.join(changed[:20]) + ')') if changed else ''))
    return 0


if __name__ == '__main__':
    sys.exit(main())
