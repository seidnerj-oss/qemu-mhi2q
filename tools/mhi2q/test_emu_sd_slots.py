# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (c) 2026 seidnerj
"""Tests for emu_sd_slots: python3 -m unittest tools/mhi2q/test_emu_sd_slots.py"""
import sys
import tempfile
import unittest
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
import emu_no_sdcc_slots  # noqa: E402
import emu_sd_slots  # noqa: E402

DRV = (b'        devb-sdmmc-rim-msmsdcc blk cache=2M,noatime,ra=128k:128k disk '
       b'name=%s cam quiet,cache,pnp sdmmc verbose=0,bs=dname=compat ')
C1 = b'sdio idx=1,bs=cd=p26:en=35:wp=p20:maxclk=43300000,timing=hs\n'
C2 = b'sdio idx=2,bs=cd=p23:en=37:wp=p19:maxclk=43300000,timing=hs\n'
B1 = b'sdio idx=1,bs=cd=p26:en=35:wp=p20:maxclk=43300000\n'
WLAN = b'    io-sdiorm-mib2-qc -hioport=0x121C0000,irq=0x85 -c43243000 &\n'
STARTUP = (b'    if [ $REVISION -gt 300 ]\n    then\n' +
           DRV % b'sda' + C1 + DRV % b'sdb' + C2 + b'    else\n' +
           DRV % b'sdb' + B1 + DRV % b'sda' + C2 + b'    fi\n' +
           WLAN + WLAN)


def lines(data, key):
    return [line for line in data.split(b'\n') if key in line]


class EmuSdSlotsTest(unittest.TestCase):
    def partition(self):
        return bytearray(b'\0' * 64 + STARTUP + b'\0' * 64)

    def test_rewrites_all_four_calls(self):
        part = self.partition()
        size = len(part)
        offsets = emu_sd_slots.patch_system(part)
        self.assertEqual(len(part), size)
        self.assertEqual(len(offsets), 4)
        text = bytes(part)
        self.assertNotIn(b'cd=p', text)
        self.assertNotIn(b'wp=p', text)
        self.assertNotIn(b'en=3', text)
        calls = lines(text, b'sdio idx=')
        self.assertEqual(len(calls), 4)
        for line in calls:
            self.assertIn(b',hc=sdcc,bs=maxclk=43300000', line)
            self.assertIn(b'devb-sdmmc-rim-msmsdcc blk', line)
        # Line structure is unchanged: same newlines at the same offsets.
        before = [i for i, c in enumerate(self.partition()) if c == 0x0a]
        after = [i for i, c in enumerate(text) if c == 0x0a]
        self.assertEqual(before, after)
        # The B sample idx=1 call keeps its lack of timing=hs.
        self.assertIn(b'sdio idx=1,hc=sdcc,bs=maxclk=43300000 ', text)

    def test_refuses_repatch_and_bypassed_input(self):
        part = self.partition()
        emu_sd_slots.patch_system(part)
        with self.assertRaises(SystemExit):
            emu_sd_slots.patch_system(part)
        with self.assertRaises(SystemExit):
            emu_sd_slots.patch_system(bytearray(b'no drivers here'))

    def test_keeps_wlan_bypass(self):
        part = self.partition()
        emu_sd_slots.patch_system(part)
        emu_no_sdcc_slots.patch_system(part, ('wlan',))
        text = bytes(part)
        self.assertNotIn(b'io-sdiorm', text)
        self.assertEqual(text.count(b'devb-sdmmc-rim-msmsdcc blk'), 4)
        # The SD part of the old bypass no longer finds anything to undo:
        # applying it after this patch would silence the drivers again, so
        # prepare.py refuses the combination.
        self.assertEqual(len(emu_no_sdcc_slots.patch_system(
            bytearray(part), ('sd',))), 4)

    def test_patch_disk(self):
        with tempfile.NamedTemporaryFile() as disk:
            disk.write(b'\xff' * 512 + self.partition() + b'\xff' * 512)
            disk.flush()
            size = len(self.partition())
            offsets = emu_sd_slots.patch_disk(disk.name, 512, size)
            data = Path(disk.name).read_bytes()
            expect = self.partition()
            emu_sd_slots.patch_system(expect)
            self.assertEqual(data[512:512 + size], bytes(expect))
            self.assertEqual(data[:512], b'\xff' * 512)
            self.assertEqual(data[512 + size:], b'\xff' * 512)
            self.assertEqual([o - 512 for o in offsets],
                             [STARTUP.index(C1) + 64,
                              STARTUP.index(C2) + 64,
                              STARTUP.index(B1) + 64,
                              STARTUP.rindex(C2) + 64])


if __name__ == '__main__':
    unittest.main()
