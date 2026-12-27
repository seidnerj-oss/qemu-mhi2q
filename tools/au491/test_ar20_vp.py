#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (c) 2026 seidnerj
"""Checks for ar20_vp.py. Synthetic vertex binaries test the decoder and
the GLSL emitter. When a shader dump is present (SHADER_DUMP_DIR, default
/tmp, where glhost writes mhi2-shader-*-890b.bin), its vertex programs must
all decode, and their GLSL must match the interpreter on Mesa.
Run: python3 -m pytest tools/au491"""
import glob
import os
import shutil
import struct
import subprocess
import sys
from pathlib import Path

import pytest

HERE = Path(__file__).resolve().parent
sys.path.insert(0, str(HERE))
import ar20_glsl  # noqa: E402
import ar20_vp  # noqa: E402

FLOAT, VEC2, VEC3, VEC4, MAT4 = 0x1406, 0x8b50, 0x8b51, 0x8b52, 0x8b5c
TEMP, ATTR, CONST = 1, 2, 3
VOP = {n: i for i, n in enumerate(ar20_vp.VOPS)}
SOP = {n: i for i, n in ar20_vp.SOPS.items()}
X, Y, Z, W = 8, 4, 2, 1


def src(kind, index=0, swz='xyzw', neg=0, abs_=0):
    return dict(type=kind, index=index, swz=['xyzw'.index(c) for c in swz], neg=neg, abs=abs_)


NONE = src(0)


def encode(vop='nop', sop='nop', vrd=63, srd=63, vmask=0, smask=0, A=NONE, B=NONE, C=NONE, attr=0,
           const=0, export=31, evec=0, sat=0, ccheck=0, cset=0, plt=0, peq=0, pgt=0, pswz='xyzw',
           iaddr=None, eop=0):
    """One 128-bit instruction from grate's vpe_vliw.h fields."""
    def put(i, lo, n, v):
        assert 0 <= v < 1 << n
        return i | v << lo

    def operand(i, lo, s):
        sw = s['swz']
        i = put(i, lo, 2, s['type'])
        i = put(i, lo + 2, 6, s['index'])
        i = put(i, lo + 8, 8, sw[0] << 6 | sw[1] << 4 | sw[2] << 2 | sw[3])
        return put(i, lo + 16, 1, s['neg'])
    i = eop
    i = put(i, 2, 5, export)
    i = put(i, 7, 6, srd)
    i = put(i, 13, 4, vmask)
    i = put(i, 17, 4, smask)
    i = operand(i, 21, C)
    i = operand(i, 38, B)
    i = operand(i, 55, A)
    if iaddr is not None:
        i &= ~(0xff << 29)
        i = put(i, 29, 8, iaddr)
    i = put(i, 72, 4, attr)
    i = put(i, 76, 10, const)
    i = put(i, 86, 5, VOP[vop])
    i = put(i, 91, 5, SOP[sop])
    p = ['xyzw'.index(c) for c in pswz]
    i = put(i, 98, 8, p[0] << 6 | p[1] << 4 | p[2] << 2 | p[3])
    i = put(i, 106, 1, plt)
    i = put(i, 107, 1, peq)
    i = put(i, 108, 1, pgt)
    i = put(i, 109, 1, ccheck)
    i = put(i, 110, 1, cset)
    i = put(i, 111, 6, vrd)
    for k, lo in (('A', 117), ('B', 118), ('C', 119)):
        i = put(i, lo, 1, {'A': A, 'B': B, 'C': C}[k]['abs'])
    i = put(i, 122, 1, sat)
    i = put(i, 125, 1, cset)
    i = put(i, 126, 1, evec)
    return i


def binary(attributes, varyings, uniforms, instrs, out_mask, table=(), lead_entries=()):
    """A vertex binary: attributes [(name, type, index)], varyings [(name,
    type, squeezed export)], uniforms [(name, type, entry)], float vec4
    constant table, 128-bit instructions (the last gets end-of-program).
    lead_entries go before the listed uniforms' entries."""
    names = [n for n, *_ in attributes] + [n for n, *_ in varyings] + [n for n, *_ in uniforms]
    off, pos = {}, 0
    for n in names:
        off[n] = pos
        pos += len(n) + 1
    blob = struct.pack('<II', 0, 0x1f) + b'_BU ' + bytes(4) + b'\0'.join(n.encode() for n in names) + b'\0\0'
    blob += bytes(-len(blob) % 4)
    words = []
    for n, t, idx in attributes:
        words += [off[n], t, idx, 0xffffffff]
    for n, t, slot in varyings:
        words += [off[n], len(n), len(n), t, 1, slot]
    entry = 2 * len(lead_entries)
    for n, t, _ in uniforms:
        words += [off[n], t, 1, entry, 0, 4, 0xffffffff, 0]
        entry += 2
    for e in list(lead_entries) + [e for *_, e in uniforms]:
        words += [e, 0]
    space = 16 * max(len(table), 1)
    words += [0, 0x40, space, len(uniforms), 0, 0, 0xf, out_mask, 0, 0xff]
    for v in table:
        words += [struct.unpack('<I', struct.pack('<f', x))[0] for x in v]
    instrs = list(instrs)
    instrs[-1] |= 1
    words += [0x42050000, 0x22060000 | 4 * len(instrs)]
    for i in instrs:
        words += [i >> 96 & 0xffffffff, i >> 64 & 0xffffffff, i >> 32 & 0xffffffff, i & 0xffffffff]
    return blob + struct.pack(f'<{len(words)}I', *words)


