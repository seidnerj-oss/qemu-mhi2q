#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (c) 2026 seidnerj
"""Decode NVIDIA Tegra (AR20) vertex programs into GLSL.

The input is a glShaderBinary of format 0x890b. A vertex binary (header word
1 ends in 0x1f) holds the reflection table (see ar20_glsl.py), a constant table and, at its end, a host1x stream
IMM 0x205 = 0 (upload index) + NONINCR 0x206 n (n/4 128-bit instructions).
The instruction encoding follows the grate project's reverse-engineered
notes (github.com/grate-driver/grate, MIT: docs/vertex-shader-isa.md and
src/libgrate/vpe_vliw.h); this is an independent reader of them.

Layout this reader assumes beyond grate's notes, inferred from compiled
programs and not checked on hardware:
- attribute records (name, GL type, attribute index, -1); varying records
  (name, len, len, GL type, count, export index); uniform records (name,
  GL type, count, entry offset, ?, ?, -1, 0); after all records, entry
  lists, each up to a zero word, at the record's entry offset (in words):
  bits 0-7 kind (4), 8-11 first component, 12-15 component count - 1, 16+ constant component index
  (register x >> 18, component x >> 16 & 3);
- the word before the stream's IMM 0x205 header: the header ends in 0xff,
  its word at -7 is the constant space in bytes, and the words between the
  0xff and the stream are the constant table (float32 vec4s from c0), or
  empty when every constant is a uniform;
- instruction words are stored most significant first (word 3 holds bit 0,
  the end-of-program flag).
"""
import math
import struct

UPLOAD_ID, UPLOAD_INST = 0x205, 0x206
GL = {0x1406: 'float', 0x8b50: 'vec2', 0x8b51: 'vec3', 0x8b52: 'vec4', 0x8b5c: 'mat4',
      0x8b5b: 'mat3', 0x8b5a: 'mat2'}
SIZE = {'float': 1, 'vec2': 2, 'vec3': 3, 'vec4': 4, 'mat2': 4, 'mat3': 9, 'mat4': 16}
XYZW = 'xyzw'

VOPS = ('nop', 'mov', 'mul', 'add', 'mad', 'dp3', 'dph', 'dp4', 'dst', 'min', 'max', 'slt',
        'sge', 'arl', 'frc', 'flr', 'seq', 'sfl', 'sgt', 'sle', 'sne', 'str', 'ssg', 'arr',
        'ara', 'txl', 'pusha', 'popa')
SOPS = {0: 'nop', 1: 'mov', 2: 'rcp', 3: 'rcc', 4: 'rsq', 5: 'exp', 6: 'log', 7: 'lit',
        9: 'bra', 11: 'cal', 12: 'ret', 13: 'lg2', 14: 'ex2', 15: 'sin', 16: 'cos',
        19: 'pusha', 20: 'popa'}


class Unsupported(Exception):
    pass


def bits(i, lo, n):
    return i >> lo & ((1 << n) - 1)


def fields(i):
    """The grate vpe_vliw.h fields of one 128-bit instruction."""
    def src(lo):
        # type (2), index (6), swizzle (8: x in the top pair), negate (1)
        sw = bits(i, lo + 8, 8)
        return dict(type=bits(i, lo, 2), index=bits(i, lo + 2, 6),
                    swz=[sw >> 6 & 3, sw >> 4 & 3, sw >> 2 & 3, sw & 3], neg=bits(i, lo + 16, 1))
    f = dict(eop=bits(i, 0, 1), crel=bits(i, 1, 1), export=bits(i, 2, 5), srd=bits(i, 7, 6),
             vmask=bits(i, 13, 4), smask=bits(i, 17, 4), C=src(21), B=src(38), A=src(55),
             attr=bits(i, 72, 4), const=bits(i, 76, 10), vop=bits(i, 86, 5), sop=bits(i, 91, 5),
             areg=bits(i, 96, 2), pswz=bits(i, 98, 8), plt=bits(i, 106, 1), peq=bits(i, 107, 1),
             pgt=bits(i, 108, 1), ccheck=bits(i, 109, 1), cset=bits(i, 110, 1), vrd=bits(i, 111, 6),
             b120=bits(i, 120, 1), creg=bits(i, 121, 1), sat=bits(i, 122, 1), arel=bits(i, 123, 1),
             erel=bits(i, 124, 1), cwrite=bits(i, 125, 1), evec=bits(i, 126, 1), b127=bits(i, 127, 1))
    for k, lo in (('A', 117), ('B', 118), ('C', 119)):
        f[k]['abs'] = bits(i, lo, 1)
    # write masks: bit 3 is x (vpe_vliw.h: x at 16/20, w at 13/17)
    return f


