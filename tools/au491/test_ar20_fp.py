#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (c) 2026 seidnerj
"""Checks for ar20_fp.py on synthetic AR20 binaries.
Run: python3 -m pytest tools/au491"""
import struct
import sys
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
import ar20_fp  # noqa: E402

FLOAT, VEC2, VEC4, SAMPLER = 0x1406, 0x8b50, 0x8b52, 0x8b5e
R6, R7, C0, ONE_REG = 6, 7, 32, 31


def opnd(reg, sub=0, x10=0, m1=0, neg=0):
    return reg << 6 | sub << 5 | m1 << 4 | x10 << 3 | neg << 1


def alu(dst, wh, wl, a, b, c, d=0, send=0, split=0, sat=0, op=0, cc=0, scale=0):
    i = (op << 62 | send << 61 | split << 59 | scale << 57 | sat << 56 | cc << 54 | dst << 47 | wh << 46 | wl << 45 |
         a << 32 | b << 19 | c << 6 | d)
    return [i >> 32, i & 0xffffffff]


NOP = list(ar20_fp.ALU_NOP)
RD_RB_LOW = 0b000101  # rD enabled, copy of rB, fx10 low half
RD_RB_FP20 = 0b000100  # rD enabled, copy of rB, fp20


def premultiply(slot0=None, regs=(R6, R7)):
    """Packet A: (r6,r7) = texture * BlendIntensity, saturated, as fx10 pairs."""
    a, b = regs
    return ((slot0 or alu(a, 0, 1, opnd(a, 0, 1), opnd(C0, 0, 1), opnd(a, 1, 1), RD_RB_LOW, split=1, sat=1)) +
            alu(b, 0, 1, opnd(b, 0, 1), opnd(C0, 0, 1), opnd(b, 1, 1), RD_RB_LOW, split=1, sat=1) + NOP + NOP)


def blend(red_factor=None):
    """Packet B: r2,r3 = src + fb * (1 - src.a); d0, d1 are packet A's results."""
    inv_a = opnd(25, 1, 1, m1=1, neg=1)  # -(d1.h - 1)
    return (alu(2, 0, 1, red_factor if red_factor is not None else inv_a, opnd(2, 0, 1), opnd(24, 0, 1)) +
            alu(2, 1, 0, inv_a, opnd(2, 1, 1), opnd(24, 1, 1)) +
            alu(3, 0, 1, inv_a, opnd(3, 0, 1), opnd(25, 0, 1)) +
            alu(3, 1, 0, inv_a, opnd(3, 1, 1), opnd(25, 1, 1)))


