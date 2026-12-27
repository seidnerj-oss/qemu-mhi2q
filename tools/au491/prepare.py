#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (c) 2026 seidnerj
"""Prepare mhi2-au491 boot inputs from an unpacked cockpit update package.

Writes, into the output directory:
  stage1.bin   the first QNX boot image, decompressed (-bios)
  nor.img      64 MiB NOR flash with the second boot image (-drive if=pflash)
  emmc.img     eMMC with the applications (-drive if=sd)
  manifest.json  the eMMC partition table written

Every file comes from the package as it is; nothing is patched. The package
itself is never modified.
"""
import argparse
import json
import os
import struct
import subprocess
import sys
import tempfile
import zlib
from pathlib import Path

MIB = 1024 * 1024
MEMBERS = {
    'stage1': 'gss-stage1/*/default/stage1_ifs.img',
    'stage2': 'gss-stage2/*/default/stage2_ifs.img',
    'nand': 'gss-stage2-nand/*/default/stage2_nand.img',
    'stage3': 'gss-stage3/*/default/stage3.img',
    'app': 'gss-applications/*/default/app.img',
}

STAGE1_STREAM = 0x800

NOR_SIZE = 64 * MIB
# Stage1 reads the second boot image from this byte offset in the NOR.
STAGE2_OFFSET = 30801920
PARTITION_TABLE = 0x800

SECTOR = 512
ALIGN = 2048  # 1 MiB in sectors
DISK = 1024 * MIB
QNX6_MAGIC = 0x68191122
QNX6_SUPERBLOCK = 0x2000
QNX6_BLOCK = 4096
# Stage1 reads the rest of the second boot image from this byte offset.
NAND_OFFSET = 0x200000
PART_QNX6 = 177
PART_EXTENDED = 5
QNX6_TOOL = Path(__file__).resolve().parent.parent / 'mhi2' / 'qnx6_image.py'


def strip_hsp(data, name):
    """The payload of a package member: a header (its length at +4, the
    payload length at +0x14), the payload, a trailer."""
    if data[:3] != b'HSP':
        raise SystemExit(f'{name}: not a package member (no HSP header)')
    header, = struct.unpack_from('<I', data, 4)
    size, = struct.unpack_from('<I', data, 0x14)
    if header + size > len(data):
        raise SystemExit(f'{name}: truncated')
    return data[header:header + size]


def read_member(package, name):
    root = package / 'KI_FPK_AU491'
    found = sorted((root if root.is_dir() else package).glob(MEMBERS[name]))
    if len(found) != 1:
        raise SystemExit(f'expected one {MEMBERS[name]} in {package}, found {len(found)}')
    return strip_hsp(found[0].read_bytes(), found[0].name)


def lzf_block(src, size):
    """One LZF block: literal runs and back references."""
    out = bytearray()
    i = 0
    while i < len(src):
        ctrl = src[i]
        i += 1
        if ctrl < 32:
            out += src[i:i + ctrl + 1]
            i += ctrl + 1
            continue
        length = ctrl >> 5
        if length == 7:
            length += src[i]
            i += 1
        ref = len(out) - ((ctrl & 0x1f) << 8) - src[i] - 1
        i += 1
        if ref < 0:
            raise ValueError('back reference before the block')
        for _ in range(length + 2):
            out.append(out[ref])
            ref += 1
    if len(out) != size:
        raise ValueError(f'block of {len(out)} bytes, header says {size}')
    return out


def unpack_lzf(data):
    """A stream of liblzf's "ZV" blocks (big-endian lengths): type 0 is
    stored, type 1 compressed. Ends at the first other byte."""
    out = bytearray()
    pos = 0
    while data[pos:pos + 2] == b'ZV':
        kind = data[pos + 2]
        length, = struct.unpack_from('>H', data, pos + 3)
        if kind == 0:
            out += data[pos + 5:pos + 5 + length]
            pos += 5 + length
        elif kind == 1:
            size, = struct.unpack_from('>H', data, pos + 5)
            out += lzf_block(data[pos + 7:pos + 7 + length], size)
            pos += 7 + length
        else:
            raise ValueError(f'unknown block type {kind} at {pos:#x}')
    if not out:
        raise ValueError('no LZF blocks')
    return bytes(out)


def make_nor(stage2):
    """The flash: the second boot image at its fixed offset, the rest erased."""
    if stage2[:4] != b'CIFS' or stage2[PARTITION_TABLE:PARTITION_TABLE + 8] != b'IFSPTTBL':
        raise SystemExit('stage2_ifs.img: not a CIFS container with a partition table')
    if STAGE2_OFFSET + len(stage2) > NOR_SIZE:
        raise SystemExit('stage2_ifs.img does not fit the NOR')
    nor = bytearray(b'\xff' * NOR_SIZE)
    nor[STAGE2_OFFSET:STAGE2_OFFSET + len(stage2)] = stage2
    return nor