def records(data):
    """(attributes, varyings, uniforms, words, end): reflection records as
    attributes {name: (type, index)}, varyings [(name, type, export)],
    uniforms [(name, type, [entry words])]."""
    if struct.unpack_from('<I', data, 4)[0] & 0xff != 0x1f:
        raise Unsupported('not a vertex binary')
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
    w = struct.unpack_from(f'<{(len(data) - base) // 4}I', data, base)
    attributes, varyings, uniforms = {}, [], []
    i, last = 0, None
    while i + 4 <= len(w):
        r = w[i:i + 8]
        name = names.get(r[0])
        if name and r[1] in GL and r[3] == 0xffffffff:
            attributes[name] = (GL[r[1]], r[2])
            i += 4
        elif name and len(r) > 5 and r[1] == r[2] == len(name) and r[3] in GL:
            varyings.append((name, GL[r[3]], r[5]))
            i += 6
        elif name and len(r) > 7 and r[1] in GL and r[6] == 0xffffffff:
            uniforms.append([name, GL[r[1]], r[3]])
            i += 8
            last = i
        else:
            i += 1
            if last is not None:
                break
    for u in uniforms:
        # Word 3 of a uniform record is the word offset of its entries in
        # the list after the records. An entry may belong to no record, so
        # reading the lists in record order can mislabel uniforms.
        pos, ents = last + u[2], []
        while w[pos]:
            ents.append(w[pos])
            pos += 1
        u[2] = ents
    return attributes, varyings, [tuple(u) for u in uniforms]