def binary(packet_a, packet_b, float_entry=0x1009, extra_entry=None, varying_codes=(0xfe,), first_packets=1,
           fetch_at=1, float_name=b'BlendIntensity', float_type=FLOAT, alu_at=0, rows=None,
           table=(0,), regs=1, table_header=(0, 0)):
    """A fragment binary sampling Texture at vTexCoord, scaled by BlendIntensity.
    varying_codes: one TRAM placement code per varying record for vTexCoord
    (row 0); 0xfe puts .x in slot 2 and .y in slot 3. alu_at: the instruction
    holding packet A (packet B is in the next one). rows: the register-row
    count in the AR20-BIN header (default: one row per instruction, up to 4)."""
    names = ([b'vTexCoord'] * len(varying_codes) + [float_name, b'Texture'] +
             ([b'Unused'] if extra_entry is not None else []))
    off = [sum(len(n) + 1 for n in names[:k]) for k in range(len(names))]
    blob = struct.pack('<II', 0, 0x2f) + b'_BU ' + bytes(4) + b'\0'.join(names) + b'\0\0'
    blob += bytes(-len(blob) % 4)
    nv = len(varying_codes)
    words = []
    for k, code in enumerate(varying_codes):
        words += [off[k], 9, 9, VEC2, 1, code, 0]                 # varying record: TRAM row 0
    words += [off[nv], float_type, 1, 0, 0, 4, 0xffffffff, 0]     # uniforms
    words += [off[nv + 1], SAMPLER, 1, 2, 4, 4, 0xffffffff, 0]
    if extra_entry is not None:
        words += [off[nv + 2], FLOAT, 1, 0, 0, 4, 0xffffffff, 0]
    # Each uniform's register entries end with a zero word: c0, sampler 0.
    words += list(float_entry if isinstance(float_entry, tuple) else (float_entry,)) + [0, 3, 0]
    if extra_entry is not None:
        words += [extra_entry, 0]
    # Register table as the compiler lays it out: regs registers,
    # ten 0xffffffff, two header words, then the stored words from c0 (a
    # trailing register that holds only uniforms is not stored).
    words += [0x2015, 0, 0, 0x1c, 4 * regs, 4 * regs, 0, 3, 0, 0, 0, 0, 0] + [0xffffffff] * 10
    words += list(table_header) + list(table)
    stream = []
    # fetch_at: the instruction whose MFU/TEX fetch the texel (into its row).
    n = max(fetch_at, alu_at + 1) + 1

    def at(k, v):
        return [0] * k + [v] + [0] * (n - k - 1)
    sched = [0] * alu_at + [first_packets, first_packets << 2 | 1] + [0] * (n - alu_at - 2)
    for reg, vals in ((0x541, at(0, 0x0081000a)), (0x601, at(fetch_at, 1)),
                      (0x604, [1 << 22, 2 << 14 | 2 << 21]), (0x701, at(fetch_at, 0x430)),
                      (0x801, sched), (0x804, packet_a + packet_b), (0x901, at(0, 0x28005))):
        stream += [2 << 28 | reg << 16 | len(vals)] + vals
    return (blob + struct.pack(f'<{len(words)}I', *words) + b'AR20-BIN' +
            struct.pack('<II', rows or min(n, 4), n) + struct.pack(f'<{len(stream)}I', *stream))


VARYINGS = [('vTexCoord', 'vec2')]


def program(data):
    units, _ = ar20_fp.host1x(data)
    tram, umap, consts = ar20_fp.reflection(data)
    return ar20_fp.Program(units, ar20_fp.row_count(data), tram, dict(VARYINGS), umap, consts)


def test_reflection_maps_varyings_uniforms_and_samplers():
    tram, umap, consts = ar20_fp.reflection(binary(premultiply(), blend()))
    assert tram == {'vTexCoord': [(0xfe, 0)]}, tram
    assert umap == {('c', 0): 'BlendIntensity', ('s', 0): 'Texture'}, umap
    assert list(consts) == [0], consts


def test_constant_table_skips_header_and_omitted_uniform_register():
    # c0 is a constant, c1 holds only BlendIntensity (kind 9 at c1); the
    # binary stores c0 alone after two header words (2, 4 here),
    # so reading the table from its end would read a header word as c0.
    data = binary(premultiply(), blend(), float_entry=0x21009, regs=2, table=(0x80,), table_header=(2, 4))
    tram, umap, consts = ar20_fp.reflection(data)
    assert umap[('c', 1)] == 'BlendIntensity' and list(consts) == [0x80], (umap, consts)
    out = program(data).run({'BlendIntensity': 1.0, 'vTexCoord.x': 0, 'vTexCoord.y': 0},
                            {'Texture': [0.2, 0.4, 0.6, 0.5]}, [0.0] * 4)
    assert [round(x, 6) for x in out] == [0.1, 0.2, 0.3, 0.25], out


def test_premultiplied_texture_translates():
    data = binary(premultiply(), blend())
    body = ar20_fp.translate(data, VARYINGS)
    assert body and 'texture2D(Texture,vec2(vTexCoord.x,vTexCoord.y))' in body[0], body
    assert body[-1].startswith('gl_FragColor=vec4('), body
    tex = {'Texture': [0.2, 0.4, 0.6, 0.5]}
    out = program(data).run({'BlendIntensity': 0.5, 'vTexCoord.x': 0, 'vTexCoord.y': 0}, tex, [0.0] * 4)
    assert [round(x, 6) for x in out] == [0.1, 0.2, 0.3, 0.25], out


