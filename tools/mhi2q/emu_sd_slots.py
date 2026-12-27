# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (c) 2026 seidnerj
"""Start the SD card slot drivers without PMIC card detect (emulator-only).

startup.sh starts devb-sdmmc-rim-msmsdcc once per SD slot, e.g.

    ... sdio idx=1,bs=cd=p26:en=35:wp=p20:maxclk=43300000,timing=hs

cd and wp name PM8921 PMIC GPIOs and en an MSM GPIO. The emulator does not
model the PMIC GPIO and interrupt blocks, so the driver's card-detect setup
fails and the driver crashes. This module rewrites each of the four driver
calls (two per board revision) to

    ... sdio idx=1,hc=sdcc,bs=maxclk=43300000,timing=hs

padded with spaces to the same length:

- without cd the driver installs no card-detect callback, logs
  "bs_cd_thread failure (using polled mode)" and polls the card instead;
- without wp it never touches the PMIC library;
- without en it skips the MSM GPIO slot power switch, whose failure would
  fail the board setup;
- hc=sdcc names the host controller; the driver's own table then supplies
  the SDCC2/SDCC3 addresses and interrupts for idx 1 and 2, as it does for
  the eMMC.

A card in slot SD2 (idx=2) works. Slot SD1 (idx=1) does not: its driver
waits for a card insertion that only the PMIC would report.

Only generated media are patched. Pair with the 'wlan' group of
emu_no_sdcc_slots, which keeps the WLAN SDIO driver from starting.
"""
import re

LINE = re.compile(rb'sdio idx=([12]),bs=cd=p\d+:en=\d+:wp=p\d+:'
                  rb'(maxclk=\d+(?:,timing=hs)?)\n')
EXPECTED = 4


def rewrite(match):
    """The driver options without GPIO pins, same length."""
    new = b'sdio idx=%s,hc=sdcc,bs=%s' % (match.group(1), match.group(2))
    old = match.group(0)
    if len(new) + 1 > len(old):
        raise SystemExit(f'no room to rewrite {old!r}')
    return new.ljust(len(old) - 1) + b'\n'


def patch_system(partition):
    """Rewrite the SD driver calls in place; return their offsets."""
    data = bytes(partition)
    matches = list(LINE.finditer(data))
    if len(matches) != EXPECTED:
        raise SystemExit(f'expected {EXPECTED} SD slot driver calls in the '
                         f'system partition, found {len(matches)}')
    out = LINE.sub(rewrite, data)
    assert len(out) == len(data)
    partition[:] = out
    return [m.start() for m in matches]


def patch_disk(disk_path, system_offset, system_size):
    """Rewrite the SD driver calls in the system partition; return offsets."""
    with open(disk_path, 'r+b') as disk:
        disk.seek(system_offset)
        system = bytearray(disk.read(system_size))
        offsets = patch_system(system)
        disk.seek(system_offset)
        disk.write(system)
    return [system_offset + at for at in offsets]