def stream(data):
    """(instructions, constant table): 128-bit instruction ints and the
    stored constant table as a list of float vec4s."""
    w = struct.unpack_from(f'<{len(data) // 4}I', data, 0)
    hits = [k for k in range(len(w) - 1) if w[k] == 0x40000000 | UPLOAD_ID << 16
            and w[k + 1] >> 16 == 0x2000 | UPLOAD_INST]
    if len(hits) != 1:
        raise Unsupported('instruction upload')
    k = hits[0]
    n = w[k + 1] & 0xffff
    if n % 4 or k + 2 + n != len(w):
        raise Unsupported('instruction stream length')
    words = w[k + 2:]
    instrs = [words[4 * j] << 96 | words[4 * j + 1] << 64 | words[4 * j + 2] << 32 | words[4 * j + 3]
              for j in range(n // 4)]
    if not instrs or not instrs[-1] & 1 or any(x & 1 for x in instrs[:-1]):
        raise Unsupported('end of program flag')
    # The constant table: between the header's closing 0xff and the stream.
    for p in range(k - 1, 6, -1):
        if w[p] == 0xff and (k - p - 1) % 4 == 0 and w[p - 1] == 0 and w[p - 7] % 16 == 0 \
                and w[p - 7] >= (k - p - 1) * 4:
            break
    else:
        raise Unsupported('constant table header')
    raw = w[p + 1:k]
    table = [[struct.unpack('<f', struct.pack('<I', x))[0] for x in raw[4 * j:4 * j + 4]]
             for j in range(len(raw) // 4)]
    # Header words before the 0xff: attribute input mask at -3, export
    # output mask at -2 (grate's VP_ATTRIB_IN_OUT_SELECT halves).
    return instrs, table, w[p - 3], w[p - 2]


def uniform_map(uniforms):
    """{(register, component): glsl} for every uniform component."""
    out = {}
    for name, ty, ents in uniforms:
        size = SIZE.get(ty)
        if list(ents) == [0xf001]:
            # No register: the compiler dropped this uniform.
            continue
        if size is None or len(ents) != 1:
            raise Unsupported(f'uniform {name} {ty} {[hex(e) for e in ents]}')
        x = ents[0]
        kind, first, count = x & 0xff, x >> 8 & 15, (x >> 12 & 15) + 1
        if kind != 4 or first or count != size or (ty.startswith('mat') and ty != 'mat4'):
            raise Unsupported(f'uniform {name} entry {x:#x}')
        comp0 = x >> 16
        for c in range(count):
            slot = comp0 + c
            if ty == 'mat4':
                glsl = f'{name}[{c // 4}][{c % 4}]'
            elif size > 1:
                glsl = f'{name}.{XYZW[c]}'
            else:
                glsl = name
            out[(slot >> 2, slot & 3)] = glsl
    return out


# Operands each opcode reads (grate vertex-shader-isa.md): rA, rB, rC.
VSRC = {'nop': '', 'mov': 'A', 'mul': 'AB', 'add': 'AC', 'mad': 'ABC', 'dp3': 'AB', 'dph': 'AB',
        'dp4': 'AB', 'min': 'AB', 'max': 'AB', 'slt': 'AB', 'sge': 'AB', 'seq': 'AB', 'sgt': 'AB',
        'sle': 'AB', 'sne': 'AB', 'flr': 'A', 'frc': 'A', 'ssg': 'A', 'sfl': '', 'str': ''}
SCALAR = ('nop', 'mov', 'rcp', 'rsq', 'ex2', 'lg2', 'sin', 'cos', 'bra')


def _cmp(fn):
    return lambda A, B, C: [1.0 if fn(a, b) else 0.0 for a, b in zip(A, B)]


def _sign(x):
    return (x > 0) - (x < 0)


def _rcp(x):
    return 1.0 / x if x else math.copysign(math.inf, x)


# (python, glsl) per vector opcode; A, B, C are vec4 operands.
VEC = {
    'mov': (lambda A, B, C: A, '{A}'),
    'mul': (lambda A, B, C: [a * b for a, b in zip(A, B)], '{A}*{B}'),
    'add': (lambda A, B, C: [a + c for a, c in zip(A, C)], '{A}+{C}'),
    'mad': (lambda A, B, C: [a * b + c for a, b, c in zip(A, B, C)], '{A}*{B}+{C}'),
    'dp3': (lambda A, B, C: [sum(a * b for a, b in zip(A[:3], B[:3]))] * 4, 'vec4(dot({A}.xyz,{B}.xyz))'),
    'dph': (lambda A, B, C: [sum(a * b for a, b in zip(A[:3], B[:3])) + B[3]] * 4,
            'vec4(dot({A}.xyz,{B}.xyz)+{B}.w)'),
    'dp4': (lambda A, B, C: [sum(a * b for a, b in zip(A, B))] * 4, 'vec4(dot({A},{B}))'),
    'min': (lambda A, B, C: [min(a, b) for a, b in zip(A, B)], 'min({A},{B})'),
    'max': (lambda A, B, C: [max(a, b) for a, b in zip(A, B)], 'max({A},{B})'),
    'slt': (_cmp(lambda a, b: a < b), 'vec4(lessThan({A},{B}))'),
    'sge': (_cmp(lambda a, b: a >= b), 'vec4(greaterThanEqual({A},{B}))'),
    'seq': (_cmp(lambda a, b: a == b), 'vec4(equal({A},{B}))'),
    'sgt': (_cmp(lambda a, b: a > b), 'vec4(greaterThan({A},{B}))'),
    'sle': (_cmp(lambda a, b: a <= b), 'vec4(lessThanEqual({A},{B}))'),
    'sne': (_cmp(lambda a, b: a != b), 'vec4(notEqual({A},{B}))'),
    'flr': (lambda A, B, C: [float(math.floor(a)) for a in A], 'floor({A})'),
    'frc': (lambda A, B, C: [a - math.floor(a) for a in A], 'fract({A})'),
    'ssg': (lambda A, B, C: [float(_sign(a)) for a in A], 'sign({A})'),
    'sfl': (lambda A, B, C: [0.0] * 4, 'vec4(0.0)'),
    'str': (lambda A, B, C: [1.0] * 4, 'vec4(1.0)'),
}
# (python of rC.x, glsl) per scalar opcode; MOV moves the whole vector.
# RSQ and LG2 take |x| as NV_vertex_program does.
SCA = {
    'mov': (None, '{C}'),
    'rcp': (_rcp, 'vec4(1.0/{C}.x)'),
    'rsq': (lambda x: _rcp(math.sqrt(abs(x))), 'vec4(inversesqrt(abs({C}.x)))'),
    'ex2': (lambda x: 2.0 ** x, 'vec4(exp2({C}.x))'),
    'lg2': (lambda x: math.log2(abs(x)) if x else -math.inf, 'vec4(log2(abs({C}.x)))'),
    'sin': (math.sin, 'vec4(sin({C}.x))'),
    'cos': (math.cos, 'vec4(cos({C}.x))'),
}


def lit(x):
    """A GLSL float literal for x."""
    if math.isnan(x) or math.isinf(x):
        raise Unsupported(f'constant {x}')
    s = repr(float(x))
    return s if '.' in s or 'e' in s else s + '.0'


def mask(m):
    return ''.join(c for b, c in zip((8, 4, 2, 1), XYZW) if m & b)


def swz(s):
    return ''.join(XYZW[c] for c in s)


class Program:
    """One decoded vertex program: attributes, uniforms, constants, the
    instruction fields, and the export each varying reads."""

    def __init__(self, data):
        self.attributes, varyings, self.uniforms = records(data)
        self.instrs, self.table, self.in_mask, self.out_mask = stream(data)
        self.umap = uniform_map(self.uniforms)
        self.f = [fields(i) for i in self.instrs]
        self.attr = {idx: (n, t) for n, (t, idx) in self.attributes.items()}
        # Varying records name an index into the enabled exports (grate
        # docs/shader-linking.md: exports are squeezed before linking).
        exports = [e for e in range(16) if self.out_mask >> e & 1]
        seen, self.varyings = set(), []
        for name, ty, sq in varyings:
            if name in seen:
                continue
            seen.add(name)
            if SIZE.get(ty, 5) > 4:
                raise Unsupported(f'varying {name} {ty}')
            if sq == 0xffffffff:
                # The program does not write this varying (no export slot);
                # it is set to zero (what hardware leaves there is unknown).
                self.varyings.append((name, ty, None))
                continue
            if sq >= len(exports):
                raise Unsupported(f'varying {name} slot {sq}')
            self.varyings.append((name, ty, exports[sq]))
        self.branches = {}
        for k, f in enumerate(self.f):
            self._check(k, f)

    def _check(self, k, f):
        vop = VOPS[f['vop']] if f['vop'] < len(VOPS) else None
        sop = SOPS.get(f['sop'])
        if vop not in VSRC or sop not in SCALAR:
            raise Unsupported(f'{k}: opcode {f["vop"]}/{f["sop"]}')
        for flag in ('crel', 'arel', 'erel', 'b120', 'b127'):
            if f[flag]:
                raise Unsupported(f'{k}: {flag}')
        if f['cset'] != f['cwrite'] or (f['cset'] and f['ccheck']):
            raise Unsupported(f'{k}: condition write')
        if f['export'] != 31 and not 0 <= f['export'] <= 15:
            raise Unsupported(f'{k}: export {f["export"]}')
        used = set(VSRC[vop]) | ({'C'} if sop not in ('nop', 'bra') else set())
        for s in used:
            t = f[s]['type']
            if t == 0 or (t == 2 and f['attr'] not in self.attr):
                raise Unsupported(f'{k}: operand {s} type {t}')
        if sop == 'bra':
            target = bits(self.instrs[k], 29, 8)
            if target <= k or target > len(self.f):
                raise Unsupported(f'{k}: branch to {target}')
            self.branches[k] = target
        if f['vrd'] > 31 and f['vrd'] != 63 or f['srd'] > 31 and f['srd'] != 63:
            raise Unsupported(f'{k}: destination')

    # -- constants and attributes ---------------------------------------------

    def const(self, k, c):
        """('u', glsl) for a uniform component, else ('c', value)."""
        if (k, c) in self.umap:
            return 'u', self.umap[(k, c)]
        # Neither a uniform nor stored: zero.
        return 'c', self.table[k][c] if k < len(self.table) else 0.0

    def attr_size(self, idx):
        return SIZE[self.attr[idx][1]]

    # -- interpreter ----------------------------------------------------------

    def run(self, inputs):
        """Evaluate with inputs {glsl name: float or list}: returns
        ({export: [x, y, z, w]}, {varying: value})."""
        def value(glsl):
            base, _, rest = glsl.partition('.')
            if '[' in base:
                name, i, j = base.replace(']', '').split('[')
                return inputs[name][int(i)][int(j)]
            v = inputs[base]
            return v[XYZW.index(rest)] if rest else v

        def attr(idx):
            name, ty = self.attr[idx]
            v = inputs[name]
            v = [v] if ty == 'float' else list(v)
            return v + [0.0, 0.0, 0.0, 1.0][len(v):]

        def const(k):
            return [value(x) if t == 'u' else x for t, x in (self.const(k, c) for c in range(4))]

        r = [[0.0] * 4 for _ in range(32)]
        o = [[0.0] * 4 for _ in range(16)]
        cc = [[0.0] * 4, [0.0] * 4]
        skip_to = 0
        for k, f in enumerate(self.f):
            if k < skip_to:
                continue

            def src(s):
                op = f[s]
                base = r[op['index']] if op['type'] == 1 else attr(f['attr']) if op['type'] == 2 \
                    else const(f['const'])
                v = [base[c] for c in op['swz']]
                v = [abs(x) for x in v] if op['abs'] else v
                return [-x for x in v] if op['neg'] else v

            vop, sop = VOPS[f['vop']], SOPS[f['sop']]
            ops = {s: src(s) for s in set(VSRC[vop]) | ({'C'} if sop not in ('nop', 'bra') else set())}
            A, B, C = (ops.get(s, [0.0] * 4) for s in 'ABC')
            V = VEC[vop][0](A, B, C) if vop != 'nop' else None
            if sop == 'mov':
                S = C
            elif sop not in ('nop', 'bra'):
                S = [SCA[sop][0](C[0])] * 4
            else:
                S = None
            if f['sat']:
                V = V and [min(max(x, 0.0), 1.0) for x in V]
                S = S and [min(max(x, 0.0), 1.0) for x in S]

            def test(j):
                v = cc[f['creg']][f['pswz'] >> (6 - 2 * j) & 3]
                return f['plt'] and v < 0 or f['peq'] and v == 0 or f['pgt'] and v > 0

            def put(dst, val, m):
                for j in range(4):
                    if m >> (3 - j) & 1 and (not f['ccheck'] or test(j)):
                        dst[j] = val[j]
            if sop == 'bra' and test(0):
                # A vector op issued with the branch still runs.
                skip_to = self.branches[k]
            if S is not None and f['srd'] != 63:
                put(r[f['srd']], S, f['smask'])
            if V is not None and f['vrd'] != 63:
                put(r[f['vrd']], V, f['vmask'])
            if f['export'] != 31:
                if f['evec'] and V is not None:
                    put(o[f['export']], V, f['vmask'])
                elif not f['evec'] and S is not None:
                    put(o[f['export']], S, f['smask'])
            if f['cset']:
                if S is not None:
                    put(cc[f['creg']], S, f['smask'])
                if V is not None:
                    put(cc[f['creg']], V, f['vmask'])
        out = {e: o[e] for e in range(16) if self.out_mask >> e & 1}
        vary = {}
        for name, ty, e in self.varyings:
            n = SIZE[ty]
            v = o[e] if e is not None else [0.0] * 4
            vary[name] = v[0] if n == 1 else v[:n]
        return out, vary

    # -- GLSL -----------------------------------------------------------------

    def glsl_body(self):
        """GLSL main() body lines: names only the program's attributes,
        uniforms and varyings, as ar20_glsl declares them."""
        used_r, used_a, used_c = set(), set(), set()
        for f in self.f:
            vop, sop = VOPS[f['vop']], SOPS[f['sop']]
            for s in set(VSRC[vop]) | ({'C'} if sop not in ('nop', 'bra') else set()):
                t = f[s]['type']
                (used_r.add(f[s]['index']) if t == 1 else used_a.add(f['attr']) if t == 2
                 else used_c.add(f['const']))
            if vop != 'nop' and f['vrd'] != 63:
                used_r.add(f['vrd'])
            if sop not in ('nop', 'bra') and f['srd'] != 63:
                used_r.add(f['srd'])
        body = []
        for idx in sorted(used_a):
            name, ty = self.attr[idx]
            pad = ['0.0', '0.0', '0.0', '1.0'][SIZE[ty]:]
            body.append(f'highp vec4 a{idx}=' + (name if not pad else f'vec4({name},{",".join(pad)})') + ';')
        for k in sorted(used_c):
            parts = [x if t == 'u' else lit(x) for t, x in (self.const(k, c) for c in range(4))]
            col = parts[0][:-3] if parts[0].endswith('[0]') else None
            if col and parts == [f'{col}[{c}]' for c in range(4)]:
                body.append(f'highp vec4 c{k}={col};')
            else:
                body.append(f'highp vec4 c{k}=vec4({",".join(parts)});')
        for k in sorted(used_r):
            body.append(f'highp vec4 r{k}=vec4(0.0);')
        exports = [e for e in range(16) if self.out_mask >> e & 1]
        for e in exports:
            body.append(f'highp vec4 o{e}=vec4(0.0);')
        cond = any(f['cset'] or f['ccheck'] for f in self.f) or self.branches
        if cond:
            body.append('highp vec4 cc0=vec4(0.0);')
        for k in self.branches:
            body.append(f'bool b{k}=false;')
        for k, f in enumerate(self.f):
            over = [b for b, t in self.branches.items() if b < k < t]
            lines = self._instr_glsl(k, f)
            if not lines:
                continue
            guard = f'if(!({"||".join(f"b{b}" for b in over)}))' if over else ''
            body.append(guard + '{' + ''.join(lines) + '}')
        body.append('gl_Position=o0;')
        for name, ty, e in self.varyings:
            n = SIZE[ty]
            if e is None:
                body.append(f'{name}={ty}(0.0);')
            else:
                body.append(f'{name}=o{e}' + ('' if n == 4 else '.' + XYZW[:n]) + ';')
        return body

    def _src_glsl(self, f, s):
        op = f[s]
        base = f'r{op["index"]}' if op['type'] == 1 else f'a{f["attr"]}' if op['type'] == 2 else f'c{f["const"]}'
        t = f'{base}.{swz(op["swz"])}'
        if op['abs']:
            t = f'abs({t})'
        return f'(-{t})' if op['neg'] else t

    def _instr_glsl(self, k, f):
        vop, sop = VOPS[f['vop']], SOPS[f['sop']]

        def pred(j):
            c = XYZW[f['pswz'] >> (6 - 2 * j) & 3]
            v = f'cc{f["creg"]}.{c}'
            tests = [f'{v}{o}0.0' for o, b in (('<', 'plt'), ('==', 'peq'), ('>', 'pgt')) if f[b]]
            return '||'.join(tests) if len(tests) < 3 else 'true'
        bra = sop == 'bra'
        if bra:
            sop = 'nop'
        ops = {s: self._src_glsl(f, s) for s in set(VSRC[vop]) | ({'C'} if sop != 'nop' else set())}
        out = []
        if vop != 'nop':
            v = VEC[vop][1].format(**ops)
            out.append(f'highp vec4 v={"clamp(" + v + ",0.0,1.0)" if f["sat"] else v};')
        if sop != 'nop':
            s = SCA[sop][1].format(**ops)
            out.append(f'highp vec4 s={"clamp(" + s + ",0.0,1.0)" if f["sat"] else s};')

        def put(dst, val, m):
            comps = [XYZW[j] for j in range(4) if m >> (3 - j) & 1]
            if not comps:
                return
            if not f['ccheck']:
                c = ''.join(comps)
                out.append(f'{dst}.{c}={val}.{c};')
            else:
                for j, c in enumerate(XYZW):
                    if c in comps:
                        out.append(f'if({pred(j)}){dst}.{c}={val}.{c};')
        if sop != 'nop' and f['srd'] != 63:
            put(f'r{f["srd"]}', 's', f['smask'])
        if vop != 'nop' and f['vrd'] != 63:
            put(f'r{f["vrd"]}', 'v', f['vmask'])
        if f['export'] != 31:
            if f['evec'] and vop != 'nop':
                put(f'o{f["export"]}', 'v', f['vmask'])
            elif not f['evec'] and sop != 'nop':
                put(f'o{f["export"]}', 's', f['smask'])
        if f['cset']:
            if sop != 'nop':
                put(f'cc{f["creg"]}', 's', f['smask'])
            if vop != 'nop':
                put(f'cc{f["creg"]}', 'v', f['vmask'])
        if bra:
            out.append(f'b{k}={pred(0)};')
        return out


def translate(data):
    """GLSL main() body lines for a vertex binary, or None if any part of it
    is not understood."""
    try:
        return Program(data).glsl_body()
    except (Unsupported, IndexError, KeyError, ValueError, struct.error):
        return None


def disasm(data):
    """Readable listing lines for one vertex binary."""
    p = Program(data)
    lines = ['; attributes: ' + ', '.join(f'a{i}={n}' for i, (n, t) in sorted(p.attr.items())),
             '; varyings: ' + ', '.join(f'o{e}={n}:{t}' for n, t, e in p.varyings),
             '; uniforms: ' + ', '.join(f'{g}=c{r}.{XYZW[c]}' for (r, c), g in sorted(p.umap.items())
                                       if not g.endswith(']') or g.endswith('[0][0]')),
             f'; in mask {p.in_mask:#x} out mask {p.out_mask:#x}']
    for k, v in enumerate(p.table):
        lines.append(f'; c{k} = ({", ".join(f"{x:g}" for x in v)})')
    for n, f in enumerate(p.f):
        lines.append(f'{n:3}: {render_instr(f, p.instrs[n])}')
    return lines


def render_src(f, which):
    s = f[which]
    kind = s['type']
    reg = (f'r{s["index"]}' if kind == 1 else f'a{f["attr"]}' if kind == 2
           else f'c{f["const"]}' if kind == 3 else f'?{s["index"]}')
    sw = swz(s['swz'])
    t = f'{reg}.{sw}' if sw != 'xyzw' else reg
    if s['abs']:
        t = f'|{t}|'
    return ('-' if s['neg'] else '') + t


def render_instr(f, word):
    parts = []
    vop = VOPS[f['vop']] if f['vop'] < len(VOPS) else f'v{f["vop"]}'
    sop = SOPS.get(f['sop'], f's{f["sop"]}')
    pre = '(sat)' if f['sat'] else ''
    if f['ccheck']:
        pre += f'(cc{f["creg"]} ' + ''.join(n for n, b in (('lt', 'plt'), ('eq', 'peq'), ('gt', 'pgt')) if f[b]) + \
            f'.{"".join(XYZW[f["pswz"] >> s & 3] for s in (6, 4, 2, 0))})'
    exp = f['export'] != 31
    if vop != 'nop':
        dst = [] if f['vrd'] == 63 else [f'r{f["vrd"]}']
        if exp and f['evec']:
            dst.append(f'o{f["export"]}')
        parts.append(f'{pre}{vop} {"+".join(dst) or "_"}.{mask(f["vmask"])}, '
                     + ', '.join(render_src(f, s) for s in VSRC.get(vop, 'AB')))
    if sop == 'bra':
        tests = ''.join(n for n, b in (('lt', 'plt'), ('eq', 'peq'), ('gt', 'pgt')) if f[b])
        parts.append(f'bra {bits(word, 29, 8)} if cc{f["creg"]}.{XYZW[f["pswz"] >> 6 & 3]} {tests}')
    elif sop != 'nop':
        dst = [] if f['srd'] == 63 else [f'r{f["srd"]}']
        if exp and not f['evec']:
            dst.append(f'o{f["export"]}')
        parts.append(f'{pre}{sop} {"+".join(dst) or "_"}.{mask(f["smask"])}, {render_src(f, "C")}')
    flags = [k for k in ('cset', 'cwrite', 'arel', 'erel', 'b120', 'b127') if f[k]]
    return ' ; '.join(parts or ['nop']) + (f'   [{",".join(flags)}]' if flags else '')


def main():
    import sys
    if len(sys.argv) < 2:
        sys.exit('usage: ar20_vp.py [--glsl] <vertex binary>...')
    glsl = sys.argv[1] == '--glsl'
    for path in sys.argv[2 if glsl else 1:]:
        data = open(path, 'rb').read()
        print(f'== {path}')
        try:
            print('\n'.join(Program(data).glsl_body() if glsl else disasm(data)))
        except Unsupported as e:
            print(f'; unsupported: {e}')


if __name__ == '__main__':
    main()
