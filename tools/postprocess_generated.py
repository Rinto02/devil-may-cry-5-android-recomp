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
import hashlib
import os
import re
import sys

# Stamp version: bump when transform semantics change. Per-file stamp
# (obj/<name>.ppstamp = version:size:mtime_ns) lets auto-closure
# rounds skip the 179 huge chunk files entirely instead of running
# every regex over all of them each round (device 2026-12-27:
# Ctrl+C inside fix_tail TAIL_RE on a round that changed nothing).
PP_VERSION = 'pp4-bittest'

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


LABEL_RE = re.compile(r'\b(L_[0-9A-Fa-f]+)\s*:')


def _labels(text):
    return {m.group(1).upper() for m in LABEL_RE.finditer(text)}


def fix_jcc(text, counts, labels=None):
    if labels is None:
        labels = _labels(text)
    def repl(m):
        va, mnem, target = m.group(1), m.group(2), int(m.group(3), 16)
        cond = CONDS.get(mnem)
        if cond is None:
            return m.group(0)
        counts['bnd_jcc'] += 1
        label = 'L_%012X' % target
        # Goto only if this TU defines the label; else the lifter's own
        # cross-function form (dispatch + return) is the exact shape.
        if label in labels:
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


def fix_bnd(text, counts, labels=None):
    if labels is None:
        labels = _labels(text)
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
                if label in labels:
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
# Line-window matcher (was one whole-file regex whose separator
# group backtracked over huge chunks every auto-closure round):
# a dispatch line, then only comment / ES3_EH_LEAVE / rip-assign
# lines, then return; -- all within a 5-line window. Same-line
# forms (dispatch; return; / dispatch; rip=..; return;) included.
TAIL_HEAD_RE = re.compile(
    r'\bdispatch\((c|cpu),\s*'
    r'(0x[0-9A-Fa-f]+[uU][lL][lL]|c->[a-z][a-z0-9]*|cpu->[a-z][a-z0-9]*'
    r'|_[a-z][a-z0-9_]*|rd64\((?:[^()]|\([^()]*\))*\))\);')
TAIL_SEP_RE = re.compile(
    r'^(?:\s|/\*[^*]*\*/|ES3_EH_LEAVE\(\);'
    r'|(?:c|cpu)->rip\s*=\s*[^;\n]{1,80};)*$')
TAIL_RET_RE = re.compile(
    r'^(?:\s|/\*[^*]*\*/|ES3_EH_LEAVE\(\);'
    r'|(?:c|cpu)->rip\s*=\s*[^;\n]{1,80};)*return\s*;')


def fix_tail(text, counts):
    if 'dispatch(' not in text:
        return text
    lines = text.split('\n')
    out = []
    i = 0
    while i < len(lines):
        line = lines[i]
        m = TAIL_HEAD_RE.search(line)
        if not m:
            out.append(line); i += 1; continue
        rest = line[m.end():]
        # Same line: separators then return;
        if TAIL_RET_RE.match(rest):
            out.append(line[:m.start()] + 'dispatch_jmp(%s, %s);%s'
                       % (m.group(1), m.group(2), rest))
            counts['tail_jmp'] += 1; i += 1; continue
        # Dispatch ends the line (only separators after it): look
        # ahead up to 4 separator-only lines for the return line.
        if TAIL_SEP_RE.match(rest):
            j = i + 1
            while j < len(lines) and j <= i + 4 and \
                    TAIL_SEP_RE.match(lines[j]) and \
                    not TAIL_RET_RE.match(lines[j]):
                j += 1
            if j < len(lines) and j <= i + 4 and \
                    TAIL_RET_RE.match(lines[j]):
                out.append(line[:m.start()] + 'dispatch_jmp(%s, %s);%s'
                           % (m.group(1), m.group(2), rest))
                counts['tail_jmp'] += 1; i += 1; continue
        out.append(line); i += 1
    return '\n'.join(out)


