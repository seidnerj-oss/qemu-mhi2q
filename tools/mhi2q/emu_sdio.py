# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (c) 2026 seidnerj
"""Describe SDC1 to the eMMC driver in a generated mhi2q disk (emulator-only).

start_qcore.sh starts devb-sdmmc-rim-msmsdcc with "sdio idx=0", which looks
up a "sdio" device in the syspage hwinfo. The startup in the package adds
no such device (where the unit gets it from is UNVERIFIED), so the driver
finds no controller and nothing under /dev/emmc appears. The driver also
takes the controller on its command line: "hc=" names the host controller
and each "addr=base:size" adds a register window (SDCC, then DML, then BAM)
and each "irq=" an interrupt (SDCC, then BAM; GIC ID = SPI + 32).

The script keeps a line of '#' padding right after the driver call, so the
options are inserted there and the file keeps its size. The IFS checksums
on every level are recomputed. Only generated media are patched.

drop_temp_poll is a separate BYPASS for rpm=on: it turns off the
driver's eMMC temperature poll (see TEMP_POLL).
"""
import struct

SDIO_ARGS = (b',hc=sdcc,addr=0x12400000:0x800,addr=0x12400800:0x800,'
             b'addr=0x12402000:0x8000,irq=136,irq=130')
SCRIPT = 'proc/boot/start_qcore.sh'
ANCHOR = b' sdio idx=0\n'
# With rpm=on the driver's periodic eMMC temperature read goes through
# io_service's /dev/thermalmgr, which waits for a PMIC ADC conversion the
# emulator never completes; every disk request then queues behind it.
TEMP_POLL = b'temp_log_freq=60000'
NO_TEMP_POLL = b'temp_log_freq=0    '


def entries(image, base):
    """Yield (record, record length, name, data offset, size) of files."""
    pos = base + struct.unpack_from('<I', image, base + 16)[0]
    while (length := struct.unpack_from('<H', image, pos)[0]):
        mode = struct.unpack_from('<I', image, pos + 8)[0]
        if mode & 0xf000 == 0x8000:
            start, size = struct.unpack_from('<II', image, pos + 24)
            name = bytes(image[pos + 32:pos + length]).split(b'\0')[0]
            yield pos, length, name.decode(), base + start, size
        pos += length


def find(image, base, name):
    for entry in entries(image, base):
        if entry[2] == name:
            return entry
    raise SystemExit(f'{name} not found in the IFS at 0x{base:x}')


def fix_checksum(image, base):
    """Rewrite an imagefs trailer so its words sum to zero; return it."""
    if image[base:base + 7] != b'imagefs':
        raise SystemExit(f'no imagefs at 0x{base:x}')
    size = struct.unpack_from('<I', image, base + 8)[0]
    struct.pack_into('<I', image, base + size - 4, 0)
    total = sum(struct.unpack_from(f'<{size // 4}I', image, base))
    struct.pack_into('<I', image, base + size - 4, -total & 0xffffffff)
    return image[base + size - 4:base + size]


def add_sdio_args(text, extra):
    """Return start_qcore.sh with extra after "sdio idx=0", same length."""
    if text.count(ANCHOR) != 1:
        raise SystemExit(f'expected one {ANCHOR!r} in {SCRIPT}')
    at = text.index(ANCHOR) + len(ANCHOR) - 1
    pad = text.index(b'#', at)
    run = pad
    while text[run] == ord('#'):
        run += 1
    if text[at:pad].strip() or run - pad <= len(extra):
        raise SystemExit(f'no room after the driver call in {SCRIPT}')
    return (text[:at] + extra + text[at:pad] + text[pad + len(extra):])


def drop_temp_poll(text):
    """Return start_qcore.sh with the driver's temperature poll off."""
    if text.count(TEMP_POLL) != 1:
        raise SystemExit(f'expected one {TEMP_POLL!r} in {SCRIPT}')
    return text.replace(TEMP_POLL, NO_TEMP_POLL)


def patch_script(image, edit):
    """Replace start_qcore.sh in an ifs2 image by edit(text), same length.

    Fix the checksums on every level; return the script's image offset.
    """
    startup = find(image, 0, 'ifs_startup.img')[3]
    core2 = find(image, startup, 'ifs_coreservices2.img')[3]
    checksum = find(image, startup, '.checksum.ifs_coreservices2.img')
    _, _, _, start, size = find(image, core2, SCRIPT)
    text = edit(bytes(image[start:start + size]))
    assert len(text) == size
    image[start:start + size] = text
    image[checksum[3]:checksum[3] + 4] = fix_checksum(image, core2)
    fix_checksum(image, startup)
    fix_checksum(image, 0)
    return start


def patch_ifs2(image, extra=SDIO_ARGS):
    """Patch the ifs2 image in place; return the offset of the change."""
    return patch_script(image, lambda text: add_sdio_args(text, extra))


def patch_disk(disk_path, ifs2_offset, patch):
    """Apply patch(image) to the ifs2 partition; return the disk offset."""
    with open(disk_path, 'r+b') as disk:
        disk.seek(ifs2_offset + 8)
        size = struct.unpack('<I', disk.read(4))[0]
        disk.seek(ifs2_offset)
        image = bytearray(disk.read(size))
        start = patch(image)
        disk.seek(ifs2_offset)
        disk.write(image)
    return ifs2_offset + start
