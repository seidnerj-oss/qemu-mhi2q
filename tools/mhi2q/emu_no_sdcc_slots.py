# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (c) 2026 seidnerj
"""Do not start drivers for SDCC slots 2-4 (emulator-only BYPASS).

startup.sh starts devb-sdmmc-rim-msmsdcc for the two SD card slots
("sdio idx=1" and "sdio idx=2", four lines for two board revisions) and
io-sdiorm-mib2-qc for the WLAN SDIO slot (SDCC4, 0x121C0000). The SD slot
drivers crash when their card-detect setup on the PMIC fails, which the
emulator does not model, and leave core files on /mnt/ota. SDCC4 is an empty
slot in the emulator, so the WLAN driver retries commands that time out for
the rest of the boot.

This module replaces each driver name with ':' padded to the same length,
so the line runs the shell no-op with the same arguments. The edits come in
two groups: 'sd' (the two SD slot drivers) and 'wlan' (the WLAN driver).
--emu-no-sdcc-slots applies both; --emu-sd-slots applies only 'wlan' and
starts the SD drivers with emu_sd_slots instead. The eMMC driver (idx=0,
started from start_qcore.sh in IFS2) is not touched.
"""

GROUPS = {
    'sd': [(b'devb-sdmmc-rim-msmsdcc blk', 4)],
    'wlan': [(b'io-sdiorm-mib2-qc -hioport', 2)],
}


def noop(text):
    """The driver call text with its command replaced by ':' and spaces."""
    name, rest = text.split(b' ', 1)
    return b':'.ljust(len(name)) + b' ' + rest


def patch_system(partition, groups):
    """Apply the edits of groups in place; return their partition offsets."""
    if not groups or any(g not in GROUPS for g in groups):
        raise SystemExit(f'groups must be a non-empty subset of '
                         f'{sorted(GROUPS)}, got {groups!r}')
    data = bytes(partition)
    offsets = []
    for group in groups:
        for old, count in GROUPS[group]:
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


def patch_disk(disk_path, system_offset, system_size, groups):
    """Apply the edits of groups to the system partition; return offsets."""
    with open(disk_path, 'r+b') as disk:
        disk.seek(system_offset)
        system = bytearray(disk.read(system_size))
        offsets = patch_system(system, groups)
        disk.seek(system_offset)
        disk.write(system)
    return [system_offset + at for at in offsets]