def test_varying_split_over_several_records():
    # The compiler can emit one varying as several records with the same name,
    # each placing some components (here .x in slot 2, .y in slot 3); all of
    # them describe the same TRAM row, so no component may be lost.
    data = binary(premultiply(), blend(), varying_codes=(0x0e, 0xf0))
    assert ar20_fp.reflection(data)[0] == {'vTexCoord': [(0x0e, 0), (0xf0, 0)]}
    body = ar20_fp.translate(data, VARYINGS)
    assert body and 'texture2D(Texture,vec2(vTexCoord.x,vTexCoord.y))' in body[0], body
    out = program(data).run({'BlendIntensity': 0.5, 'vTexCoord.x': 0, 'vTexCoord.y': 0},
                            {'Texture': [0.2, 0.4, 0.6, 0.5]}, [0.0] * 4)
    assert [round(x, 6) for x in out] == [0.1, 0.2, 0.3, 0.25], out


def test_alu_reads_a_row_fetched_two_instructions_later():
    # Instruction 2 fetches the texel into row 2 (r8..r11) and instruction 0's
    # ALU packet reads it: with every fetch in its own row the program only
    # decodes if all fetches land before the ALU packets run.
    data = binary(premultiply(regs=(10, 11)), blend(), fetch_at=2)
    body = ar20_fp.translate(data, VARYINGS)
    assert body and 'texture2D(Texture,vec2(vTexCoord.x,vTexCoord.y))' in body[0], body
    out = program(data).run({'BlendIntensity': 0.5, 'vTexCoord.x': 0, 'vTexCoord.y': 0},
                            {'Texture': [0.2, 0.4, 0.6, 0.5]}, [0.0] * 4)
    assert [round(x, 6) for x in out] == [0.1, 0.2, 0.3, 0.25], out


def test_row_count_comes_from_the_binary_header():
    # Six instructions over three register rows (the header word after
    # AR20-BIN): instruction 4 fetches into row 1 (r4..r7) and its own ALU
    # packet reads r6,r7. Assuming four rows would put the fetch in row 0 and
    # overwrite the framebuffer read in r2,r3. Instructions run in batches of
    # `rows`: every fetch of the batch, then its ALU packets.
    data = binary(premultiply(), blend(), fetch_at=4, alu_at=4, rows=3)
    assert ar20_fp.row_count(data) == 3
    body = ar20_fp.translate(data, VARYINGS)
    assert body and 'texture2D(Texture,vec2(vTexCoord.x,vTexCoord.y))' in body[0], body
    out = program(data).run({'BlendIntensity': 0.5, 'vTexCoord.x': 0, 'vTexCoord.y': 0},
                            {'Texture': [0.2, 0.4, 0.6, 0.5]}, [0.0] * 4)
    assert [round(x, 6) for x in out] == [0.1, 0.2, 0.3, 0.25], out


def test_row_count_out_of_range_is_rejected():
    data = binary(premultiply(), blend(), rows=5)
    assert ar20_fp.translate(data, VARYINGS) is None


def test_split_multiply_saturates_each_half():
    out = program(binary(premultiply(), blend())).run(
        {'BlendIntensity': 4.0, 'vTexCoord.x': 0, 'vTexCoord.y': 0}, {'Texture': [0.5, 0.1, 0.0, 0.3]}, [0.0] * 4)
    assert [round(x, 6) for x in out] == [1.0, 0.4, 0.0, 1.0], out


def test_send_adds_into_alu0():
    # ALU0 writes nothing but 0; ALU1 sends r6.l * c0 into it, so d0 = tex.r * u.
    slot0 = alu(R6, 1, 1, opnd(ONE_REG), opnd(ONE_REG), opnd(ONE_REG))
    send = alu(ONE_REG, 1, 1, opnd(R6, 0, 1), opnd(C0, 0, 1), opnd(ONE_REG), send=1)
    packet_a = slot0 + send + alu(R7, 0, 1, opnd(R7, 0, 1), opnd(C0, 0, 1), opnd(R7, 1, 1), RD_RB_LOW, split=1) + NOP
    inv_a = opnd(26, 1, 1, m1=1, neg=1)  # d2 holds (blue, alpha) now
    packet_b = (alu(2, 0, 1, inv_a, opnd(2, 0, 1), opnd(24, 0, 1)) + alu(2, 1, 0, inv_a, opnd(2, 1, 1), opnd(24, 1, 1)) +
                alu(3, 0, 1, inv_a, opnd(3, 0, 1), opnd(26, 0, 1)) + alu(3, 1, 0, inv_a, opnd(3, 1, 1), opnd(26, 1, 1)))
    prog = program(binary(packet_a, packet_b))
    out = prog.run({'BlendIntensity': 0.5, 'vTexCoord.x': 0, 'vTexCoord.y': 0}, {'Texture': [0.8, 0.4, 0.6, 1.0]}, [0.0] * 4)
    assert [round(x, 6) for x in out] == [0.4, 0.4, 0.3, 0.5], out
    assert prog.is_source_over()


