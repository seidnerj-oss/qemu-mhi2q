#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (c) 2026 seidnerj
"""Translate an NVIDIA Tegra (AR20) fragment program into GLSL.

The input is a glShaderBinary of format 0x890b, which ends with an "AR20-BIN"
block: 8 signature bytes, two words, then a host1x command stream that loads
the GR3D fragment units (PSEQ, MFU, TEX, ALU, DW). Field layouts follow the grate project's reverse-engineered notes
(github.com/grate-driver/grate, docs/fragment-shader-isa.md and
docs/assembler-syntax.md); this is an independent reader of them.

Semantics this reader assumes beyond grate's notes, inferred from compiled
programs and not checked on hardware:
- each instruction fetches (PSEQ, MFU, TEX) into its row, 4 registers per
  row, and its ALU packets run one instruction later;
- ALU "mad" is rA*rB + rC*rD, where rD is the raw rB or rC register (only
  its own minus-one and abs bits apply) or 1.0 when disabled;
- "send" adds the slot's A*B product (not its C*D term) into ALU0 (from
  ALU1/ALU2) or ALU2 (from ALU3); dN is the previous packet's slot N result;
- uniform cN registers come from the reflection data's uniform map
  (float entries, kinds 5 and 9: reg >> 17; samplers, kind 3: reg >> 16;
  kind 8, and kind 9 on vectors: fx10 components in register halves from
  half slot x >> 16; 0xf001: unused, no register; other kinds are
  rejected) and the constant words at its end;
- the fp20 and fx10 number formats and the operand modifier bits (abs,
  neg, x2, minus-one) in _operand;
- the programs blend in the shader: PSEQ loads the framebuffer pixel and
  the ALUs compute src + fb*(1-src.a).
A program is translated only if every field it uses is understood and the
result, evaluated with random inputs, really is src + fb*(1-src.a); the GLSL
then emits src and the host blends ONE, ONE_MINUS_SRC_ALPHA. Anything else
returns None and the caller keeps its stand-in.
"""
import random
import math
import struct

PSEQ, MFU_SCHED, MFU, TEX, ALU_SCHED, ALU, DW = 0x541, 0x601, 0x604, 0x701, 0x801, 0x804, 0x901
UNITS = (PSEQ, MFU_SCHED, MFU, TEX, ALU_SCHED, ALU, DW)
ALU_NOP = (0x000fe7e8, 0x3e41f200)
GL_TYPES = (0x1406, 0x8b50, 0x8b51, 0x8b52, 0x8b5c, 0x8b5e)
VEC_SIZE = {0x1406: 1, 0x8b50: 2, 0x8b51: 3, 0x8b52: 4}
SIZES = {'float': 1, 'vec2': 2, 'vec3': 3, 'vec4': 4}


class Unsupported(Exception):
    pass


def host1x(data):
    """Run the AR20-BIN host1x stream: ({unit register: [words]}, {reg: last value})."""
    tag = data.find(b'AR20-BIN')
    if tag < 0:
        raise Unsupported('no AR20-BIN block')
    off = tag + 16
    words = struct.unpack_from(f'<{(len(data) - off) // 4}I', data, off)
    units, regs = {k: [] for k in UNITS}, {}

    def write(reg, value):
        if reg in units:
            units[reg].append(value)
        else:
            regs[reg] = value

    i = 0
    while i < len(words):
        w = words[i]
        i += 1
        op, reg = w >> 28, (w >> 16) & 0xfff
        if op in (0, 3):                       # SETCL (6-bit mask), MASK
            mask = w & (0x3f if op == 0 else 0xffff)
            for b in range(16):
                if mask >> b & 1:
                    write(reg + b, words[i])
                    i += 1
        elif op in (1, 2):                     # INCR, NONINCR
            for k in range(w & 0xffff):
                write(reg + (k if op == 1 else 0), words[i])
                i += 1
        elif op == 4:                          # IMM
            write(reg, w & 0xffff)
        else:
            break
    return units, regs


def fp20(v):
    if v & 0x7ffff == 0:
        return 0.0
    return (-1 if v >> 19 & 1 else 1) * (1 + (v & 0x1fff) / 8192) * 2.0 ** ((v >> 13 & 63) - 31)


