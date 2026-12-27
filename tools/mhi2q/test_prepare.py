# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (c) 2026 seidnerj
"""Tests for prepare.py: python3 -m unittest tools/mhi2q/test_prepare.py"""
import struct
import sys
import tempfile
import unittest
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
import prepare  # noqa: E402

SUPERBLOCK = 0x2000


class EmptyQnx6Test(unittest.TestCase):
    def test_empty_fs_has_free_inodes(self):
        with tempfile.TemporaryDirectory() as work:
            image = Path(work) / 'ota.qnx6'
            prepare.empty_qnx6(image, 16, None)
            data = image.read_bytes()
        magic, = struct.unpack_from('<I', data, SUPERBLOCK)
        self.assertEqual(magic, 0x68191122)
        inodes, free_inodes, _, free_blocks = struct.unpack_from(
            '<4I', data, SUPERBLOCK + 52)
        self.assertEqual(free_inodes, 16 * 64)
        self.assertGreater(inodes, free_inodes)
        self.assertGreater(free_blocks, 0)
        self.assertEqual(len(data), 16 * 1024 * 1024)

    def test_bitmap_covers_every_block(self):
        # A bitmap sized for the (empty) content and not the partition made
        # every mkdir on /mnt/ota fail with ENOSPC while df showed 2% used.
        with tempfile.TemporaryDirectory() as work:
            image = Path(work) / 'ota.qnx6'
            prepare.empty_qnx6(image, 64, None)
            data = image.read_bytes()
        num_blocks, free_blocks = struct.unpack_from('<2I', data,
                                                     SUPERBLOCK + 60)
        bitmap_bytes, = struct.unpack_from('<Q', data, SUPERBLOCK + 72 + 80)
        self.assertEqual(bitmap_bytes, (num_blocks + 7) // 8)
        self.assertGreater(free_blocks, num_blocks * 9 // 10)


if __name__ == '__main__':
    unittest.main()