MVP = ('kzProjectionCameraWorldMatrix', MAT4, 0xf004)       # c0..c3


def morph_program():
    """Position blended by Morph and transformed, vTexCoord = (TC0, TC1),
    level = MT1 Position.z."""
    attrs = [('kzMorphTarget0Position', VEC3, 0), ('kzMorphTarget1Position', VEC3, 1),
             ('kzMorphTarget0TextureCoordinate0', VEC2, 2), ('kzMorphTarget1TextureCoordinate1', VEC2, 3)]
    vary = [('vTexCoord', VEC4, 1), ('level', FLOAT, 2)]
    unis = [MVP, ('Morph', FLOAT, 0x100004)]                  # c4.x
    code = [encode('mov', vrd=0, vmask=X | Y, A=src(ATTR, swz='xyxx'), attr=0),
            encode('add', vrd=0, vmask=X | Y, A=src(ATTR, swz='xyxx'), attr=1, C=src(TEMP, 0, 'xyxx', neg=1)),
            encode('mad', vrd=0, vmask=X | Y, A=src(TEMP, 0, 'xyxx'), B=src(CONST, swz='xxxx'), const=4,
                   C=src(ATTR, swz='xyxx'), attr=0),
            encode('mov', export=1, evec=1, vmask=Z | W, A=src(ATTR, swz='xxxy'), attr=3),
            encode('mov', export=1, evec=1, vmask=X | Y, A=src(ATTR, swz='xyxx'), attr=2),
            encode('mul', vrd=1, vmask=15, A=src(TEMP, 0, 'yyyy'), B=src(CONST), const=1),
            encode('mad', vrd=0, vmask=15, A=src(TEMP, 0, 'xxxx'), B=src(CONST), const=0, C=src(TEMP, 1)),
            encode('add', export=0, evec=1, vmask=15, A=src(CONST), const=3, C=src(TEMP, 0)),
            encode('mov', export=2, evec=1, vmask=X, A=src(ATTR, swz='zzzz'), attr=1)]
    return binary(attrs, vary, unis, code, 0x7)


IDENTITY = [[1.0 if i == j else 0.0 for j in range(4)] for i in range(4)]


def morph_inputs(morph):
    return {'kzMorphTarget0Position': [0.1, 0.2, 0.3], 'kzMorphTarget1Position': [0.5, 0.7, 0.75],
            'kzMorphTarget0TextureCoordinate0': [0.25, 0.5], 'kzMorphTarget1TextureCoordinate1': [0.75, 1.0],
            'Morph': morph, 'kzProjectionCameraWorldMatrix': IDENTITY}


def test_fields_round_trip():
    i = encode('mad', 'rcp', vrd=5, srd=7, vmask=X | W, smask=Y, A=src(TEMP, 3, 'wzyx', neg=1),
               B=src(CONST, swz='yyyy', abs_=1), C=src(ATTR, swz='xxzz'), const=513, attr=9, export=4, sat=1)
    f = ar20_vp.fields(i)
    assert (f['vop'], f['sop'], f['vrd'], f['srd'], f['vmask'], f['smask']) == (4, 2, 5, 7, 9, 4)
    assert f['A'] == dict(type=1, index=3, swz=[3, 2, 1, 0], neg=1, abs=0)
    assert f['B']['abs'] == 1 and f['B']['swz'] == [1, 1, 1, 1]
    assert (f['const'], f['attr'], f['export'], f['sat']) == (513, 9, 4, 1)


def test_morph_program_outputs():
    p = ar20_vp.Program(morph_program())
    out, vary = p.run(morph_inputs(0.0))
    assert vary['level'] == 0.75
    assert vary['vTexCoord'] == [0.25, 0.5, 0.75, 1.0]
    assert out[0] == [0.1, 0.2, 0.0, 1.0]
    out, _ = p.run(morph_inputs(1.0))
    assert out[0] == pytest.approx([0.5, 0.7, 0.0, 1.0])


