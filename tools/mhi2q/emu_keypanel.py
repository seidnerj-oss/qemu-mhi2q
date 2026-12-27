# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (c) 2026 seidnerj
"""Install the emulator-only DSIKeyPanel provider (--emu-keypanel).

On the unit, the RCC board serves DSIKeyPanel (the HMI's keys and rotary
encoders) over PCIe, which the emulator does not model. This module puts a
stand-in provider on the guest:

- files on the empty ols partition (stage()): kp/keypanel.so, built by
  keypanel/build.sh, and kp/run.sh, which starts a serial driver for GSBI5
  as /dev/ser3, adds the MMX and RCC link addresses to lo0 and runs the
  provider (LD_PRELOAD into /bin/uname, whose init never returns);
- a startup entry for the service manager (patch_system()): in the
  on_startup_normal "sec 30" fork block of dsistartup.json, a system-call
  command that runs kp/run.sh in the background, after the block's 26 s
  sleep. The system partition is a package image, so the block's comment
  line and sleep line become the sleep line and the entry, with the same
  total length. Before the sleep, the spawn fell in the busiest part of
  startup, timed out, and the service manager reset the system
  (reset_on_timeout in servicemgr.json).

The host sends input with keypanel_input.py through QEMU's third serial
port. The service manager runs on_startup_normal only when it does not wait
for OOC, so this needs --emu-no-rcc.
"""
import shutil
from pathlib import Path

from emu_no_ioc import replace_once

DIR = 'kp'
COMMENT = (b'\t\t\t\t# applications started after main system running'
           b' (sec 30 of startup)')
SLEEP = (b'\t\t\t\t{"cmd" : "sleep","timeout" : 26000,"blocking": true'
         b'\t},')
ENTRY = (b'\t\t\t\t{"cmd":"system-call","commandline":'
         b'"sh /mnt/ols/kp/run.sh &"},'.ljust(len(COMMENT)))
OLD = COMMENT + b'\n' + SLEEP
NEW = SLEEP + b'\n' + ENTRY
RUN_SH = b'''#!/bin/sh
# Emulator-only (--emu-keypanel): start the DSIKeyPanel provider.
# The service manager's output is not the console; log to it (GSBI4).
exec >/dev/ser1 2>&1
# GSBI5 UART as /dev/ser3: the host's input records.
/sbin/devc-sermsm8x60 -E -b115200 -u3 0x16440000 &
# The MMX and RCC ends of the board link, which has no interface here: the
# broker listens on 10.0.0.15, agent 402 (RCC) on 10.0.0.16.
until /usr/sbin/ifconfig lo0 alias 10.0.0.15; do /bin/sleep 1; done
/usr/sbin/ifconfig lo0 alias 10.0.0.16
LD_PRELOAD=/mnt/ols/kp/keypanel.so /bin/uname
'''


def stage(root, library):
    """Copy the provider files into root, the ols partition's source."""
    kp = Path(root) / DIR
    kp.mkdir()
    shutil.copyfile(library, kp / 'keypanel.so')
    (kp / 'run.sh').write_bytes(RUN_SH)


def patch_system(partition):
    """Add the startup entry in place; return its partition offset."""
    data = bytes(partition)
    at = data.find(OLD)
    partition[:] = replace_once(data, OLD, NEW, 'the system partition')
    return at


def patch_disk(disk_path, system_offset, system_size):
    """Add the startup entry to the system partition; return its offset."""
    with open(disk_path, 'r+b') as disk:
        disk.seek(system_offset)
        system = bytearray(disk.read(system_size))
        at = patch_system(system)
        disk.seek(system_offset + at)
        disk.write(NEW)
    return system_offset + at