def scaled_program(scale, split=0):
    """d0 = r6.l * c0 (tex.r * BlendIntensity) with the result scale field set;
    d2 = (tex.b, tex.a) * c0 as in test_send_adds_into_alu0."""
    if split:
        slot0 = alu(R6, 0, 1, opnd(R6, 0, 1), opnd(C0, 0, 1), opnd(R6, 1, 1), RD_RB_LOW, split=1, scale=scale)
    else:
        slot0 = alu(R6, 1, 1, opnd(R6, 0, 1), opnd(C0, 0, 1), opnd(ONE_REG), scale=scale)
    packet_a = slot0 + NOP + alu(R7, 0, 1, opnd(R7, 0, 1), opnd(C0, 0, 1), opnd(R7, 1, 1), RD_RB_LOW, split=1) + NOP
    inv_a = opnd(26, 1, 1, m1=1, neg=1)
    packet_b = (alu(2, 0, 1, inv_a, opnd(2, 0, 1), opnd(24, 0, 1)) + alu(2, 1, 0, inv_a, opnd(2, 1, 1), opnd(24, 1, 1)) +
                alu(3, 0, 1, inv_a, opnd(3, 0, 1), opnd(26, 0, 1)) + alu(3, 1, 0, inv_a, opnd(3, 1, 1), opnd(26, 1, 1)))
    return binary(packet_a, packet_b)


def test_result_scale_multiplies_before_saturate():
    # ALU bits 57..58 scale the result by 2, 4 or 1/2 (grate
    # fragment-shader-isa.md).
    inputs = {'BlendIntensity': 0.5, 'vTexCoord.x': 0, 'vTexCoord.y': 0}
    tex = {'Texture': [0.3, 0.4, 0.6, 1.0]}
    for scale, factor in ((0, 1.0), (1, 2.0), (2, 4.0), (3, 0.5)):
        out = program(scaled_program(scale)).run(inputs, tex, [0.0] * 4)
        red = 0.3 * 0.5 * factor
        assert [round(x, 6) for x in out] == [round(red, 6), round(red, 6), 0.3, 0.5], (scale, out)


def test_result_scale_on_a_split_multiply_is_rejected():
    assert ar20_fp.translate(scaled_program(1, split=1), VARYINGS) is None


def test_send_passes_only_the_product():
    # The sender's own C*D term stays with the sender: with C*D = 1 here the
    # result must equal test_send_adds_into_alu0.
    slot0 = alu(R6, 1, 1, opnd(ONE_REG), opnd(ONE_REG), opnd(ONE_REG))
    send = alu(ONE_REG, 1, 1, opnd(R6, 0, 1), opnd(C0, 0, 1), opnd(ONE_REG, 1, 1), send=1)
    packet_a = slot0 + send + alu(R7, 0, 1, opnd(R7, 0, 1), opnd(C0, 0, 1), opnd(R7, 1, 1), RD_RB_LOW, split=1) + NOP
    inv_a = opnd(26, 1, 1, m1=1, neg=1)
    packet_b = (alu(2, 0, 1, inv_a, opnd(2, 0, 1), opnd(24, 0, 1)) + alu(2, 1, 0, inv_a, opnd(2, 1, 1), opnd(24, 1, 1)) +
                alu(3, 0, 1, inv_a, opnd(3, 0, 1), opnd(26, 0, 1)) + alu(3, 1, 0, inv_a, opnd(3, 1, 1), opnd(26, 1, 1)))
    prog = program(binary(packet_a, packet_b))
    out = prog.run({'BlendIntensity': 0.5, 'vTexCoord.x': 0, 'vTexCoord.y': 0}, {'Texture': [0.8, 0.4, 0.6, 1.0]}, [0.0] * 4)
    assert [round(x, 6) for x in out] == [0.4, 0.4, 0.3, 0.5], out


