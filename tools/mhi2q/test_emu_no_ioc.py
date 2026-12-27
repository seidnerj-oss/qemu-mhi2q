# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (c) 2026 seidnerj
"""Tests for emu_no_ioc: python3 -m unittest tools/mhi2q/test_emu_no_ioc.py"""
import sys
import unittest
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
import emu_no_ioc  # noqa: E402
import emu_sdio  # noqa: E402
from test_emu_sdio import imagefs, summed  # noqa: E402

SCRIPT = (b'#!/bin/sh\n    echo "mounted devices:"\n    mount\n'
          b'    > /tmp/mnand_all_mounts_complete\nexec /etc/boot/boot.sh\n')


def ifs2(script):
    core2 = imagefs({emu_sdio.SCRIPT: script})
    startup = imagefs({'ifs_coreservices2.img': bytes(core2),
                       '.checksum.ifs_coreservices2.img': bytes(4)})
    return imagefs({'ifs_startup.img': bytes(startup)})


class EmuNoIocTest(unittest.TestCase):
    def test_ifs2_mount_listing_skipped(self):
        image = ifs2(SCRIPT)
        size = len(image)
        emu_no_ioc.patch_ifs2(image)
        self.assertEqual(len(image), size)
        startup = emu_sdio.find(image, 0, 'ifs_startup.img')[3]
        core2 = emu_sdio.find(image, startup, 'ifs_coreservices2.img')[3]
        _, _, _, start, n = emu_sdio.find(image, core2, emu_sdio.SCRIPT)
        text = bytes(image[start:start + n])
        self.assertNotIn(b'\n    mount\n', text)
        self.assertIn(b'mounts_complete\nexec /etc/boot/boot.sh', text)
        for base in (0, startup, core2):
            self.assertEqual(summed(image, base), 0)

    def test_system_run_mode(self):
        part = bytearray(b'\0' * 100 + b'x\nread RUN_MODE < /dev/ooc/startup'
                         b'\nexport RUN_MODE\n' + b'\0' * 100)
        size = len(part)
        at = emu_no_ioc.patch_system(part)
        self.assertEqual(len(part), size)
        self.assertEqual(bytes(part[at:at + 15]), b'RUN_MODE=normal')
        self.assertNotIn(b'/dev/ooc/startup', bytes(part))

    def test_refuses_missing_or_repeated(self):
        with self.assertRaises(SystemExit):
            emu_no_ioc.patch_system(bytearray(b'nothing here'))
        twice = bytearray(emu_no_ioc.RUN_MODE_READ * 2)
        with self.assertRaises(SystemExit):
            emu_no_ioc.patch_system(twice)
        with self.assertRaises(SystemExit):
            emu_no_ioc.patch_ifs2(ifs2(b'#!/bin/sh\necho hi\n'))


if __name__ == '__main__':
    unittest.main()
