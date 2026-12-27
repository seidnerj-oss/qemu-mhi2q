# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (c) 2026 seidnerj
"""Tests for emu_no_rcc: python3 -m unittest tools/mhi2q/test_emu_no_rcc.py"""
import json
import re
import sys
import tempfile
import unittest
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
import emu_no_rcc  # noqa: E402

DSISTARTUP = (b'{\n\t"version" : 1,\n\t' + emu_no_rcc.WAIT_COMMENT +
              b'\n\t"wait_for_ooc" : true,\n\t"on_startup_normal" : []\n}\n')
PERSISTENCE = (b'{"P": {"backends": {\n'
               b' "rcc": ["asi.persistence", 1, {}],\n'
               b' "database": ["SQLite", "/mnt/persist/x.sqlite"]},\n'
               b' "default": "database",\n'
               b' "mapping": [{"partitions": [0], "backend": "rcc"}]}}\n')


def parse(text):
    """Parse the firmware's JSON dialect (# comment lines)."""
    return json.loads(re.sub(rb'(?m)^\s*#.*$', b'', text))


class EmuNoRccTest(unittest.TestCase):
    def partition(self):
        return bytearray(b'\0' * 64 + DSISTARTUP + b'\0' * 64 +
                         PERSISTENCE + b'\0' * 64)

    def test_patch_system(self):
        part = self.partition()
        size = len(part)
        emu_no_rcc.patch_system(part, emu_no_rcc.EDITS)
        self.assertEqual(len(part), size)
        start = 64
        dsi = parse(bytes(part[start:start + len(DSISTARTUP)]))
        self.assertIs(dsi['wait_for_ooc'], False)
        self.assertEqual(dsi['default_startup_mode'], 'on_startup_normal')
        start += len(DSISTARTUP) + 64
        per = parse(bytes(part[start:start + len(PERSISTENCE)]))['P']
        self.assertEqual(per['backends']['rcc'][0], 'SQLite')
        self.assertEqual(per['default'], 'rcc')
        self.assertNotIn('database', per['backends'])

    def test_patch_disk(self):
        with tempfile.NamedTemporaryFile() as disk:
            disk.write(b'\xff' * 512 + self.partition() + b'\xff' * 512)
            disk.flush()
            size = len(self.partition())
            offsets = emu_no_rcc.patch_disk(disk.name, 512, size,
                                           emu_no_rcc.EDITS)
            data = Path(disk.name).read_bytes()
            expect = self.partition()
            emu_no_rcc.patch_system(expect, emu_no_rcc.EDITS)
            self.assertEqual(data[512:512 + size], bytes(expect))
            self.assertEqual(data[:512], b'\xff' * 512)
            self.assertEqual(len(offsets), len(emu_no_rcc.EDITS))

    def test_ooc_only_keeps_rcc_persistence(self):
        part = self.partition()
        offsets = emu_no_rcc.patch_system(part, emu_no_rcc.OOC_EDITS)
        self.assertEqual(len(offsets), len(emu_no_rcc.OOC_EDITS))
        start = 64
        dsi = parse(bytes(part[start:start + len(DSISTARTUP)]))
        self.assertIs(dsi['wait_for_ooc'], False)
        self.assertEqual(dsi['default_startup_mode'], 'on_startup_normal')
        start += len(DSISTARTUP) + 64
        self.assertEqual(bytes(part[start:start + len(PERSISTENCE)]),
                         PERSISTENCE)
        per = parse(PERSISTENCE)['P']
        self.assertEqual(per['backends']['rcc'][0], 'asi.persistence')

    def test_refuses_missing_or_repeated(self):
        with self.assertRaises(SystemExit):
            emu_no_rcc.patch_system(bytearray(b'nothing here'),
                                    emu_no_rcc.EDITS)
        with self.assertRaises(SystemExit):
            emu_no_rcc.patch_system(self.partition() * 2,
                                    emu_no_rcc.EDITS)


if __name__ == '__main__':
    unittest.main()
