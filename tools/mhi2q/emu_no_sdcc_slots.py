# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (c) 2026 seidnerj
"""Do not start drivers for SDCC slots 2-4 (emulator-only BYPASS).

startup.sh starts devb-sdmmc-rim-msmsdcc for the two SD card slots
("sdio idx=1" and "sdio idx=2", four lines for two board revisions) and
io-sdiorm-mib2-qc for the WLAN SDIO slot (SDCC4, 0x121C0000). The emulator
models only SDCC1 (the eMMC), so the SD slot drivers die with SIGSEGV
(mapaddr 0, inside a shared library) and leave core files on /mnt/ota, and
the WLAN driver retries commands that time out for the rest of the boot.

This module replaces each driver name with ':' padded to the same length,
so the line runs the shell no-op with the same arguments. The eMMC driver
(idx=0, started from start_qcore.sh in IFS2) is not touched. Without these
drivers there is no SD card and no WLAN, as before; the boot just does not
crash or spin on them.
"""

EDITS = [
    (b'devb-sdmmc-rim-msmsdcc blk', 4),
    (b'io-sdiorm-mib2-qc -hioport', 2),
]


def noop(text):
    """The driver call text with its command replaced by ':' and spaces."""
    name, rest = text.split(b' ', 1)
    return b':'.ljust(len(name)) + b' ' + rest


def patch_system(partition):
    """Apply the edits in place; return their offsets in the partition."""
    data = bytes(partition)
    offsets = []
    for old, count in EDITS:
        if data.count(old) != count:
            raise SystemExit(f'expected {count} of {old!r} in the system '
                             f'partition, found {data.count(old)}')
        at = data.find(old)
        while at >= 0:
            offsets.append(at)
            at = data.find(old, at + 1)
        data = data.replace(old, noop(old))
    partition[:] = data
    return sorted(offsets)


def patch_disk(disk_path, system_offset, system_size):
    """Apply the edits to the system partition; return disk offsets."""
    with open(disk_path, 'r+b') as disk:
        disk.seek(system_offset)
        system = bytearray(disk.read(system_size))
        offsets = patch_system(system)
        disk.seek(system_offset)
        disk.write(system)
    return [system_offset + at for at in offsets]
