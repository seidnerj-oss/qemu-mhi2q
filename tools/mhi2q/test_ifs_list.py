# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (c) 2026 seidnerj
"""ifs_list / ifs_extract on synthetic QNX images (run: python3 -E -m unittest tools/mhi2q/test_ifs_list.py).

The cases that try LZO are skipped without liblzo2; the UCL (NRV2B) cases use a small encoder below."""
import ctypes
import hashlib
import os
import struct
import subprocess
import sys
import tempfile
import unittest

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)
import ifs_list  # noqa: E402

try:
    ifs_list.load_lzo2()
    HAVE_LZO = True
except OSError:
    HAVE_LZO = False
needs_lzo = unittest.skipUnless(HAVE_LZO, "needs liblzo2")

PAYLOAD = b"#!/bin/sh\necho hi\n" * 4


def _attr(size, ino, mode):
    return struct.pack("<HHIIIII", size, 0, ino, mode, 0, 0, 0)


def _pad4(b):
    return b + b"\0" * (-len(b) % 4)


def imagefs():
    """root dir, dir bin, file bin/hello, symlink lib/x -> hello."""
    dir_off = 0x40
    ents = []
    for ino, name in ((1, b""), (2, b"bin")):
        path = _pad4(name + b"\0")
        ents.append(_attr(24 + len(path), ino, 0o040755) + path)
    fpath = _pad4(b"bin/hello\0")
    file_ent_len = 32 + len(fpath)
    lname, ltarget = b"lib/x\0", b"hello\0"
    link = struct.pack("<HH", len(lname), len(ltarget) - 1) + _pad4(lname + ltarget)
    link_ent = _attr(24 + len(link), 4, 0o120777) + link
    hdr_dir_size = dir_off + sum(map(len, ents)) + file_ent_len + len(link_ent) + 4
    data_off = (hdr_dir_size + 15) & ~15
    ents.append(_attr(file_ent_len, 3, 0o100755) + struct.pack("<II", data_off, len(PAYLOAD)) + fpath)
    ents.append(link_ent)
    body = b"".join(ents) + b"\0" * 4
    img = bytearray(data_off + len(PAYLOAD))
    img[0:7] = b"imagefs"
    struct.pack_into("<III", img, 8, len(img), hdr_dir_size, dir_off)
    img[dir_off:dir_off + len(body)] = body
    img[data_off:] = PAYLOAD
    return bytes(img)


def startup(ssize=0x100, flags1=0):
    s = bytearray(ssize)
    s[0:4] = ifs_list.STARTUP_MAGIC
    s[6] = flags1
    struct.pack_into("<I", s, 0x20, ssize)
    return bytes(s)


class Nrv2bWriter:
    """Minimal NRV2B encoder (8-bit bit buffer): control bytes are placed where the decoder fetches them."""

    def __init__(self):
        self.out, self.ctl, self.left = bytearray(), 0, 0

    def bit(self, b):
        if self.left == 0:
            self.ctl, self.left = len(self.out), 8
            self.out.append(0)
        self.left -= 1
        if b:
            self.out[self.ctl] |= 1 << self.left

    def gamma(self, v):
        bits = bin(v)[3:]
        for k, b in enumerate(bits):
            self.bit(int(b))
            self.bit(1 if k == len(bits) - 1 else 0)

    def literal(self, c):
        self.bit(1)
        self.out.append(c)

    def match3(self, off_byte, len_bits):
        """New offset (gamma 3 + one byte), then a 2-bit length code."""
        self.bit(0)
        self.gamma(3)
        self.out.append(off_byte)
        for b in len_bits:
            self.bit(b)

    def end(self):
        self.bit(0)
        self.gamma(0x1000002)
        self.out.append(0xFF)
        return bytes(self.out)


def ucl_literals(data, chunk=0x40):
    """BE16-length NRV2B blocks holding only literals, as an independent encoding of data."""
    out = b""
    for k in range(0, len(data), chunk):
        w = Nrv2bWriter()
        for c in data[k:k + chunk]:
            w.literal(c)
        blk = w.end()
        out += struct.pack(">H", len(blk)) + blk
    return out + b"\0\0"


