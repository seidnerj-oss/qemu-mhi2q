# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (c) 2026 seidnerj
"""Let the mhi2q HMI start without the RCC and OOC (emulator-only BYPASS).

On the unit the service manager waits for OOC to report the startup mode,
and the persistence service stores most partitions on the RCC board. In
the emulator neither answers: the service manager times out without a
startup mode, never starts DSIStartup or persistence, and the HMI aborts
in waitForDSIPersistence. This module patches two files in the system
partition, each edit the same length:

- etc/eso/production/dsistartup.json: do not wait for OOC, and use
  on_startup_normal as the default startup mode (the line it replaces is
  a comment).
- etc/eso/production/persistence.json: rename the local SQLite backend to
  "rcc" (and the RCC backend out of the way), so every partition is stored
  in /mnt/persist/var/fw/persistence.sqlite.

OOC_EDITS is the first half alone (--emu-no-ooc-wait): the service manager
starts without OOC while persistence still uses the RCC backend, for runs
that provide an RCC peer. EDITS is both halves (--emu-no-rcc).

This does not model the RCC; it only routes around it. Each edit must
match exactly once in the partition; QNX6 has no data checksums.
"""
from emu_no_ioc import replace_once

WAIT_COMMENT = (b'# we wait for the OOC startup mode, until the startup is'
                b' performed and the DSIStartup is registered')
OOC_EDITS = [
    (b'"wait_for_ooc" : true,', b'"wait_for_ooc" :false,'),
    (WAIT_COMMENT,
     b'"default_startup_mode" : "on_startup_normal",'.ljust(len(WAIT_COMMENT))),
]
EDITS = OOC_EDITS + [
    (b'"rcc": ["asi.persistence", 1,', b'"zzz": ["asi.persistence", 1,'),
    (b'"database": ["SQLite",', b'"rcc"     : ["SQLite",'),
    (b'"default": "database"', b'"default": "rcc"     '),
]


def patch_system(partition, edits):
    """Apply edits (EDITS or OOC_EDITS) in place; return their offsets."""
    data = bytes(partition)
    offsets = []
    for old, new in edits:
        at = data.find(old)
        data = replace_once(data, old, new, 'the system partition')
        offsets.append(at)
    partition[:] = data
    return offsets


def patch_disk(disk_path, system_offset, system_size, edits):
    """Apply edits to the system partition; return disk offsets."""
    with open(disk_path, 'r+b') as disk:
        disk.seek(system_offset)
        system = bytearray(disk.read(system_size))
        offsets = patch_system(system, edits)
        for at, (_, new) in zip(offsets, edits):
            disk.seek(system_offset + at)
            disk.write(new)
    return [system_offset + at for at in offsets]