def fx10(v):
    v &= 0x3ff
    return (v - 0x400 if v & 0x200 else v) / 256


def reflection(data):
    """Varying TRAM slots {name: [(code, row), ...]}, uniform map
    {('c'|'s', n): name} and the uniform/constant register words, from the
    data before AR20-BIN. A varying can have several records under the same
    name, each placing some of its components (a vec3 texture coordinate
    split over two TRAM rows, for one), so every record is kept."""
    tag = data.find(b'_BU ')
    if tag < 0:
        raise Unsupported('no _BU block')
    start = tag + 8
    while data[start] == 0:
        start += 1
    end = data.index(b'\0\0', start)
    names, pos = {}, start
    while pos < end:
        stop = data.index(b'\0', pos)
        name = data[pos:stop].decode('latin-1')
        if not name.isidentifier():
            break
        names[pos - start] = name
        pos = stop + 1
    base = (end + 4) & ~3
    w = struct.unpack_from(f'<{(data.find(b"AR20-BIN") - base) // 4}I', data, base)
    varyings, uniforms, i, last = {}, [], 0, None
    while i + 4 <= len(w):
        r = w[i:i + 8]
        name = names.get(r[0])
        if name and len(r) > 6 and r[1] == r[2] == len(name) and r[3] in GL_TYPES[:4]:
            varyings.setdefault(name, []).append((r[5], r[6]))
            i += 7
        elif name and len(r) > 7 and r[6] == 0xffffffff and r[1] in GL_TYPES:
            uniforms.append((name, r[1]))
            i += 8
            last = i
        else:
            i += 1
    if last is None:
        raise Unsupported('no uniforms')
    umap, pos = {}, last
    for name, ty in uniforms:
        # A uniform's register entries run up to a zero word. Entry layout: bits 0-7 kind, 8-11 first
        # component, 12-15 component count - 1, 16+ register or half slot.
        ents = []
        while w[pos]:
            ents.append(w[pos])
            pos += 1
        pos += 1
        size = VEC_SIZE.get(ty, 1)
        for x in ents:
            kind, first, count = x & 0xff, x >> 8 & 0xf, (x >> 12 & 0xf) + 1
            if x == 0xf001:
                # No register: the compiler dropped this uniform.
                continue
            if kind == 3 and len(ents) == 1:
                umap[('s', x >> 16)] = name
            elif kind == 5 and size > 1 and len(ents) == 1 and not first:
                # One fp20 component per register from x >> 17 up (0x2005 on
                # a vec4 loads .xyz into c0..c2).
                if count > size:
                    raise Unsupported(f'uniform {name} entry {x:#x}')
                for c in range(count):
                    umap[('c', (x >> 17) + c)] = f'{name}.{"xyzw"[c]}'
            elif kind in (5, 9) and size == 1 and len(ents) == 1:
                umap[('c', x >> 17)] = name
            elif kind == 8 or (kind == 9 and size > 1):
                # fx10 components in register halves: half slot s is
                # c(s >> 1), low half if s is even. Kind 8 is one component;
                # kind 9 on a vector is count of them (0x21109: .y in c1.l,
                # .z in c1.h).
                n = 1 if kind == 8 else count
                if first + n > size:
                    raise Unsupported(f'uniform {name} entry {x:#x}')
                for c in range(n):
                    slot = (x >> 16) + c
                    umap[('x', slot >> 1, 'lh'[slot & 1])] = name + (f'.{"xyzw"[first + c]}' if size > 1 else '')
            else:
                # Other entry kinds (0x3005, kind 9 floats with several
                # entries, ...) are not decoded; reading such a uniform as a
                # constant would be wrong.
                raise Unsupported(f'uniform {name} entry {x:#x}')
    # Sampler slots: the entries number them in name order, but a sampler
    # named "Texture" (Kanzi's material texture) is slot 0 and the others
    # follow in name order. Inferred from few programs: only this order pairs
    # each sampler with its own coordinate varying.
    order = [umap[k] for k in sorted(k for k in umap if k[0] == 's')]
    if 'Texture' in order[1:]:
        order = ['Texture'] + [n for n in order if n != 'Texture']
        for k in [k for k in umap if k[0] == 's']:
            del umap[k]
        umap.update({('s', s): n for s, n in enumerate(order)})
    j = w.index(0x2015)
    if w[j + 4] != w[j + 5] or w[j + 4] % 4:
        raise Unsupported('register count')
    # After the 0x2015 header come ten 0xffffffff, two header words (often
    # 0, 0; small integers such as 2, 4 when uniforms sit in fx10 halves),
    # then the stored registers from c0. Trailing registers that hold only
    # uniforms are not stored, so the table can be shorter than the
    # register count: read it from its start, not back from the end.
    ff = [k for k in range(j, len(w)) if w[k] == 0xffffffff]
    if len(ff) != 10 or ff != list(range(ff[0], ff[0] + 10)):
        raise Unsupported('register table header')
    table = w[ff[-1] + 3:]
    if len(table) > w[j + 4] // 4:
        raise Unsupported('register words')
    return varyings, umap, table