def test_embedded_constants_are_not_word_swapped():
    # grate fragment-shader-isa.md: ALU3 words holding embedded constants
    # "shouldn't be swapped" like instruction words, so the first stored
    # word is bits 0..31. const0 (bits 4..23) here is fx10 0.5 (0x80).
    k = opnd(28, 0, 1)
    packet_a = (alu(R6, 0, 1, opnd(R6, 0, 1), k, opnd(R6, 1, 1), RD_RB_LOW, split=1, sat=1) +
                alu(R7, 0, 1, opnd(R7, 0, 1), k, opnd(R7, 1, 1), RD_RB_LOW, split=1, sat=1) +
                NOP + [0x80 << 4, 0])
    out = program(binary(packet_a, blend())).run(
        {'BlendIntensity': 4.0, 'vTexCoord.x': 0, 'vTexCoord.y': 0}, {'Texture': [0.5, 0.1, 0.0, 0.3]}, [0.0] * 4)
    assert [round(x, 6) for x in out] == [0.25, 0.05, 0.0, 0.15], out


CR0 = 64
MAD, CMP = 0, 3
CC_GT = 2


def test_compare_select_with_condition_register():
    # grate fragment-shader-isa.md (ALU word): opcode 3 is CMP, (rA < 0) ? rB : rC*rD;
    # a condition code turns the result into 0/1; registers 64..71 are condition
    # registers, written low unless "write high" is set.
    first = (alu(CR0, 0, 0, opnd(R6, 0, 1), opnd(ONE_REG, 1, 1), opnd(C0, 0, 1, neg=1), cc=CC_GT) +   # tex.r - u > 0
             alu(R7, 0, 1, opnd(R7, 0, 1), opnd(C0, 0, 1), opnd(R7, 1, 1), RD_RB_LOW, split=1, sat=1) +
             alu(R6, 0, 1, opnd(R6, 0, 1), opnd(C0, 0, 1), opnd(R6, 1, 1), RD_RB_LOW, split=1, sat=1) + NOP)
    # d1 = (b, a) * u, d2 = (r, g) * u; r6.l = CR0.l ? d2.l : 0, the rest copied.
    select = (alu(R6, 0, 1, opnd(CR0, 0, 1, m1=1), opnd(ONE_REG, 0, 1), opnd(26, 0, 1), op=CMP) +
              alu(R6, 1, 0, opnd(26, 1, 1), opnd(ONE_REG, 1, 1), opnd(ONE_REG, 0, 1)) +
              alu(R7, 0, 1, opnd(25, 0, 1), opnd(ONE_REG, 1, 1), opnd(ONE_REG, 0, 1)) +
              alu(R7, 1, 0, opnd(25, 1, 1), opnd(ONE_REG, 1, 1), opnd(ONE_REG, 0, 1)))
    inv_a = opnd(27, 0, 1, m1=1, neg=1)  # 1 - d3 (alpha)
    out = (alu(2, 0, 1, inv_a, opnd(2, 0, 1), opnd(24, 0, 1)) + alu(2, 1, 0, inv_a, opnd(2, 1, 1), opnd(25, 0, 1)) +
           alu(3, 0, 1, inv_a, opnd(3, 0, 1), opnd(26, 0, 1)) + alu(3, 1, 0, inv_a, opnd(3, 1, 1), opnd(27, 0, 1)))
    data = binary(first + select, out, first_packets=2)
    prog = program(data)
    assert prog.is_source_over()
    xy = {'vTexCoord.x': 0, 'vTexCoord.y': 0}
    hi = prog.run(dict(xy, BlendIntensity=0.5), {'Texture': [0.8, 0.4, 0.6, 0.5]}, [0.0] * 4)
    lo = prog.run(dict(xy, BlendIntensity=0.5), {'Texture': [0.4, 0.4, 0.6, 0.5]}, [0.0] * 4)
    assert [round(x, 6) for x in hi] == [0.4, 0.2, 0.3, 0.25], hi
    assert [round(x, 6) for x in lo] == [0.0, 0.2, 0.3, 0.25], lo
    body = ar20_fp.translate(data, VARYINGS)
    assert body and any('?' in line for line in body), body


