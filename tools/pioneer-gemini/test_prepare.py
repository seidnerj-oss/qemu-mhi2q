# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (c) 2026 seidnerj
"""Tests for prepare.py.

Run: python3 -m unittest tools/pioneer-gemini/test_prepare.py
"""
import shutil
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
import prepare  # noqa: E402

ENVIRON = 'on init\n    export HOME /\n    export DFBARGS quiet,no-cursor\n'


class DisableGpuTest(unittest.TestCase):
    def test_adds_the_setting_once(self):
        once = prepare.disable_gpu(ENVIRON)
        self.assertEqual(once, ENVIRON.replace(
            'no-cursor', 'no-cursor,disable-module=gal'))
        self.assertEqual(prepare.disable_gpu(once), once)

    def test_needs_exactly_one_setting(self):
        for text in ('on init\n', ENVIRON + ENVIRON):
            with self.assertRaises(ValueError):
                prepare.disable_gpu(text)


class NandTest(unittest.TestCase):
    def setUp(self):
        work = tempfile.TemporaryDirectory()
        self.addCleanup(work.cleanup)
        self.work = Path(work.name)
        self.inputs = {}
        for name in ('rootfs', 'spsdk', 'spapp', 'runtime_cfg'):
            self.inputs[name] = self.work / name
            self.inputs[name].write_bytes(name.encode())

    def test_layout_matches_mtdparts(self):
        image = self.work / 'nand.img'
        prepare.build_nand(image, self.inputs)
        self.assertEqual(image.stat().st_size, 256 << 20)
        parts = prepare.mtdparts().split(':', 1)[1].split(',')
        self.assertEqual(parts.pop(), '-(userdata)')
        offset = 0
        with open(image, 'rb') as file:
            for part, (name, _, source) in zip(parts, prepare.LAYOUT,
                                               strict=True):
                size, label = part.rstrip(')').split('k(')
                self.assertEqual(label, name)
                file.seek(offset)
                want = (source or '').encode()
                self.assertEqual(file.read(16), want.ljust(16, b'\xff'))
                offset += int(size) * 1024
            file.seek(offset)
            self.assertEqual(file.read(16), b'\xff' * 16)

    def test_too_large_input(self):
        with open(self.inputs['rootfs'], 'wb') as file:
            file.truncate((5 << 20) + 1)
        with self.assertRaisesRegex(ValueError, 'rootfs.'):
            prepare.build_nand(self.work / 'nand.img', self.inputs)


@unittest.skipUnless(shutil.which('mksquashfs') and shutil.which('unsquashfs'),
                     'needs squashfs-tools')
class RepackTest(unittest.TestCase):
    def test_repack(self):
        with tempfile.TemporaryDirectory() as work:
            work = Path(work)
            tree = work / 'in'
            tree.mkdir()
            (tree / 'init.environ.rc').write_text(ENVIRON)
            (tree / 'other').write_text('same')
            subprocess.run(['mksquashfs', tree, work / 'in.sqfs', '-comp',
                            'lzo', '-quiet', '-no-progress'], check=True)
            prepare.repack_rootfs(work / 'in.sqfs', work / 'out.sqfs', work)
            subprocess.run(['unsquashfs', '-quiet', '-no-progress', '-d',
                            work / 'out', work / 'out.sqfs'], check=True)
            self.assertIn('disable-module=gal',
                          (work / 'out/init.environ.rc').read_text())
            self.assertEqual((work / 'out/other').read_text(), 'same')


if __name__ == '__main__':
    unittest.main()