# x86 XCHG with memory is always locked, and LOCK-prefixed
# read-modify-write is atomic. pcrecomp 8988811 emits both as a plain
# load then store (only XADD/CMPXCHG use atomics), so guest spinlocks,
# job counters and refcounts break on multi-core: device 2026-12-28
# loading stall, one thread spinning forever on a lock nobody held.
# A misaligned operand keeps the old statement (ARM64 atomics fault).
_CM = r'(?P<cm>[ \t]*/\* [0-9A-Fa-f]+: '
XCHG_RE = re.compile(
    r'^(?P<ind>[ \t]*)(?P<old>\{ uint64_t _t = rd(?P<w>8|16|32|64)'
    r'\((?P<a>[^;]+?)\); wr(?P=w)\((?P=a), \(uint(?P=w)_t\)'
    r'\((?P<reg>[^;]+)\)\); (?P<back>[^;]+;) \})'
    + _CM + r'xchg .*?\*/)$', re.M)
LOCK_RE = re.compile(
    r'^(?P<ind>[ \t]*)(?P<old>wr(?P<w>8|16|32|64)\((?P<a>[^;]+?), '
    r'\(uint(?P=w)_t\)\((?P<expr>[^;]+)\)\);)'
    + _CM + r'lock (?!xadd|cmpxchg).*?\*/)$', re.M)
# A locked instruction still in the plain-store shape after rewriting.
LEFT_RE = re.compile(
    r'^[ \t]*(?:wr(?:8|16|32|64)\(|\{ uint64_t _t = )[^\n]*/\* '
    r'[0-9A-Fa-f]+: (?:lock (?!xadd|cmpxchg)|xchg [^\n]*ptr \[)', re.M)


def fix_atomics(text, counts):
    def xchg(m):
        counts['atomic_xchg'] += 1
        ind, w = m.group('ind'), m.group('w')
        return (
            '%s{ uint64_t _a = (uint64_t)(%s);%s\n'
            '%s  if (!(_a & %du)) { uint64_t _t = __atomic_exchange_n('
            '(uint%s_t *)(uintptr_t)_a, (uint%s_t)(%s), __ATOMIC_SEQ_CST); '
            '%s }\n'
            '%s  else %s }'
            % (ind, m.group('a'), m.group('cm'),
               ind, int(w) // 8 - 1, w, w, m.group('reg'), m.group('back'),
               ind, m.group('old')))

    def lock(m):
        ind, w, expr = m.group('ind'), m.group('w'), m.group('expr')
        load = 'rd%s(%s)' % (w, m.group('a'))
        if load not in expr:
            return m.group(0)
        counts['atomic_lock'] += 1
        return (
            '%s{ uint64_t _a = (uint64_t)(%s);%s\n'
            '%s  if (!(_a & %du)) { uint%s_t *_p = (uint%s_t *)(uintptr_t)_a, '
            '_o = __atomic_load_n(_p, __ATOMIC_SEQ_CST), _n;\n'
            '%s    uint64_t _f = eflags_pack(c);\n'
            '%s    do { eflags_unpack(c, _f); _n = (uint%s_t)(%s); }\n'
            '%s    while (!__atomic_compare_exchange_n(_p, &_o, _n, 0, '
            '__ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST)); }\n'
            '%s  else %s }'
            % (ind, m.group('a'), m.group('cm'),
               ind, int(w) // 8 - 1, w, w,
               ind,
               ind, w, expr.replace(load, '_o'),
               ind,
               ind, m.group('old')))

    return LOCK_RE.sub(lock, XCHG_RE.sub(xchg, text))


# x86 BT/BTS/BTR/BTC with a MEMORY operand and a REGISTER bit index
# addresses a bit string: the signed index selects the word
# (base + (index >> log2(width)) * width/8), not only the bit inside
# it. pcrecomp 8988811 masks the index and always touches [base], so
# any bitset wider than one operand reads and corrupts the wrong word.
# It also masks 16-bit forms with 31 instead of 15. Found by
# differential test against real x86 (2027-01-01).
_BT_IDX = r'(?:R(?:16|32)\(c->\w+\)|c->\w+)'
_BT_OPS = r'op_bt[src]?'
_BT_LOG = {'16': 4, '32': 5, '64': 6}
# Already rewritten to atomics by an earlier run (pp3 trees).
BT_ATOMIC_RE = re.compile(
    r'\{ uint64_t _a = \(uint64_t\)\((?P<a>[^\n]+)\);'
    r'(?P<cm>[ \t]*/\* [0-9A-Fa-f]+: lock bt[src] [^\n]*\*/)\n'
    r'(?P<mid>[^\n]*\n[^\n]*\n[^\n]*?_n = \(uint(?P<w>16|32|64)_t\)\(' +
    r'(?P<op>op_bt[src])\(c, _o, )(?P<idx>' + _BT_IDX + r'), (?P<sz>[248])\)'
    r'(?P<mid2>\); \}\n[^\n]*\n)'
    r'(?P<ind>[ \t]*)else wr(?P=w)\((?P=a), \(uint(?P=w)_t\)\((?P=op)\(c, '
    r'rd(?P=w)\((?P=a)\), (?P=idx), (?P=sz)\)\)\); \}')
