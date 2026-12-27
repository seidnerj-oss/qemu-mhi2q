#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (c) 2026 seidnerj
"""Tests for prepare.py on a made-up package.
Run: python3 -m pytest tools/au491"""
import json
import struct
import subprocess
import sys
import zlib
from pathlib import Path

import pytest

sys.path.insert(0, str(Path(__file__).resolve().parent))
import prepare  # noqa: E402


def hsp(payload):
    header = bytearray(0xba)
    header[:4] = b'HSP\x0e'
    struct.pack_into('<I', header, 4, len(header))
    struct.pack_into('<I', header, 0x14, len(payload))
    return bytes(header) + payload + b'trailer!'


def qnx6(tag):
    data = bytearray(64 * 1024)
    struct.pack_into('<I', data, prepare.QNX6_SUPERBLOCK, prepare.QNX6_MAGIC)
    data[:len(tag)] = tag
    return bytes(data)


STORED = b'ZV\x00' + struct.pack('>H', 5) + b'hello'
# literal "ab", then a back reference: distance 2, length 6
COMPRESSED = b'ZV\x01' + struct.pack('>HH', 5, 8) + b'\x01ab\x80\x01'


@pytest.fixture
def package(tmp_path):
    members = {
        'stage1': bytes(prepare.STAGE1_STREAM) + STORED + COMPRESSED + b'\0\0',
        'stage2': b'CIFS'.ljust(prepare.PARTITION_TABLE, b'\0') + b'IFSPTTBL' + bytes(100),
        'nand': b'ESO_BIN' + bytes(5000),
        'stage3': zlib.compress(qnx6(b'stage3')),
        'app': zlib.compress(qnx6(b'app')),
    }
    root = tmp_path / 'package'
    for name, payload in members.items():
        path = root / 'KI_FPK_AU491' / prepare.MEMBERS[name].replace('*', '8')
        path.parent.mkdir(parents=True)
        path.write_bytes(hsp(payload))
    return root


def test_lzf_stream():
    assert prepare.unpack_lzf(STORED + COMPRESSED + b'\0') == b'helloabababab'


def test_lzf_long_match():
    block = b'\x00x' + bytes([0xe0, 10, 0])  # length 7 + 10 + 2 from distance 1
    data = b'ZV\x01' + struct.pack('>HH', len(block), 20) + block
    assert prepare.unpack_lzf(data) == b'x' * 20


@pytest.mark.parametrize('data', [
    b'',                                                       # no blocks
    b'ZV\x02\x00\x00',                                         # unknown type
    b'ZV\x01' + struct.pack('>HH', 5, 9) + b'\x01ab\x80\x01',  # wrong size
    b'ZV\x01' + struct.pack('>HH', 2, 3) + b'\x20\x05',        # reference before start
])
def test_bad_lzf_stream_is_rejected(data):
    with pytest.raises(ValueError):
        prepare.unpack_lzf(data)


def test_member_checks():
    assert prepare.strip_hsp(hsp(b'payload'), 'x') == b'payload'
    with pytest.raises(SystemExit, match='no HSP header'):
        prepare.strip_hsp(b'payload' * 50, 'x')
    with pytest.raises(SystemExit, match='truncated'):
        prepare.strip_hsp(hsp(b'payload')[:0xbb], 'x')


def partitions(disk):
    """[(kind, start, count)] in QNX's order: primaries, then the EBR chain."""
    def entry(sector, i):
        at = sector * 512 + 446 + 16 * i
        return (disk[at + 4], *struct.unpack_from('<II', disk, at + 8))
    found = [entry(0, i) for i in range(3)]
    kind, extended, _ = entry(0, 3)
    assert kind == 5
    at = extended
    while True:
        assert disk[at * 512 + 510:at * 512 + 512] == b'\x55\xaa'
        kind, start, count = entry(at, 0)
        found.append((kind, at + start, count))
        kind, following, _ = entry(at, 1)
        if not kind:
            return found
        at = extended + following


def test_package_to_media(package, tmp_path):
    out = tmp_path / 'out'
    subprocess.run([sys.executable, prepare.__file__, str(package), str(out)], check=True)
    assert (out / 'stage1.bin').read_bytes() == b'helloabababab'

    nor = (out / 'nor.img').read_bytes()
    assert len(nor) == 64 * 1024 * 1024
    assert nor[prepare.STAGE2_OFFSET:prepare.STAGE2_OFFSET + 4] == b'CIFS'
    assert set(nor[:prepare.STAGE2_OFFSET]) == {0xff} and nor[-1] == 0xff

    disk = (out / 'emmc.img').read_bytes()
    parts = partitions(disk)
    assert [p[0] for p in parts] == [177] * 8
    manifest = json.loads((out / 'manifest.json').read_text())['emmc']
    assert [(177, p['start'], p['sectors']) for p in manifest] == parts
    assert [p['content'] for p in manifest[3:]] == ['empty', 'empty', 'empty', 'stage3', 'app']
    assert parts[1][1] * 512 == prepare.NAND_OFFSET
    assert disk[prepare.NAND_OFFSET:].startswith(b'ESO_BIN')
    for i, tag in ((6, b'stage3'), (7, b'app')):
        assert disk[parts[i][1] * 512:].startswith(tag)
    for _, start, _ in parts[3:]:
        magic, = struct.unpack_from('<I', disk, start * 512 + prepare.QNX6_SUPERBLOCK)
        assert magic == prepare.QNX6_MAGIC
    ends = [s + n for _, s, n in parts]
    assert all(end <= start for end, (_, start, _) in zip(ends, parts[1:]))


def test_missing_member_is_named(package, tmp_path):
    next(package.glob('**/app.img')).unlink()
    run = subprocess.run([sys.executable, prepare.__file__, str(package), str(tmp_path / 'out')],
                         capture_output=True, text=True)
    assert run.returncode and 'app.img' in run.stderr
    assert not (tmp_path / 'out').exists()