def test_glsl_body_names_only_program_symbols():
    body = ar20_vp.Program(morph_program()).glsl_body()
    text = '\n'.join(body)
    assert 'highp vec4 c0=kzProjectionCameraWorldMatrix[0];' in body, text
    assert 'highp vec4 c4=vec4(Morph,0.0,0.0,0.0);' in body, text
    assert 'highp vec4 a0=vec4(kzMorphTarget0Position,1.0);' in body, text
    assert 'highp vec4 a2=vec4(kzMorphTarget0TextureCoordinate0,0.0,1.0);' in body, text
    assert '{highp vec4 v=a1.zzzz;o2.x=v.x;}' in body, text
    assert body[-3:] == ['gl_Position=o0;', 'vTexCoord=o1;', 'level=o2.x;'], text


def test_uniform_entries_follow_record_offset():
    """With an unnamed entry before the matrix, reading the entry lists in
    record order would shift every uniform by one."""
    attrs = [('kzPosition', VEC3, 0)]
    unis = [MVP, ('textureSize', VEC2, 0x101004)]             # c4.xy
    code = [encode('mov', export=1, evec=1, vmask=X | Y, A=src(CONST, swz='xyxx'), const=4),
            encode('mov', export=0, evec=1, vmask=15, A=src(CONST), const=0)]
    data = binary(attrs, [('uv', VEC2, 1)], unis, code, 0x3, lead_entries=[0xf001])
    p = ar20_vp.Program(data)
    assert p.umap[(4, 0)] == 'textureSize.x' and p.umap[(0, 0)] == 'kzProjectionCameraWorldMatrix[0][0]'


def test_varying_slots_index_enabled_exports():
    """Varying records count enabled exports, not export numbers: with
    exports 0-4, 7, 8 enabled, slot 5 is export 7."""
    code = [encode('mov', export=7, evec=1, vmask=X, A=src(CONST, swz='xxxx'), const=0),
            encode('mov', export=8, evec=1, vmask=X, A=src(CONST, swz='yyyy'), const=0)]
    data = binary([], [('ActiveThreshold', FLOAT, 6), ('redAreaThreshold', FLOAT, 5)], [], code, 0x19f,
                  table=[[0.25, 0.75, 0.0, 0.0]])
    p = ar20_vp.Program(data)
    _, vary = p.run({})
    assert vary == {'ActiveThreshold': 0.75, 'redAreaThreshold': 0.25}


def test_unwritten_varying_is_zero():
    code = [encode('mov', export=0, evec=1, vmask=15, A=src(CONST), const=0)]
    data = binary([], [('invisible', FLOAT, 0xffffffff)], [], code, 0x1, table=[[0.0, 0.0, 0.0, 1.0]])
    p = ar20_vp.Program(data)
    assert p.run({})[1] == {'invisible': 0.0}
    assert 'invisible=float(0.0);' in p.glsl_body()


def predicated(flag_value):
    """cc.x = c0.x; r0.x = 5 only where cc.x == 0; then branch over the
    write of 7 when cc.x == 0."""
    code = [encode('mov', export=0, evec=1, vmask=15, A=src(CONST, swz='yyyy'), const=1),
            encode('mov', vrd=63, vmask=X, cset=1, plt=1, peq=1, pgt=1, A=src(CONST, swz='xxxx'), const=0),
            encode('mov', export=1, evec=1, vmask=X, ccheck=1, peq=1, A=src(CONST, swz='yyyy'), const=0),
            encode(sop='bra', peq=1, pswz='xxxx', iaddr=5),
            encode('mov', export=1, evec=1, vmask=Y, A=src(CONST, swz='zzzz'), const=0),
            encode('mov', export=1, evec=1, vmask=Z, A=src(CONST, swz='wwww'), const=0)]
    return binary([], [('v', VEC3, 1)], [], code, 0x3,
                  table=[[flag_value, 5.0, 7.0, 9.0], [0.0, 0.0, 0.0, 1.0]])


def test_predicated_write_and_forward_branch():
    taken = ar20_vp.Program(predicated(0.0)).run({})[1]['v']
    assert taken == [5.0, 0.0, 9.0]
    not_taken = ar20_vp.Program(predicated(2.0)).run({})[1]['v']
    assert not_taken == [0.0, 7.0, 9.0]
    body = ar20_vp.Program(predicated(0.0)).glsl_body()
    assert '{b3=cc0.x==0.0;}' in body, body
    assert 'if(!(b3)){highp vec4 v=c0.zzzz;o1.y=v.y;}' in body, body
    assert any('if(cc0.x==0.0)o1.x=v.x;' in b for b in body), body