def test_non_source_over_program_is_rejected():
    # Additive red: out.r = fb.r + src.r is not src + fb*(1-src.a).
    assert ar20_fp.translate(binary(premultiply(), blend(red_factor=opnd(ONE_REG, 1))), VARYINGS) is None


def test_truncated_binary_is_rejected():
    data = binary(premultiply(), blend())
    assert ar20_fp.translate(data[:data.find(b'AR20-BIN') + 40], VARYINGS) is None
    assert ar20_fp.translate(data.replace(b'AR20-BIN', b'XXXX-BIN'), VARYINGS) is None
    assert ar20_fp.translate(data.replace(b'_BU ', b'_XX '), VARYINGS) is None


def test_undecoded_uniform_entry_is_rejected():
    # A uniform whose map entry kind is not decoded must not be read as a constant.
    assert ar20_fp.translate(binary(premultiply(), blend(), float_entry=0x1000e), VARYINGS) is None


def test_fx10_uniform_halves():
    # Kind 8 is one fx10 component in register half (x >> 16): 0x10008 is c0.h.
    # Kind 9 on a vector is a run of halves from (x >> 16), component
    # (x >> 8 & 15) up, (x >> 12 & 15) + 1 of them: 0x21109 is .y in c1.l and
    # .z in c1.h. One uniform can have several entries, ended by a zero word.
    # The program is Color premultiplied by texture alpha.
    cx, cy, cz, half = opnd(C0, 1, 1), opnd(C0 + 1, 0, 1), opnd(C0 + 1, 1, 1), opnd(R7, 1, 1)
    zero = opnd(ONE_REG)
    tint = (alu(R6, 0, 1, cx, half, zero) + alu(R6, 1, 0, cy, half, zero) +
            alu(R7, 0, 1, cz, half, zero) + alu(R7, 1, 0, half, opnd(ONE_REG, 1, 1), zero))
    inv_a = opnd(27, 0, 1, m1=1, neg=1)
    out = (alu(2, 0, 1, inv_a, opnd(2, 0, 1), opnd(24, 0, 1)) + alu(2, 1, 0, inv_a, opnd(2, 1, 1), opnd(25, 0, 1)) +
           alu(3, 0, 1, inv_a, opnd(3, 0, 1), opnd(26, 0, 1)) + alu(3, 1, 0, inv_a, opnd(3, 1, 1), opnd(27, 0, 1)))
    data = binary(tint, out, float_entry=(0x10008, 0x21109), float_name=b'Color', float_type=VEC4)
    tram, umap, consts = ar20_fp.reflection(data)
    assert umap == {('x', 0, 'h'): 'Color.x', ('x', 1, 'l'): 'Color.y', ('x', 1, 'h'): 'Color.z',
                    ('s', 0): 'Texture'}, umap
    prog = program(data)
    assert prog.is_source_over()
    got = prog.run({'Color.x': 0.2, 'Color.y': 0.4, 'Color.z': 0.6, 'vTexCoord.x': 0, 'vTexCoord.y': 0},
                   {'Texture': [0.9, 0.9, 0.9, 0.5]}, [0.0] * 4)
    assert [round(x, 6) for x in got] == [0.1, 0.2, 0.3, 0.5], got
    assert ar20_fp.translate(data, VARYINGS) is not None
    # An fp20 read of a register holding fx10 uniform halves is rejected.
    bad = binary(alu(R6, 1, 1, opnd(C0), half, zero) + NOP + NOP + NOP, out, float_entry=(0x10008, 0x21109),
                 float_name=b'Color', float_type=VEC4)
    assert ar20_fp.translate(bad, VARYINGS) is None
    # A component past the type's size is rejected.
    assert ar20_fp.translate(binary(tint, out, float_entry=(0x10008, 0x23109), float_name=b'Color',
                                    float_type=VEC4), VARYINGS) is None


