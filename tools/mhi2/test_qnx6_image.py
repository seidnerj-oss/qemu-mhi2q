#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (c) 2026 seidnerj
"""Tests for qnx6_image.py: build a small tree, read it back with qnx6_read.py.

Run: python3 -m unittest tools/mhi2/test_qnx6_image.py
"""
import mmap
import os
import sys
import tempfile
import unittest
from unittest import mock

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import qnx6_image  # noqa: E402
import qnx6_read  # noqa: E402


class RecordingMmap(mmap.mmap):
    """mmap.mmap that records each call's keywords.

    A subclass, not a Mock, because build() checks isinstance(data, mmap.mmap).
    """
    calls = []
    accepts_trackfd = True

    def __new__(cls, *args, **kwargs):
        cls.calls.append(dict(kwargs))
        if "trackfd" in kwargs:
            if not cls.accepts_trackfd:
                raise TypeError(
                    "'trackfd' is an invalid keyword argument for mmap()")
            kwargs.pop("trackfd")  # lets the 3.13 path run on any Python
        return super().__new__(cls, *args, **kwargs)


class Mmap312(RecordingMmap):
    """Python 3.12's mmap.mmap: no trackfd keyword."""
    calls = []
    accepts_trackfd = False


class Mmap313(RecordingMmap):
    """Python 3.13+'s mmap.mmap: takes trackfd."""
    calls = []


class MmapKwargsTest(unittest.TestCase):
    def test_python_312_gets_no_trackfd(self):
        self.assertEqual(qnx6_image.mmap_kwargs((3, 12, 8, "final", 0)), {})

    def test_python_313_gets_trackfd_false(self):
        self.assertEqual(qnx6_image.mmap_kwargs((3, 13, 0, "final", 0)),
                         {"trackfd": False})

    def test_later_python_gets_trackfd_false(self):
        self.assertEqual(qnx6_image.mmap_kwargs((4, 0, 0, "final", 0)),
                         {"trackfd": False})


class BuildRoundTripTest(unittest.TestCase):
    FILES = {
        "a.txt": b"hello qnx6\n",
        "empty.bin": b"",
        "sub/big.bin": bytes(range(256)) * 40,  # 10240 bytes, several blocks
        "sub/" + "n" * 40 + ".dat": b"long name\n",  # > 27 chars: long-name tree
    }

    def setUp(self):
        self.tmp = tempfile.TemporaryDirectory()
        self.addCleanup(self.tmp.cleanup)
        self.src = os.path.join(self.tmp.name, "src")
        for rel, data in self.FILES.items():
            path = os.path.join(self.src, rel)
            os.makedirs(os.path.dirname(path), exist_ok=True)
            with open(path, "wb") as fh:
                fh.write(data)
        self.img = os.path.join(self.tmp.name, "out.img")

    def build_and_check(self):
        with mock.patch("builtins.print"):
            qnx6_image.build(self.src, self.img, 64, None)
        fs = qnx6_read.Qnx6(self.img, 0)
        self.addCleanup(fs.f.close)
        for rel, data in self.FILES.items():
            ino = 1
            for part in rel.split("/"):
                ino = dict(fs.listdir(ino))[part]
            self.assertEqual(fs.read_file(ino), data, rel)

    def test_build_on_this_python(self):
        self.build_and_check()

    def build_as(self, version, mmap_class):
        with mock.patch.object(qnx6_image.sys, "version_info", version), \
                mock.patch.object(qnx6_image.mmap, "mmap", mmap_class):
            self.build_and_check()
        self.assertTrue(mmap_class.calls)
        return mmap_class.calls

    def test_build_on_python_312_mmap(self):
        """The 3.12 path: no trackfd keyword reaches mmap.mmap."""
        Mmap312.calls = []
        for kwargs in self.build_as((3, 12, 8, "final", 0), Mmap312):
            self.assertNotIn("trackfd", kwargs)

    def test_build_on_python_313_passes_trackfd_false(self):
        Mmap313.calls = []
        for kwargs in self.build_as((3, 13, 0, "final", 0), Mmap313):
            self.assertIs(kwargs.get("trackfd"), False)


if __name__ == "__main__":
    unittest.main()
