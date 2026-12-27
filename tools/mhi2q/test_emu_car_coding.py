# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (c) 2026 seidnerj
"""Tests for emu_car_coding: python3 -m unittest tools/mhi2q/test_emu_car_coding.py"""
import sys
import tempfile
import unittest
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
import emu_car_coding  # noqa: E402

LSD_SH = (b'VMOPTIONS="$VMOPTIONS -Xcompactexplicitgc"\n\n' +
          emu_car_coding.COMMENT +
          b'\nVMOPTIONS="$VMOPTIONS -Xgcpolicy:gencon"\n')


def bits(byte, lo, hi):
    """CodingImpl's BitHelper.getBitsFromByte."""
    return (byte >> lo) & ((1 << (hi - lo + 1)) - 1)


class EmuCarCodingTest(unittest.TestCase):
    def partition(self):
        return bytearray(b'\0' * 64 + LSD_SH + b'\0' * 64)

    def test_coding_is_a_known_car(self):
        coding = emu_car_coding.CODING
        self.assertEqual(len(coding), 25)
        # class 4, generation 9, derivate 1, supplement 0
        self.assertEqual((bits(coding[1], 0, 3), bits(coding[1], 4, 7),
                          bits(coding[2], 0, 3), bits(coding[2], 4, 7)),
                         (4, 9, 1, 0))

    def test_coding_is_the_a4_b9_limousine(self):
        """CarCodingHelper.calculateCarTypeImpl and KzbMappingHelper, class 4,
        generation 9: derivate 1 is car type 30 (AU491, A4 Limousine), 2 is
        31 (AU492, A4 Avant), 3-5 are 33-35 (AU493-495)."""
        coding = emu_car_coding.CODING
        derivate_to_type = {1: 30, 2: 31, 3: 33, 4: 34, 5: 35}
        car_type = derivate_to_type[bits(coding[2], 0, 3)]
        self.assertEqual(car_type, 30)
        self.assertEqual({30: 'CARMENU_AU491.kzb',
                          31: 'CARMENU_AU492.kzb'}[car_type],
                         'CARMENU_AU491.kzb')

    def test_patch_app(self):
        part = self.partition()
        size = len(part)
        at = emu_car_coding.patch_app(part)
        self.assertEqual(len(part), size)
        self.assertEqual(at, 64 + LSD_SH.index(emu_car_coding.COMMENT))
        line = bytes(part).split(b'\n')[2].rstrip()
        self.assertEqual(
            line,
            b'until /mnt/app/eso/bin/dumb_persistence_writer 28180695 1 '
            + emu_car_coding.CODING.hex().encode() + b';do sleep 1;done')

    def test_patch_disk(self):
        with tempfile.NamedTemporaryFile() as disk:
            disk.write(b'\xff' * 512 + self.partition() + b'\xff' * 512)
            disk.flush()
            size = len(self.partition())
            at = emu_car_coding.patch_disk(disk.name, 512, size)
            data = Path(disk.name).read_bytes()
            expect = self.partition()
            emu_car_coding.patch_app(expect)
            self.assertEqual(data[512:512 + size], bytes(expect))
            self.assertEqual(data[:512], b'\xff' * 512)
            self.assertEqual(at, 512 + 64 + LSD_SH.index(
                emu_car_coding.COMMENT))

    def test_refuses_missing_or_repeated(self):
        with self.assertRaises(SystemExit):
            emu_car_coding.patch_app(bytearray(b'nothing here'))
        with self.assertRaises(SystemExit):
            emu_car_coding.patch_app(self.partition() * 2)


if __name__ == '__main__':
    unittest.main()
