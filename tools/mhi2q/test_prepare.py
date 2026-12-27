# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (c) 2026 seidnerj
"""Tests for prepare.py: python3 -m unittest tools/mhi2q/test_prepare.py"""
import json
import struct
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent.parent / 'mhi2'))
sys.path.insert(0, str(Path(__file__).resolve().parent))
import prepare  # noqa: E402
import qnx6_read  # noqa: E402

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


EDIT_MODULE = '''
from emu_no_ioc import replace_once


def stage(name, root, argument):
    if name == 'navdb':
        (root / 'note').write_text(argument)


def edit(disk, partitions, argument):
    offset, size = partitions['app']
    with open(disk, 'r+b') as f:
        f.seek(offset)
        data = f.read(size)
        f.seek(offset)
        f.write(replace_once(data, b'before', b'after!', 'the app partition'))
    return {'offset': offset}
'''


class EmuEditTest(unittest.TestCase):
    """--emu-edit, through the script itself on a package of stand-in files."""

    def setUp(self):
        work = tempfile.TemporaryDirectory()
        self.addCleanup(work.cleanup)
        self.work = Path(work.name)
        mmx = self.work / 'package/MMX2QC'
        for entry in prepare.LAYOUT:
            if len(entry) == 3 and entry[1] == prepare.PKG:
                path = mmx / entry[2].format(v='10')
                path.parent.mkdir(parents=True, exist_ok=True)
                path.write_bytes(b'before ' + entry[0].encode())
        mifs = mmx / 'mifs-stage1/10/default/mifs.mbn'
        mifs.parent.mkdir(parents=True)
        mifs.write_bytes(struct.pack('<10I', 5, 3, 0, 0x80200000, 4, 4, 0, 0,
                                     0, 0) + b'code')

    def run_prepare(self, *options):
        return subprocess.run(
            [sys.executable, str(Path(prepare.__file__)),
             str(self.work / 'package'), str(self.work / 'out'),
             '--variant', '10', '--emmc-mib', '1024', *options],
            capture_output=True, text=True)

    def test_module_stages_files_and_edits_the_disk(self):
        module = self.work / 'my_edit.py'
        module.write_text(EDIT_MODULE)
        run = self.run_prepare('--emu-edit', f'{module}=a=b')
        self.assertEqual(run.returncode, 0, run.stderr)
        manifest = json.loads((self.work / 'out/manifest.json').read_text())
        first = {p['name']: p['first_lba'] * prepare.SECTOR
                 for p in manifest['partitions']}
        self.assertEqual(manifest['emu_edits'], [
            {'module': str(module), 'argument': 'a=b',
             'result': {'offset': first['app']}}])
        disk = self.work / 'out/emmc.img'
        with disk.open('rb') as f:
            f.seek(first['app'])
            self.assertEqual(f.read(10), b'after! app')
            f.seek(first['system'])
            self.assertEqual(f.read(13), b'before system')
        for name, content in (('navdb', {'note': b'a=b'}), ('ols', {})):
            fs = qnx6_read.Qnx6(str(disk), first[name])
            self.addCleanup(fs.f.close)
            self.assertEqual({n: fs.read_file(inode)
                              for n, inode in fs.listdir(1)
                              if n not in ('.', '..')}, content)

    def test_without_edits(self):
        self.assertEqual(self.run_prepare().returncode, 0)
        manifest = json.loads((self.work / 'out/manifest.json').read_text())
        self.assertEqual(manifest['emu_edits'], [])

    def test_refuses_a_module_without_hooks(self):
        module = self.work / 'empty.py'
        module.write_text('')
        for spec, message in ((module, 'defines neither'),
                              (self.work / 'none.py', 'not a Python file')):
            run = self.run_prepare('--emu-edit', str(spec))
            self.assertNotEqual(run.returncode, 0)
            self.assertIn(message, run.stderr)
            self.assertFalse((self.work / 'out').exists())


if __name__ == '__main__':
    unittest.main()