def inflate_qnx6(data, name):
    data = zlib.decompress(data)
    magic, = struct.unpack_from('<I', data, QNX6_SUPERBLOCK)
    if magic != QNX6_MAGIC:
        raise SystemExit(f'{name}: not a qnx6 file system')
    return data


def empty_qnx6(size):
    with tempfile.TemporaryDirectory() as tmp:
        src = Path(tmp, 'root')
        src.mkdir()
        out = Path(tmp, 'fs.img')
        subprocess.run([sys.executable, str(QNX6_TOOL), str(src), str(out),
                        '512', str(size // QNX6_BLOCK)],
                       check=True, env=dict(os.environ, QNX6_INODE_SLACK='512'),
                       stdout=subprocess.DEVNULL)
        return out.read_bytes()


def part_entry(kind, start, count):
    return (bytes([0, 0xfe, 0xff, 0xff, kind, 0xfe, 0xff, 0xff]) +
            struct.pack('<II', start, count))


def sectors(size):
    return (size + SECTOR - 1) // SECTOR


def aligned(sector):
    return (sector + ALIGN - 1) // ALIGN * ALIGN


def write_emmc(path, nand, stage3, app, spare):
    """Write the eMMC image and return its partitions [(name, content,
    first sector, sectors)].

    The firmware mounts /dev/emmc0t177.3 to .7. QNX names the partitions of
    type 177 t177, t177.1, ... in table order, primary entries first, so the
    disk carries eight of them: three primary, five in an extended
    partition. The sizes of the writable ones (spare) are not in the package.
    """
    if nand[:7] != b'ESO_BIN':
        raise SystemExit('stage2_nand.img does not start with ESO_BIN')
    primary = [('t177', 'blank', bytes(MIB)), ('t177.1', 'stage2_nand', nand),
               ('t177.2', 'blank', bytes(MIB))]
    logical = [('t177.3', 'empty', spare), ('t177.4', 'empty', spare),
               ('t177.5', 'empty', spare), ('t177.6', 'stage3', stage3),
               ('t177.7', 'app', app)]
    total = DISK // SECTOR
    layout = []
    mbr = bytearray(SECTOR)
    mbr[510:] = b'\x55\xaa'
    with path.open('wb') as disk:
        disk.truncate(DISK)

        def place(name, content, data, at):
            if at + sectors(len(data)) > total:
                raise SystemExit(f'{name} does not fit the eMMC image')
            disk.seek(at * SECTOR)
            disk.write(data)
            layout.append((name, content, at, sectors(len(data))))

        cur = ALIGN
        for i, (name, content, data) in enumerate(primary):
            if data is nand and cur * SECTOR != NAND_OFFSET:
                raise SystemExit(f'{name} is not at the offset stage1 reads')
            mbr[446 + 16 * i:462 + 16 * i] = part_entry(PART_QNX6, cur, sectors(len(data)))
            place(name, content, data, cur)
            cur = aligned(cur + sectors(len(data)))
        extended = cur
        mbr[494:510] = part_entry(PART_EXTENDED, extended, total - extended)
        for i, (name, content, data) in enumerate(logical):
            ebr = bytearray(SECTOR)
            ebr[446:462] = part_entry(PART_QNX6, ALIGN, sectors(len(data)))
            following = aligned(cur + ALIGN + sectors(len(data)))
            if i + 1 < len(logical):
                ebr[462:478] = part_entry(PART_EXTENDED, following - extended, total - following)
            ebr[510:] = b'\x55\xaa'
            disk.seek(cur * SECTOR)
            disk.write(ebr)
            place(name, content, data, cur + ALIGN)
            cur = following
        disk.seek(0)
        disk.write(mbr)
    return layout


def main():
    ap = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    ap.add_argument('package', type=Path,
                    help='unpacked update package (the directory with KI_FPK_AU491)')
    ap.add_argument('output', type=Path, help='output directory, created if missing')
    args = ap.parse_args()

    stage1 = unpack_lzf(read_member(args.package, 'stage1')[STAGE1_STREAM:])
    nor = make_nor(read_member(args.package, 'stage2'))
    nand = read_member(args.package, 'nand')
    stage3 = inflate_qnx6(read_member(args.package, 'stage3'), 'stage3.img')
    app = inflate_qnx6(read_member(args.package, 'app'), 'app.img')

    args.output.mkdir(parents=True, exist_ok=True)
    (args.output / 'stage1.bin').write_bytes(stage1)
    (args.output / 'nor.img').write_bytes(nor)
    layout = write_emmc(args.output / 'emmc.img', nand, stage3, app, empty_qnx6(32 * MIB))
    (args.output / 'manifest.json').write_text(json.dumps(
        {'emmc': [dict(zip(('partition', 'content', 'start', 'sectors'), p)) for p in layout]},
        indent=2) + '\n')
    print(f'{args.output}: stage1.bin, nor.img, emmc.img')


if __name__ == '__main__':
    main()
