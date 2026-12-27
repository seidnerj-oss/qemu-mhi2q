#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (c) 2026 seidnerj
"""Checks for the guest libraries: the link stand-in runs on the host, and
build_guest.sh builds all three where clang and lld are installed.
Run: python3 -m pytest tools/au491"""
import os
import struct
import subprocess
from pathlib import Path

import pytest

HERE = Path(__file__).resolve().parent


@pytest.mark.parametrize('flags', [[], ['-DLINK_MOTION_STEPS'],
                                   ['-DLINK_NO_TACHO_RANGE_LAMPS']])
def test_link_stand_in(tmp_path, flags):
    exe = tmp_path / 'test_spislave'
    subprocess.run([os.environ.get('CC', 'cc'), '-Wall', '-Wextra', '-Werror', *flags,
                    str(HERE / 'guest/test_spislave.c'), '-o', str(exe)], check=True)
    subprocess.run([str(exe)], check=True, stderr=subprocess.DEVNULL)


def test_build_guest(tmp_path):
    extra = tmp_path / 'extra.c'
    extra.write_text('#include "link.h"\n'
                     'void link_extra_records(uint8_t *frame, int t)\n'
                     '{ link_signal(frame, 0x123, (const uint8_t *)&t, 1); }\n')
    run = subprocess.run(['bash', str(HERE / 'build_guest.sh'), str(tmp_path / 'out'), str(extra)],
                         capture_output=True, text=True)
    if run.returncode and ('not found' in run.stderr or 'No such file' in run.stderr
                           or 'unable to create target' in run.stderr):
        pytest.skip('needs clang with the ARM target and ld.lld')
    assert run.returncode == 0, run.stderr
    for name in ('libEGL.so', 'libGLESv2.so', 'libnvspislave.so'):
        elf = (tmp_path / 'out/lib' / name).read_bytes()
        assert elf[:5] == b'\x7fELF\x01'
        assert struct.unpack_from('<HH', elf, 16) == (3, 40)   # shared object, ARM
        assert name.encode() + b'\0' in elf