# Expression nodes: ('c', float) constant, ('v', glsl) input, ('t', temp),
# ('fb', i) framebuffer channel, ('+', a, b), ('*', a, b), ('neg', a),
# ('abs', a), ('sat', a), ('min', a, b), ('max', a, b), ('sel', c, a, b)
# meaning c < 0 ? a : b, and ('cc', test, a) meaning 1.0 if a passes test
# ('eq' == 0, 'gt' > 0, 'ge' >= 0, 'ne' != 0) else 0.0.
ZERO, ONE = ('c', 0.0), ('c', 1.0)


def add(a, b):
    if a == ZERO:
        return b
    if b == ZERO:
        return a
    if a[0] == b[0] == 'c':
        return ('c', a[1] + b[1])
    return ('+', a, b)


def mul(a, b):
    if ZERO in (a, b):
        return ZERO
    if a == ONE:
        return b
    if b == ONE:
        return a
    if a[0] == b[0] == 'c':
        return ('c', a[1] * b[1])
    return ('*', a, b)


def neg(a):
    return ('c', -a[1]) if a[0] == 'c' else a[1] if a[0] == 'neg' else ('neg', a)


UNARY = {'abs': abs, 'sat': lambda x: min(max(x, 0.0), 1.0), 'frc': lambda x: x - math.floor(x),
         'rcp': lambda x: 1.0 / x}


def unary(op, a):
    if a[0] == 'c':
        return ('c', UNARY[op](a[1]))
    return (op, a)


CC_TEST = {'eq': lambda x: x == 0.0, 'gt': lambda x: x > 0.0, 'ge': lambda x: x >= 0.0, 'ne': lambda x: x != 0.0}
CC_GLSL = {'eq': '==', 'gt': '>', 'ge': '>=', 'ne': '!='}


def binary_op(op, a, b):
    if a[0] == b[0] == 'c':
        return ('c', (min if op == 'min' else max)(a[1], b[1]))
    return (op, a, b)


def select(c, a, b):
    if c[0] == 'c':
        return a if c[1] < 0.0 else b
    return a if a == b else ('sel', c, a, b)


def condition(test, a):
    if a[0] == 'c':
        return ONE if CC_TEST[test](a[1]) else ZERO
    if test == 'ne' and a[0] == 'cc':
        return a
    return ('cc', test, a)


def lit(x):
    s = repr(float(x))
    return s if 'e' not in s and 'n' not in s else f'{x:.9f}'


def render(n):
    k = n[0]
    if k == 'c':
        return lit(n[1])
    if k in ('v', 't'):
        return n[1]
    if k == 'fb':
        return '0.0'
    if k == '+':
        return f'({render(n[1])}+{render(n[2])})'
    if k == '*':
        return f'{render(n[1])}*{render(n[2])}'
    if k == 'neg':
        return f'(-{render(n[1])})'
    if k in ('min', 'max'):
        return f'{k}({render(n[1])},{render(n[2])})'
    if k == 'sel':
        return f'({render(n[1])}<0.0?{render(n[2])}:{render(n[3])})'
    if k == 'cc':
        return f'({render(n[2])}{CC_GLSL[n[1]]}0.0?1.0:0.0)'
    if k == 'rcp':
        return f'(1.0/{render(n[1])})'
    return f"{ {'abs': 'abs', 'sat': 'clamp', 'frc': 'fract'}[k]}({render(n[1])}{',0.0,1.0' if k == 'sat' else ''})"