def test_unsupported_feature_returns_none():
    code = [encode('mov', export=0, evec=1, vmask=15, A=src(CONST), const=0) | 1 << 1]  # const relative
    assert ar20_vp.translate(binary([], [], [], code, 0x1, table=[[0.0] * 4])) is None


# -- programs from a shader dump ----------------------------------------------

def corpus():
    found = {}
    for path in glob.glob(os.path.join(os.environ.get('SHADER_DUMP_DIR', '/tmp'), 'mhi2-shader-*-890b.bin')):
        data = Path(path).read_bytes()
        found[f'{ar20_glsl.fnv1a64(data):016x}'] = data
    return found


CORPUS = corpus()
needs_corpus = pytest.mark.skipif(not CORPUS, reason='no shader dump (SHADER_DUMP_DIR)')


@needs_corpus
def test_every_dumped_vertex_program_translates():
    vertex = [k for k, d in CORPUS.items() if ar20_glsl.parse(d) and ar20_glsl.parse(d)[0] == 'vertex']
    failed = [k for k in vertex if ar20_vp.translate(CORPUS[k]) is None]
    assert vertex and not failed, failed


def mesa_runner(tmp):
    if not shutil.which('pkg-config') or subprocess.run(['pkg-config', '--exists', 'egl', 'glesv2']).returncode:
        return None
    flags = subprocess.run(['pkg-config', '--cflags', '--libs', 'egl', 'glesv2'], capture_output=True,
                           text=True).stdout.split()
    exe = tmp / 'vp_tfrun'
    if subprocess.run([os.environ.get('CC', 'cc'), '-O1', str(HERE / 'vp_tfrun.c'), '-o', str(exe)] + flags,
                      capture_output=True).returncode:
        return None
    return exe


@needs_corpus
def test_emitted_glsl_matches_interpreter_on_mesa(tmp_path):
    """Compile and run every dumped program's GLSL on Mesa (glhost's GL)
    with transform feedback, and compare with the interpreter."""
    exe = mesa_runner(tmp_path)
    if not exe:
        pytest.skip('Mesa EGL/GLES (pkg-config egl glesv2) not available')
    import random
    bad = []
    for key, data in sorted(CORPUS.items()):
        info = ar20_glsl.parse(data)
        if not info or info[0] != 'vertex':
            continue
        _, attributes, varyings, uniforms = info
        attributes, varyings, uniforms = map(ar20_glsl.unique, (attributes, varyings, uniforms))
        p = ar20_vp.Program(data)
        src_text = '\n'.join([f'attribute {ar20_glsl.precision(t)}{t} {n};' for n, t in attributes] +
                             [f'uniform {ar20_glsl.precision(t)}{t} {n};' for n, t in uniforms] +
                             [f'varying {ar20_glsl.precision(t)}{t} {n};' for n, t in varyings] +
                             ['void main(){'] + p.glsl_body() + ['}']) + '\n'
        rng = random.Random(key)
        inputs, job = {}, [f'SRC {len(src_text.encode())}\n{src_text}']
        for name, (ty, _) in p.attributes.items():
            v = [rng.uniform(-1, 1) for _ in range(ar20_vp.SIZE[ty])]
            inputs[name] = v[0] if ty == 'float' else v
            job.append(f'ATTR {name} ' + ' '.join(map(str, v + [0, 0, 0, 1][len(v):])))
        for name, ty, _ in p.uniforms:
            n = ar20_vp.SIZE[ty]
            v = [rng.uniform(-1, 1) for _ in range(n)]
            inputs[name] = [v[4 * i:4 * i + 4] for i in range(4)] if ty == 'mat4' else v[0] if n == 1 else v
            job.append(f'UNIF {name} {n} ' + ' '.join(map(str, v)))
        outs, vary = p.run(inputs)
        exp = {'gl_Position': outs[0]}
        exp.update({n: v if isinstance(v, list) else [v] for n, v in vary.items()})
        job += [f'OUT {n} {len(v)}' for n, v in exp.items()] + ['RUN\n']
        res = subprocess.run([str(exe)], input='\n'.join(job), capture_output=True, text=True).stdout
        got = {ln.split()[1]: [float(x) for x in ln.split()[2:]] for ln in res.splitlines() if ln.startswith('OUT ')}
        for n, v in exp.items():
            if n not in got or any(abs(a - b) > 1e-3 * max(1.0, abs(a)) for a, b in zip(v, got[n])):
                bad.append((key, n, v, got.get(n), res[:200]))
    assert not bad, bad[:5]
