# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (c) 2026 seidnerj
"""Tests for emu_no_sdcc_slots: python3 -m unittest tools/mhi2q/test_emu_no_sdcc_slots.py"""
import sys
import tempfile
import unittest
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
import emu_no_sdcc_slots  # noqa: E402

SD = (b'        devb-sdmmc-rim-msmsdcc blk cache=2M disk name=sd%s'
      b' sdio idx=%d\n')
WLAN = b'    io-sdiorm-mib2-qc -hioport=0x121C0000,irq=0x85 -c43243000 &\n'
STARTUP = (b'start_drivers()\n{\n' + SD % (b'a', 1) + SD % (b'b', 2) +
           b'else\n' + SD % (b'b', 1) + SD % (b'a', 2) + b'}\n' + WLAN +
           b'fi\n' + WLAN)


class EmuNoSdccSlotsTest(unittest.TestCase):
    def partition(self):
        return bytearray(b'\0' * 64 + STARTUP + b'\0' * 64)

    def test_patch_system(self):
        part = self.partition()
        size = len(part)
        offsets = emu_no_sdcc_slots.patch_system(part, ('sd', 'wlan'))
        self.assertEqual(len(part), size)
        self.assertEqual(len(offsets), 6)
        text = bytes(part[64:64 + len(STARTUP)])
        self.assertNotIn(b'devb-sdmmc', text)
        self.assertNotIn(b'io-sdiorm', text)
        self.assertIn(b'        :                      blk cache=2M', text)
        self.assertIn(b'    :                 -hioport=0x121C0000', text)
        # Every driver line now starts with the shell no-op.
        for line in text.split(b'\n'):
            if b'sdio idx' in line or b'hioport' in line:
                self.assertTrue(line.lstrip().startswith(b': '), line)

    def test_patch_disk(self):
        with tempfile.NamedTemporaryFile() as disk:
            disk.write(b'\xff' * 512 + self.partition() + b'\xff' * 512)
            disk.flush()
            size = len(self.partition())
            offsets = emu_no_sdcc_slots.patch_disk(disk.name, 512, size,
                                                   ('sd', 'wlan'))
            data = Path(disk.name).read_bytes()
            expect = self.partition()
            emu_no_sdcc_slots.patch_system(expect, ('sd', 'wlan'))
            self.assertEqual(data[512:512 + size], bytes(expect))
            self.assertEqual(data[:512], b'\xff' * 512)
            self.assertEqual(data[512 + size:], b'\xff' * 512)
            self.assertEqual(len(offsets), 6)

    def test_refuses_unexpected_count(self):
        with self.assertRaises(SystemExit):
            emu_no_sdcc_slots.patch_system(bytearray(b'nothing here'),
                                           ('sd', 'wlan'))
        with self.assertRaises(SystemExit):
            emu_no_sdcc_slots.patch_system(self.partition() * 2,
                                           ('sd', 'wlan'))

    def test_wlan_group_only(self):
        part = self.partition()
        offsets = emu_no_sdcc_slots.patch_system(part, ('wlan',))
        text = bytes(part)
        self.assertEqual(len(offsets), 2)
        self.assertNotIn(b'io-sdiorm', text)
        self.assertEqual(text.count(b'devb-sdmmc-rim-msmsdcc blk'), 4)

    def test_refuses_bad_groups(self):
        for groups in ((), ('sd', 'usb'), ('SD',)):
            with self.assertRaises(SystemExit):
                emu_no_sdcc_slots.patch_system(self.partition(), groups)


if __name__ == '__main__':
    unittest.main()