def evaluate(n, env):
    k = n[0]
    if k == 'c':
        return n[1]
    if k in ('v', 't', 'fb'):
        return env[n[1]]
    if k == '+':
        return evaluate(n[1], env) + evaluate(n[2], env)
    if k == '*':
        return evaluate(n[1], env) * evaluate(n[2], env)
    if k in ('min', 'max'):
        return (min if k == 'min' else max)(evaluate(n[1], env), evaluate(n[2], env))
    if k == 'sel':
        return evaluate(n[2], env) if evaluate(n[1], env) < 0.0 else evaluate(n[3], env)
    if k == 'cc':
        return 1.0 if CC_TEST[n[1]](evaluate(n[2], env)) else 0.0
    x = evaluate(n[1], env)
    return -x if k == 'neg' else UNARY[k](x)


class Program:
    """One fragment program: temps [(name, kind, node)], outputs [node]x4."""

    def __init__(self, units, rows, varyings, vtypes, umap, consts):
        self.u, self.varyings, self.vtypes, self.umap, self.consts = units, varyings, vtypes, umap, consts
        n = len(units[ALU_SCHED])
        if not n or any(len(units[k]) != n for k in (PSEQ, MFU_SCHED, TEX, DW)):
            raise Unsupported('unit counts')
        if not 1 <= rows <= 4:
            raise Unsupported(f'{rows} register rows')
        self.rows = rows
        self.temps, self.reg, self.d, self.fb, self.ec = [], {}, [{}] * 4, False, None
        self.cr = [{} for _ in range(8)]   # condition registers 64..71: {'l'|'h': node}
        self.tram = self._tram()
        # Instructions run in batches of `rows` (one register row each): every
        # fetch of a batch, then its ALU packets. Inferred from compiled
        # programs, not checked on hardware.
        for s in range(0, n, rows):
            for k in range(s, min(n, s + rows)):
                self._fetch(k)
            for k in range(s, min(n, s + rows)):
                self._alu(k)
        out = [k for k in range(n) if units[DW][k] & 1]
        if len(out) != 1 or units[DW][out[0]] >> 2 & 15 != 1:
            raise Unsupported('color write')
        r = self._row(out[0]) + (2 if units[DW][out[0]] >> 15 & 1 else 0)
        self.out = [self._get(r, 'l'), self._get(r, 'h'), self._get(r + 1, 'l'), self._get(r + 1, 'h')]

    def _tram(self):
        out = {}
        for name, code, row in ((n, c, r) for n, recs in self.varyings.items() for c, r in recs):
            size = SIZES.get(self.vtypes.get(name))
            if not size:
                raise Unsupported(f'varying {name}')
            for c in range(size):
                nib = code >> (4 * c) & 15
                if nib >> 2:
                    glsl = name + ('.' + 'xyzw'[c] if size > 1 else '')
                    out.setdefault((row, nib & 3), {})['_lhf'[nib >> 2]] = ('v', glsl)
        return out

    def _row(self, k):
        return 4 * (k % self.rows)

    def _temp(self, node, kind='float'):
        if node[0] in ('c', 'v', 't', 'fb'):
            return node
        name = f't{len(self.temps)}'
        self.temps.append((name, kind, node))
        return ('t', name)

    def _set(self, r, half, node):
        if half == 'f':
            self.reg[r] = {'f': node}
        else:
            st = self.reg.setdefault(r, {})
            st.pop('f', None)
            st[half] = node

    def _get(self, r, half):
        node = self.reg.get(r, {}).get(half)
        if node is None:
            raise Unsupported(f'r{r}.{half} read before written')
        return node

    def _source(self, r, sub, x10):
        half = 'lh'[sub] if x10 else 'f'
        if r == 31:
            return ONE if sub else ZERO
        if 24 <= r <= 27:
            if half not in self.d[r - 24]:
                raise Unsupported(f'd{r - 24}.{half}')
            return self.d[r - 24][half]
        if 28 <= r <= 30 or 32 <= r <= 63:
            halves = {k[2]: n for k, n in self.umap.items() if k[0] == 'x' and k[1] == r - 32}
            if halves:
                if not x10 or half not in halves:
                    raise Unsupported(f'c{r - 32}.{half} read of a uniform held as fx10 halves')
                return ('v', halves[half])
            if ('c', r - 32) in self.umap:
                name = self.umap[('c', r - 32)]
                if x10 and '.' in name:
                    # A vector component is one fp20 value; an fx10 half of it
                    # has no GLSL equivalent here.
                    raise Unsupported(f'fx10 read of {name}')
                return ('v', name)
            words = self.ec if r < 32 else self.consts
            if words is None:
                raise Unsupported(f'r{r} read before its constants are loaded')
            k = r - 28 if r < 32 else r - 32
            if k >= len(words):
                raise Unsupported(f'constant register {r}')
            return ('c', fx10(words[k] >> (10 * sub)) if x10 else fp20(words[k]))
        if r < 16:
            return self._get(r, half)
        if 64 <= r <= 71:
            # Condition registers hold two fixed10 values (grate fragment-shader-isa.md).
            if half not in self.cr[r - 64]:
                raise Unsupported(f'c{r - 64}.{half}')
            return self.cr[r - 64][half]
        raise Unsupported(f'source register {r}')

    def _operand(self, f):
        v = self._source(f >> 6 & 127, f >> 5 & 1, f >> 3 & 1)
        if f >> 4 & 1:
            v = add(v, ('c', -1.0))
        if f & 4:
            v = unary('abs', v)
        if f & 2:
            v = neg(v)
        return mul(v, ('c', 2.0)) if f & 1 else v

    def _fetch(self, k):
        base, u = self._row(k), self.u
        ps = u[PSEQ][k]
        if ps:
            if ps & ~2 != 0x00810008:
                raise Unsupported(f'pseq {ps:#x}')
            r = base + (2 if ps & 2 else 0)
            for reg, chans in ((r, (0, 1)), (r + 1, (2, 3))):
                self._set(reg, 'l', ('fb', f'fb{chans[0]}'))
                self._set(reg, 'h', ('fb', f'fb{chans[1]}'))
            self.fb = True
        ms = u[MFU_SCHED][k]
        for j in range(ms & 3):
            o = (ms >> 2) + j
            i = u[MFU][2 * o + 1] | u[MFU][2 * o] << 32
            self._sfu(i)
            for c in range(4):
                f = i >> (7 * c) & 127
                kind = f >> 1 & 3
                if not kind:
                    continue
                src = self.tram.get((f >> 3, c))
                if kind == 3 or src is None:
                    raise Unsupported(f'interpolation t{f >> 3}.{"xyzw"[c]}')
                halves = ('f',) if kind == 1 else ('l', 'h')
                for half in halves:
                    if half not in src:
                        raise Unsupported('interpolation format')
                    v = unary('sat', src[half]) if f & 1 else src[half]
                    self._set(base + c, half, v)
        tx = u[TEX][k]
        if tx >> 10 & 1:
            sampler = self.umap.get(('s', tx & 15))
            if tx >> 12 & 1 or sampler is None:
                raise Unsupported('texture fetch')
            cs, dst = base + (2 if tx >> 4 & 1 else 0), base + (2 if tx >> 5 & 1 else 0)
            name = f't{len(self.temps)}'
            self.temps.append((name, 'vec4', ('tex', sampler, self._get(cs, 'f'), self._get(cs + 1, 'f'))))
            for reg, (lo, hi) in ((dst, 'xy'), (dst + 1, 'zw')):
                self._set(reg, 'l', ('t', f'{name}.{lo}'))
                self._set(reg, 'h', ('t', f'{name}.{hi}'))

    def _sfu(self, i):
        """The MFU's special-function op (grate fragment-shader-isa.md):
        opcode bits 54..57, source register bits 58..63. With both
        multipliers unused the result goes back to the source register (as
        in pow: LG2 r2, then an ALU in the same row scales r2).
        RCP with multipliers is the perspective 1/w feeding interpolation,
        and an RCP of a register nothing wrote yet is the same placeholder;
        both leave the registers alone."""
        op, r = i >> 54 & 15, i >> 58 & 63
        if not op:
            return
        muls = i >> 32 & 0x3fffff
        if op == 1 and (muls or 'f' not in self.reg.get(r, {})):
            return
        if op not in (1, 8) or muls:
            raise Unsupported(f'sfu {op}')
        self._set(r, 'f', self._temp(unary('rcp' if op == 1 else 'frc', self._get(r, 'f'))))

    def _alu(self, k):
        s, a = self.u[ALU_SCHED][k], self.u[ALU]
        for j in range(s & 3):
            b = ((s >> 2) + j) * 8
            self._packet([(a[b + 2 * q], a[b + 2 * q + 1]) for q in range(4)])

    def _packet(self, slots):
        live = [(hi, lo) for hi, lo in slots[:3] if (hi, lo) != ALU_NOP]
        if any((lo | hi << 32) >> s >> 6 & 127 in (28, 29, 30) for hi, lo in live for s in (32, 19, 6)):
            hi, lo = slots[3]
            self.ec = [(hi | lo << 32) >> s & 0xfffff for s in (4, 24, 44)]
            slots = slots[:3]
        res = []
        for hi, lo in slots:
            if (hi, lo) == ALU_NOP:
                res.append(None)
                continue
            i = lo | hi << 32
            # ALU word per grate docs/fragment-shader-isa.md: 62..63 opcode
            # (MAD, MIN, MAX, CMP), 60 receive, 57..58 result scale, 54..55
            # condition code (none, ==0, >0, >=0 giving 1.0 or 0.0).
            op, cc, scale = i >> 62, i >> 54 & 3, i >> 57 & 3
            if i >> 60 & 1:
                raise Unsupported('receive')
            ops = [i >> 32 & 0x1fff, i >> 19 & 0x1fff, i >> 6 & 0x1fff]
            A, B, C = (self._operand(f) for f in ops)
            d = i & 63
            if d & 4:
                raw = ops[2 if d >> 5 & 1 else 1]
                D = self._source(raw >> 6 & 127, d >> 4 & 1, d & 1)
                D = add(D, ('c', -1.0)) if d >> 3 & 1 else D
                D = unary('abs', D) if d & 2 else D
            else:
                D = ONE
            r = dict(dst=i >> 47 & 127, wh=i >> 46 & 1, wl=i >> 45 & 1, sat=i >> 56 & 1, send=i >> 61 & 1)
            if i >> 59 & 1:                       # addition disable: two products
                if r['wh'] == r['wl'] or r['send'] or op or cc or scale:
                    raise Unsupported('split multiply')
                p, q = mul(A, B), mul(C, D)
                if r['sat']:
                    p, q = unary('sat', p), unary('sat', q)
                r['l'], r['h'] = (p, q) if r['wl'] else (q, p)
            else:
                p, q = mul(A, B), mul(C, D)
                r['ab'] = p     # what send passes on (A*B only)
                r['v'] = (add(p, q) if op == 0 else binary_op('min', p, q) if op == 1 else
                          binary_op('max', p, q) if op == 2 else select(A, B, q))
                if scale:
                    # Result scale x2, x4 or /2, applied before saturate
                    # (grate fragment-shader-isa.md, bits 57..58).
                    if r['send'] or cc:
                        raise Unsupported('scale with send or condition')
                    r['v'] = mul(r['v'], ('c', (2.0, 4.0, 0.5)[scale - 1]))
                if cc:
                    r['v'] = condition(('eq', 'gt', 'ge')[cc - 1], r['v'])
            res.append(r)
        for q, target in ((3, 2), (2, 0), (1, 0)):
            r = res[q] if q < len(res) else None
            if r and r['send']:
                t = res[target]
                if t is None or 'v' not in t or 'v' not in r:
                    raise Unsupported('accumulate')
                t['v'] = add(t['v'], r['ab'])
        d = []
        for r in res:
            if r is None:
                d.append({})
            elif 'v' in r:
                v = self._temp(unary('sat', r['v']) if r['sat'] else r['v'])
                r['v'] = v
                d.append({'f': v, 'l': v, 'h': v})
            else:
                r['l'], r['h'] = self._temp(r['l']), self._temp(r['h'])
                d.append({'l': r['l'], 'h': r['h']})
        for r in res:
            if r is None or r['dst'] == 31:
                continue
            if 64 <= r['dst'] <= 71:
                # Stored value is !!result, in the high half when "write
                # high" is set, else the low half (grate fragment-shader-isa.md).
                if 'v' not in r:
                    raise Unsupported('split write to a condition register')
                self.cr[r['dst'] - 64]['h' if r['wh'] else 'l'] = self._temp(condition('ne', r['v']))
                continue
            if r['dst'] >= 16:
                raise Unsupported(f"destination {r['dst']}")
            if 'v' not in r:
                self._set(r['dst'], 'l', r['l'])
                self._set(r['dst'], 'h', r['h'])
            elif r['wh'] and r['wl']:
                self._set(r['dst'], 'f', r['v'])
            elif r['wl'] or r['wh']:
                self._set(r['dst'], 'l' if r['wl'] else 'h', r['v'])
        self.d = d + [{}] * (4 - len(d))

    def run(self, inputs, textures, fb):
        """Evaluate the outputs: inputs {glsl: value}, textures {sampler: rgba}."""
        env = dict(inputs, **{f'fb{c}': fb[c] for c in range(4)})
        for name, kind, node in self.temps:
            if kind == 'vec4':
                for c, v in zip('xyzw', textures[node[1]]):
                    env[f'{name}.{c}'] = v
            else:
                env[name] = evaluate(node, env)
        return [evaluate(n, env) for n in self.out]

    def inputs(self):
        found = set()

        def walk(n):
            if n[0] == 'v':
                found.add(n[1])
            for x in n[1:]:
                if isinstance(x, tuple):
                    walk(x)
        for _, _, node in self.temps:
            walk(node)
        for n in self.out:
            walk(n)
        return sorted(found)

    def is_source_over(self, trials=64):
        """True if out == src + fb*(1-src.a) for random inputs and pixels."""
        if not self.fb:
            return False
        samplers = {node[1] for _, kind, node in self.temps if kind == 'vec4'}
        for seed in range(trials):
            rng = random.Random(seed)
            inputs = {n: rng.uniform(-0.2, 1.2) for n in self.inputs()}
            tex = {s: [rng.random() for _ in range(4)] for s in sorted(samplers)}
            fb = [rng.random() for _ in range(4)]
            src = self.run(inputs, tex, [0.0] * 4)
            got = self.run(inputs, tex, fb)
            if any(abs(got[c] - (src[c] + fb[c] * (1 - src[3]))) > 1e-6 for c in range(4)):
                return False
        return True

    def glsl_body(self):
        body = []
        for name, kind, node in self.temps:
            if kind == 'vec4':
                body.append(f'highp vec4 {name}=texture2D({node[1]},vec2({render(node[2])},{render(node[3])}));')
            else:
                body.append(f'highp float {name}={render(node)};')
        body.append('gl_FragColor=vec4({});'.format(','.join(render(n) for n in self.out)))
        return body


def row_count(data):
    """Register rows the program uses: the word after the AR20-BIN tag (the
    next word is the instruction count)."""
    tag = data.find(b'AR20-BIN')
    if tag < 0:
        raise Unsupported('no AR20-BIN block')
    return struct.unpack_from('<I', data, tag + 8)[0]


def translate(data, varyings):
    """GLSL main() body lines for a source-over fragment program, else None.
    varyings: [(name, glsl type)] as ar20_glsl.parse returns them."""
    try:
        units, _ = host1x(data)
        tram, umap, consts = reflection(data)
        prog = Program(units, row_count(data), tram, dict(varyings), umap, consts)
    except (Unsupported, IndexError, KeyError, ValueError, struct.error):
        return None
    return prog.glsl_body() if prog.is_source_over() else None