def lzo_wrap(data, chunk=0x40):
    lib = ifs_list.load_lzo2()
    wrk = ctypes.create_string_buffer(1 << 18)
    out = b""
    for k in range(0, len(data), chunk):
        src = data[k:k + chunk]
        dst = ctypes.create_string_buffer(len(src) * 2 + 64)
        n = ctypes.c_size_t(0)
        assert lib.lzo1x_1_compress(src, ctypes.c_size_t(len(src)), dst, ctypes.byref(n), wrk) == 0
        out += struct.pack(">H", n.value) + dst.raw[:n.value]
    return out + b"\0\0"


class IfsList(unittest.TestCase):
    def check(self, blob, off):
        found = list(ifs_list.images(blob))
        self.assertEqual([o for o, _ in found], [off])
        ents = [(k, n, x) for k, n, x, _ in ifs_list.entries(found[0][1])]
        self.assertEqual(ents, [("D", "", None), ("D", "bin", None), ("F", "bin/hello", len(PAYLOAD)), ("L", "lib/x", "hello")])
        data = next(d for k, n, x, d in ifs_list.entries(found[0][1]) if k == "F")
        self.assertEqual(data, PAYLOAD)

    @needs_lzo
    def test_raw_imagefs_after_startup(self):
        self.check(b"\0" * 8 + startup() + imagefs(), 8)

    @needs_lzo
    def test_lzo_imagefs_whose_first_literal_spells_imagefs(self):
        comp = lzo_wrap(imagefs())
        self.assertIn(b"imagefs", comp[:0x20])  # the case a raw signature search gets wrong
        self.check(startup() + comp, 0)

    @needs_lzo
    def test_two_images_and_a_stray_magic(self):
        blob = startup() + lzo_wrap(imagefs())
        blob += ifs_list.STARTUP_MAGIC + b"\xff" * 0x40  # magic with a nonsense startup size
        second = len(blob)
        blob += startup() + imagefs()
        self.assertEqual([o for o, _ in ifs_list.images(blob)], [0, second])

    def test_nrv2b_match_and_end_marker(self):
        w = Nrv2bWriter()
        for c in b"abc":
            w.literal(c)
        w.match3(2, (1, 0))  # offset 3, copy 3 bytes
        w.literal(ord("!"))
        self.assertEqual(ifs_list.nrv2b(w.end()), b"abcabc!")

    def test_nrv2b_rejects_offset_before_start(self):
        w = Nrv2bWriter()
        w.literal(ord("a"))
        w.match3(5, (1, 0))  # offset 6 with one byte of output
        with self.assertRaises(ValueError):
            ifs_list.nrv2b(w.end())

    @needs_lzo
    def test_ucl_imagefs_selected_by_startup_flags(self):
        comp = ucl_literals(imagefs())
        self.check(startup(flags1=ifs_list.COMPRESS_UCL | 1) + comp, 0)
        # The same stream behind an LZO-flagged header is not misread as an image.
        self.assertEqual(list(ifs_list.images(startup(flags1=ifs_list.COMPRESS_LZO) + comp)), [])

    @needs_lzo
    def test_ifs_extract_cli(self):
        with tempfile.TemporaryDirectory() as t:
            src, out = os.path.join(t, "x.ifs"), os.path.join(t, "hello")
            with open(src, "wb") as f:
                f.write(startup() + lzo_wrap(imagefs()))
            r = subprocess.run([sys.executable, os.path.join(HERE, "ifs_extract.py"), src, "0", "bin/hello", out],
                               capture_output=True, text=True, check=True)
            self.assertIn(hashlib.sha256(PAYLOAD).hexdigest(), r.stdout)
            with open(out, "rb") as f:
                self.assertEqual(f.read(), PAYLOAD)
            for offset, path in (("0x10", "bin/hello"), ("0", "bin/none")):
                r = subprocess.run([sys.executable, os.path.join(HERE, "ifs_extract.py"), src, offset, path, out],
                                   capture_output=True, text=True)
                self.assertNotEqual(r.returncode, 0)


if __name__ == "__main__":
    unittest.main()