def test_unallocated_uniform_is_ignored():
    # Entry 0xf001: the uniform has no register, so it cannot be read.
    data = binary(premultiply(), blend(), extra_entry=0xf001)
    assert ar20_fp.reflection(data)[1] == {('c', 0): 'BlendIntensity', ('s', 0): 'Texture'}
    assert ar20_fp.translate(data, VARYINGS) is not None


def test_vector_uniform_components_in_consecutive_registers():
    # Entry 0x2005: kind 5 (one fp20 per register), register 0, highest
    # component 2, so Color.x, .y, .z are c0, c1, c2 (Color.w is not loaded).
    a = alu(R6, 0, 1, opnd(R6, 0, 1), opnd(C0, 0), opnd(R6, 1, 1), RD_RB_FP20, split=1, sat=1)
    b = alu(R7, 0, 1, opnd(R7, 0, 1), opnd(C0 + 1, 0), opnd(R7, 1, 1), RD_RB_FP20, split=1, sat=1)
    data = binary(a + b + NOP + NOP, blend(), float_entry=0x2005, float_name=b'Color', float_type=VEC4)
    tram, umap, consts = ar20_fp.reflection(data)
    assert umap == {('c', 0): 'Color.x', ('c', 1): 'Color.y', ('c', 2): 'Color.z', ('s', 0): 'Texture'}, umap
    body = ar20_fp.translate(data, VARYINGS)
    assert body and 'Color.x' in ''.join(body) and 'Color.y' in ''.join(body), body
    # An fx10 read of an fp20 vector component cannot be expressed: rejected.
    bad = binary(premultiply(), blend(), float_entry=0x2005, float_name=b'Color', float_type=VEC4)
    assert ar20_fp.translate(bad, VARYINGS) is None
    # More components than the type has: rejected.
    assert ar20_fp.translate(binary(a + b + NOP + NOP, blend(), float_entry=0x2005, float_name=b'Color',
                                    float_type=VEC2), VARYINGS) is None


def sfu_word(op, reg, mul0=0, mul1=0):
    return op << 54 | reg << 58 | mul1 << 43 | mul0 << 32


def bare_program(regs):
    p = ar20_fp.Program.__new__(ar20_fp.Program)
    p.temps, p.reg = [], {r: {'f': node} for r, node in regs.items()}
    return p


def test_sfu_frc_and_rcp_write_back_to_their_register():
    # FRC (8) and RCP (1) with both MFU multipliers unused replace their
    # source register.
    x = ('v', 'x')
    p = bare_program({2: x, 0: x})
    p._sfu(sfu_word(8, 2))
    p._sfu(sfu_word(1, 0))
    env = {'x': 2.75}
    assert ar20_fp.evaluate(p.reg[2]['f'], dict(env, **{n: ar20_fp.evaluate(v, env) for n, _, v in p.temps})) == 0.75
    assert ar20_fp.render(p.temps[0][2]) == 'fract(x)'
    assert ar20_fp.render(p.temps[1][2]) == '(1.0/x)'
    assert ar20_fp.unary('frc', ('c', -0.25)) == ('c', 0.75)
    assert ar20_fp.unary('rcp', ('c', 4.0)) == ('c', 0.25)


def test_sfu_perspective_rcp_leaves_registers_alone():
    # RCP r4 feeding the interpolation multipliers, and an RCP of a register
    # nothing has written (the synthetic programs' placeholder), change nothing.
    p = bare_program({4: ('v', 'w')})
    p._sfu(sfu_word(1, 4, mul0=1 << 8 | 11 << 4 | 10, mul1=1 << 8 | 12 << 4 | 10))
    p._sfu(sfu_word(1, 0))
    assert p.reg == {4: {'f': ('v', 'w')}} and p.temps == []


def test_sfu_other_ops_stay_unsupported():
    p = bare_program({2: ('v', 'x')})
    for op in (2, 3, 4, 5, 6, 7, 9, 10, 11):
        try:
            p._sfu(sfu_word(op, 2))
        except ar20_fp.Unsupported:
            continue
        raise AssertionError(op)