# Raw lifter shapes, one statement per line.
BT_MEM_RE = re.compile(
    r'^(?P<ind>[ \t]*)(?P<stmt>(?:op_bt\(c, |wr(?:16|32|64)\()[^\n]*?)'
    r'(?P<cm>[ \t]*/\* [0-9A-Fa-f]+: (?:lock )?bt[src]? '
    r'(?:word|dword|qword) ptr [^\n]*\*/)$', re.M)
BT_REG16_RE = re.compile(
    r'(op_bt[src]?\(c, R16\(c->\w+\), )(R16\(c->\w+\))(, 2\))')


def _bt_mask(idx, w):
    return '((%s) & %du)' % (idx, int(w) - 1)


def _bt_addr(addr, idx, w):
    return ('(uint64_t)(%s) + (uint64_t)(((int64_t)(int%s_t)(%s) >> %d) * %d)'
            % (addr, w, idx, _BT_LOG[w], int(w) // 8))


def fix_bittest(text, counts):
    def atomic(m):
        counts['bittest'] += 1
        a, idx, w = m.group('a'), m.group('idx'), m.group('w')
        na, ni = _bt_addr(a, idx, w), _bt_mask(idx, w)
        return ('{ uint64_t _a = %s;%s\n%s%s, %s)%s'
                '%selse wr%s(%s, (uint%s_t)(%s(c, rd%s(%s), %s, %s))); }'
                % (na, m.group('cm'), m.group('mid'), ni, m.group('sz'),
                   m.group('mid2'), m.group('ind'), w, na, w, m.group('op'),
                   w, na, ni, m.group('sz')))

    def mem(m):
        stmt = m.group('stmt')
        f = re.search(r'rd(16|32|64)\((.*)\), (' + _BT_IDX + r'), ([248])\)',
                      stmt)
        if not f:
            return m.group(0)  # immediate index, or already fixed
        w, addr, idx = f.group(1), f.group(2), f.group(3)
        counts['bittest'] += 1
        stmt = stmt.replace(addr, _bt_addr(addr, idx, w))
        stmt = stmt.replace(', %s, %s)' % (idx, f.group(4)),
                            ', %s, %s)' % (_bt_mask(idx, w), f.group(4)))
        return m.group('ind') + stmt + m.group('cm')

    def reg16(m):
        counts['bittest'] += 1
        return m.group(1) + _bt_mask(m.group(2), '16') + m.group(3)

    text = BT_ATOMIC_RE.sub(atomic, text)
    text = BT_MEM_RE.sub(mem, text)
    return BT_REG16_RE.sub(reg16, text)


def _process_file(args):
    cf, obj = args
    counts = {'bnd_jcc': 0, 'bnd_ret': 0, 'bnd_jmp': 0,
              'bnd_call': 0, 'div128': 0, 'idiv128': 0,
              'div_narrow': 0, 'idiv_narrow': 0,
              'pmulld': 0, 'pmulld_mem': 0, 'tail_jmp': 0,
              'atomic_xchg': 0, 'atomic_lock': 0, 'atomic_left': 0,
              'bittest': 0}
    base = os.path.basename(cf)
    stamp_path = os.path.join(obj, base[:-2] + '.ppstamp')
    st = os.stat(cf)
    stamp = '%s:%d:%d' % (PP_VERSION, st.st_size, st.st_mtime_ns)
    try:
        with open(stamp_path) as f:
            if f.read().strip() == stamp:
                return base, counts, False, True  # skipped, unchanged
    except OSError:
        pass
    with open(cf, errors='ignore') as f:
        text = f.read()
    new = text
    # Substring gates: most chunks need only one family; never run
    # a regex family whose trigger text is absent.
    if 'RECOMP_TODO' in new:
        labels = _labels(new)
        new = fix_jcc(new, counts, labels)
        new = fix_bnd(new, counts, labels)
        if '128-bit numerator' in new:
            new = fix_idiv(new, counts)
            new = fix_div(new, counts)
        if 'pmulld' in new:
            new = fix_pmulld(new, counts)
    if '/_d' in new:
        new = fix_narrow(new, counts)
    new = fix_tail(new, counts)
    # Before atomics, so LOCK forms carry the fixed address.
    if 'op_bt' in new:
        new = fix_bittest(new, counts)
    # Rewritten lines no longer match, so reruns are no-ops.
    if 'xchg ' in new or ': lock ' in new:
        new = fix_atomics(new, counts)
        counts['atomic_left'] += len(LEFT_RE.findall(new))
    changed = new != text
    if changed:
        with open(cf, 'w') as f:
            f.write(new)
        # Invalidate only this chunk's compile stamp.
        try:
            os.remove(os.path.join(obj, base[:-2] + '.o.flags'))
        except OSError:
            pass
        st = os.stat(cf)
        stamp = '%s:%d:%d' % (PP_VERSION, st.st_size, st.st_mtime_ns)
    # Stamp AFTER processing (even unchanged): an interrupted run
    # reprocesses only the file it died in, never all 179.
    try:
        os.makedirs(obj, exist_ok=True)
        with open(stamp_path, 'w') as f:
            f.write(stamp + '\n')
    except OSError:
        pass
    return base, counts, changed, False


def main():
    gen, obj = sys.argv[1], sys.argv[2]
    pattern = sys.argv[3] if len(sys.argv) > 3 else '*.c'
    counts = {'bnd_jcc': 0, 'bnd_ret': 0, 'bnd_jmp': 0,
              'bnd_call': 0, 'div128': 0, 'idiv128': 0,
              'div_narrow': 0, 'idiv_narrow': 0,
              'pmulld': 0, 'pmulld_mem': 0, 'tail_jmp': 0,
              'atomic_xchg': 0, 'atomic_lock': 0, 'atomic_left': 0,
              'bittest': 0}
    files = sorted(glob.glob(os.path.join(gen, pattern)))
    jobs = [(cf, obj) for cf in files]
    results = None
    if len(jobs) > 4 and os.environ.get('PP_SERIAL') != '1':
        try:
            from concurrent.futures import ProcessPoolExecutor
            workers = min(len(jobs), os.cpu_count() or 4)
            with ProcessPoolExecutor(max_workers=workers) as ex:
                results = list(ex.map(_process_file, jobs))
        except Exception:
            results = None  # fall back serial, never fail the round
    if results is None:
        results = [_process_file(j) for j in jobs]
    changed = []
    skipped = 0
    for base, c, ch, sk in results:
        for k in counts:
            counts[k] += c[k]
        if ch:
            changed.append(base)
        if sk:
            skipped += 1
    print('postprocess: bnd_jcc=%d bnd_ret=%d bnd_jmp=%d bnd_call=%d '
          'div128=%d idiv128=%d div_narrow=%d idiv_narrow=%d '
          'pmulld=%d pmulld_mem=%d tail_jmp=%d atomic_xchg=%d '
          'atomic_lock=%d atomic_left=%d bittest=%d changed_files=%d '
          'skipped_files=%d%s' % (
              counts['bnd_jcc'], counts['bnd_ret'], counts['bnd_jmp'],
              counts['bnd_call'], counts['div128'], counts['idiv128'],
              counts['div_narrow'], counts['idiv_narrow'],
              counts['pmulld'], counts['pmulld_mem'], counts['tail_jmp'],
              counts['atomic_xchg'], counts['atomic_lock'],
              counts['atomic_left'], counts['bittest'],
              len(changed), skipped,
              (' (' + ' '.join(changed[:20]) + ')') if changed else ''))
    return 0


if __name__ == '__main__':
    sys.exit(main())
