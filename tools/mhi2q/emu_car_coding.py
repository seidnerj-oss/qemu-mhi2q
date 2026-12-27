# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (c) 2026 seidnerj
"""Give the mhi2q HMI a car coding (emulator-only BYPASS).

The HMI reads the 25-byte car coding from persistence partition 28180695
(DIAG_COD), key 1. On a unit diagnostics writes it; in the emulator it is
never written, the HMI falls back to an all-zero coding, and
CarCodingHelper.calculateCarType throws "UNKNOWN CAR TYPE". This module
replaces a comment line in the app partition's hmi/lsd/lsd.sh with a call
to the firmware's own dumb_persistence_writer, which stores a coding
before j9 starts. The edit keeps the line's length; QNX6 has no data
checksums.

The loop retries until the persistence service accepts the write, so it
also holds the HMI back until persistence is up (the HMI would abort in
waitForDSIPersistence without it anyway).

The coding is the firmware's own default (CodingReader.readCarCodingData)
with byte 1 = 0x94 (car class 4, generation 9) and byte 2 = 0x01 (derivate
1): car type 30 in CarCodingHelper.calculateCarTypeImpl, an A4 B9
Limousine (sedan). KzbMappingHelper maps type 30 to the AU491 assets
(CARMENU_AU491.kzb, MAINWIZARD_AU491.kzb and the rest, all in the app
partition). Derivate 2 (type 31) maps to AU492, the A4 Avant.
"""
from emu_no_ioc import replace_once

PARTITION = 28180695
KEY = 1
CODING = bytes([0, 0x94, 0x01, 0, 0, 0, 0, 0, 48, 0, 0, 0, 0, 0, 0, 0,
                15, 0, 0, 0, 0, 32, 0, 0, 6])
WRITER = b'/mnt/app/eso/bin/dumb_persistence_writer'
COMMENT = (b'# needed for -Xmn<size>:Sets the initial and maximum size of the'
           b' new (nursery) heap to the specified value when using'
           b' -Xgcpolicy:gencon')
COMMAND = (b'until ' + WRITER + b' %d %d %s;do sleep 1;done'
           % (PARTITION, KEY, CODING.hex().encode()))
EDIT = (COMMENT, COMMAND.ljust(len(COMMENT)))


def patch_app(partition):
    """Apply the edit in place; return its offset in the partition."""
    data = bytes(partition)
    at = data.find(EDIT[0])
    partition[:] = replace_once(data, *EDIT, 'the app partition')
    return at


def patch_disk(disk_path, app_offset, app_size):
    """Apply the edit to the app partition; return its disk offset."""
    with open(disk_path, 'r+b') as disk:
        disk.seek(app_offset)
        app = bytearray(disk.read(app_size))
        at = patch_app(app)
        disk.seek(app_offset + at)
        disk.write(EDIT[1])
    return app_offset + at
