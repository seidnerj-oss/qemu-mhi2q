# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (c) 2026 seidnerj
"""Let the mhi2q boot continue without an IOC (emulator-only BYPASS).

On the unit, OOC learns the run mode from the IOC and publishes it as
/dev/ooc/startup. The emulator has no IOC, which deadlocks the boot:
startup.sh reads /dev/ooc/startup before it starts the broker, and OOC's
firmware library (its "COMM agent") needs that broker. This module
patches two generated-media files, each edit the same length:

- proc/boot/start_qcore.sh in the ifs2 partition: the debug "mount" listing
  after the file systems are mounted (marked "TODO eso: remove") blocks
  forever, so boot.sh never runs; it becomes a no-op.
- etc/boot/startup.sh in the system partition: the run mode is set to
  "normal" in place of reading /dev/ooc/startup.

This does not model the IOC; it only routes around it. Each edit must
match exactly once. The IFS checksums are recomputed; the QNX6 system
partition has no data checksums.
"""
import emu_sdio

MOUNT_LISTING = b'echo "mounted devices:"\n    mount\n'
MOUNT_SKIPPED = b'echo "mounted devices:"\n    :    \n'
RUN_MODE_READ = b'read RUN_MODE < /dev/ooc/startup'
RUN_MODE_SET = b'RUN_MODE=normal  # emu: no IOC  '


def replace_once(data, old, new, what):
    """Return data with old replaced by new (same length, exactly once)."""
    assert len(old) == len(new)
    if data.count(old) != 1:
        raise SystemExit(f'expected exactly one {old!r} in {what}')
    return data.replace(old, new)


def patch_ifs2(image):
    """Make the mount listing a no-op; return the script's image offset."""
    return emu_sdio.patch_script(
        image, lambda text: replace_once(text, MOUNT_LISTING, MOUNT_SKIPPED,
                                         emu_sdio.SCRIPT))


def patch_system(partition):
    """Set RUN_MODE in startup.sh; return the offset in the partition."""
    patched = replace_once(bytes(partition), RUN_MODE_READ, RUN_MODE_SET,
                           'the system partition')
    at = bytes(partition).index(RUN_MODE_READ)
    partition[:] = patched
    return at


def patch_disk(disk_path, ifs2_offset, system_offset, system_size):
    """Apply both edits; return their disk offsets."""
    script = emu_sdio.patch_disk(disk_path, ifs2_offset, patch_ifs2)
    with open(disk_path, 'r+b') as disk:
        disk.seek(system_offset)
        system = bytearray(disk.read(system_size))
        at = patch_system(system)
        disk.seek(system_offset + at)
        disk.write(RUN_MODE_SET)
    return script, system_offset + at
