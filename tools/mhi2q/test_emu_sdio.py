# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (c) 2026 seidnerj
"""Tests for emu_sdio: run with python3 -m unittest tools/mhi2q/test_emu_sdio.py"""
import struct
import sys
import unittest
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
import emu_sdio  # noqa: E402

SCRIPT = (b'#!/bin/sh\necho start\n'
          b'devb-sdmmc-rim-msmsdcc disk cam quiet sdmmc verbose=0,'
          b'temp_log_freq=60000 sdio idx=0\n'
          + b'#' * 200 + b'\necho done\n')


def imagefs(files):
    """Build a minimal imagefs holding regular files, checksum included."""
    dirent = 64
    records = b''
    data = b''
    data_base = dirent + sum(32 + len(n) + 4 for n in files) + 4
    data_base = (data_base + 3) & ~3
    for name, body in files.items():
        raw = name.encode() + b'\0'
        raw += b'\0' * (-(32 + len(raw)) % 4)
        start = data_base + len(data)
        # size, extattr offset, ino, mode, then gid/uid/mtime
        records += struct.pack('<HHII', 32 + len(raw), 0, 0, 0x81a4) \
            + bytes(12) + struct.pack('<II', start, len(body)) + raw
        data += body + b'\0' * (-len(body) % 4)
    image = bytearray(dirent) + records + bytes(4)
    image += bytes(data_base - len(image)) + data + bytes(4)
    image[0:7] = b'imagefs'
    struct.pack_into('<II', image, 8, len(image), 0)
    struct.pack_into('<I', image, 16, dirent)
    emu_sdio.fix_checksum(image, 0)
    return image


def summed(image, base):
    size = struct.unpack_from('<I', image, base + 8)[0]
    return sum(struct.unpack_from(f'<{size // 4}I', image, base)) & 0xffffffff


class EmuSdioTest(unittest.TestCase):
    def build(self, script=SCRIPT):
        core2 = imagefs({emu_sdio.SCRIPT: script})
        startup = imagefs({'ifs_coreservices2.img': bytes(core2),
                           '.checksum.ifs_coreservices2.img': bytes(4)})
        return imagefs({'ifs_startup.img': bytes(startup)})

    def test_patch_keeps_size_and_checksums(self):
        image = self.build()
        size = len(image)
        emu_sdio.patch_ifs2(image)
        self.assertEqual(len(image), size)
        startup = emu_sdio.find(image, 0, 'ifs_startup.img')[3]
        core2 = emu_sdio.find(image, startup, 'ifs_coreservices2.img')[3]
        _, _, _, start, length = emu_sdio.find(image, core2, emu_sdio.SCRIPT)
        text = bytes(image[start:start + length])
        self.assertEqual(len(text), len(SCRIPT))
        self.assertIn(b'sdio idx=0' + emu_sdio.SDIO_ARGS + b'\n#', text)
        self.assertTrue(text.endswith(b'\necho done\n'))
        for base in (0, startup, core2):
            self.assertEqual(summed(image, base), 0)
        checksum = emu_sdio.find(image, startup,
                                 '.checksum.ifs_coreservices2.img')[3]
        size2 = struct.unpack_from('<I', image, core2 + 8)[0]
        self.assertEqual(image[checksum:checksum + 4],
                         image[core2 + size2 - 4:core2 + size2])

    def test_drop_temp_poll(self):
        image = self.build()
        size = len(image)
        emu_sdio.patch_script(image, emu_sdio.drop_temp_poll)
        self.assertEqual(len(image), size)
        startup = emu_sdio.find(image, 0, 'ifs_startup.img')[3]
        core2 = emu_sdio.find(image, startup, 'ifs_coreservices2.img')[3]
        _, _, _, start, length = emu_sdio.find(image, core2, emu_sdio.SCRIPT)
        text = bytes(image[start:start + length])
        self.assertIn(b'verbose=0,temp_log_freq=0     sdio idx=0\n', text)
        for base in (0, startup, core2):
            self.assertEqual(summed(image, base), 0)

    def test_drop_temp_poll_refuses_without_option(self):
        with self.assertRaises(SystemExit):
            emu_sdio.drop_temp_poll(b'sdmmc verbose=0 sdio idx=0\n')

    def test_refuses_without_room(self):
        script = SCRIPT.replace(b'#' * 200, b'#' * 20)
        with self.assertRaises(SystemExit):
            emu_sdio.patch_ifs2(self.build(script))

    def test_refuses_two_driver_calls(self):
        script = SCRIPT + b'x sdio idx=0\n'
        with self.assertRaises(SystemExit):
            emu_sdio.patch_ifs2(self.build(script))


if __name__ == '__main__':
    unittest.main()
