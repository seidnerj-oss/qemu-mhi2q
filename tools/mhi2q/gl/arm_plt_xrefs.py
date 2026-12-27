#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (c) 2026 seidnerj
"""Find call sites of imported functions in a 32-bit ARM ELF (ARM + Thumb-2).

Works on stripped binaries whose symbol tables confuse objdump: maps each
.plt stub to its R_ARM_JUMP_SLOT symbol, then scans .text for BL/BLX whose
target is a stub, and prints the preceding instructions for context.

usage: arm_plt_xrefs.py <elf> <symbol-regex> [--context N]
"""
import argparse
import re
import struct

import capstone
from elftools.elf.elffile import ELFFile
from elftools.elf.relocation import RelocationSection


def sext(v, bits):
    return v - (1 << bits) if v & (1 << (bits - 1)) else v


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('elf')
    ap.add_argument('pattern')
    ap.add_argument('--context', type=int, required=True)
    a = ap.parse_args()
    with open(a.elf, 'rb') as f:
        e = ELFFile(f)
        sec = {s.name: s for s in e.iter_sections()}
        got2sym = {}
        for s in e.iter_sections():
            if isinstance(s, RelocationSection) and s.name in ('.rel.plt', '.rela.plt'):
                st = e.get_section(s['sh_link'])
                for r in s.iter_relocations():
                    got2sym[r['r_offset']] = st.get_symbol(r['r_info_sym']).name
        plt = sec['.plt']
        arm = capstone.Cs(capstone.CS_ARCH_ARM, capstone.CS_MODE_ARM)
        thumb = capstone.Cs(capstone.CS_ARCH_ARM, capstone.CS_MODE_THUMB)
        pb, pa = plt.data(), plt['sh_addr']
        stub2sym = {}
        # Generic ARM PLT stub: add ip,pc,#a ; add ip,ip,#b ; ldr pc,[ip,#c]!
        for off in range(0, len(pb) - 11, 4):
            ins = list(arm.disasm(pb[off:off+12], pa + off))
            if len(ins) == 3 and ins[0].mnemonic == 'add' and ins[2].mnemonic == 'ldr' and 'pc' in ins[2].op_str:
                imm = [int(x, 0) for i in ins for x in re.findall(r'#(-?0x[0-9a-f]+|-?\d+)', i.op_str)]
                if len(imm) < 3:
                    continue
                # ARM modified immediates may carry a rotation (#imm, #rot)
                vals = []
                for i in ins:
                    m = re.findall(r'#(-?0x[0-9a-f]+|-?\d+)', i.op_str)
                    if len(m) == 2 and i.mnemonic == 'add':
                        v, r = int(m[0], 0), int(m[1], 0)
                        vals.append(((v >> r) | (v << (32 - r))) & 0xffffffff)
                    else:
                        vals.append(int(m[0], 0) if m else 0)
                g = (pa + off + 8 + sum(vals)) & 0xffffffff
                if g in got2sym:
                    stub2sym[pa + off] = got2sym[g]
        want = {k: v for k, v in stub2sym.items() if re.search(a.pattern, v)}
        text = sec['.text']
        tb, ta = text.data(), text['sh_addr']
        hits = []
        for off in range(0, len(tb) - 3, 2):
            hw1, hw2 = struct.unpack_from('<HH', tb, off)
            if (hw1 & 0xf800) == 0xf000 and (hw2 & 0xc000) == 0xc000:
                s = (hw1 >> 10) & 1
                j1, j2 = (hw2 >> 13) & 1, (hw2 >> 11) & 1
                i1, i2 = 1 - (j1 ^ s), 1 - (j2 ^ s)
                imm = (s << 24) | (i1 << 23) | (i2 << 22) | ((hw1 & 0x3ff) << 12) | ((hw2 & 0x7ff) << 1)
                pc = ta + off + 4
                blx = not (hw2 & 0x1000)
                tgt = (pc & ~3 if blx else pc) + sext(imm, 25)
                if tgt in want:
                    hits.append(('thumb', ta + off, want[tgt]))
            if off % 4 == 0:
                w = struct.unpack_from('<I', tb, off)[0]
                if (w & 0x0f000000) == 0x0b000000 and (w >> 28) != 0xf:
                    tgt = ta + off + 8 + sext(w & 0xffffff, 24) * 4
                    if tgt in want:
                        hits.append(('arm', ta + off, want[tgt]))
        print(f'{len(stub2sym)} plt stubs mapped; {len(hits)} call sites')
        for mode, addr, name in hits:
            cs = thumb if mode == 'thumb' else arm
            start = addr - a.context * (2 if mode == 'thumb' else 4)
            o = start - ta
            print(f'--- {name} called from {addr:#x} ({mode})')
            for i in cs.disasm(tb[max(o, 0):addr - ta + 4], max(start, ta)):
                print(f'  {i.address:#x}: {i.mnemonic} {i.op_str}')


if __name__ == '__main__':
    main()
