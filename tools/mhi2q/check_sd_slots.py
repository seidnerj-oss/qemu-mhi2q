#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (c) 2026 seidnerj
"""Boot mhi2q with an SD card and show, from the host, what the guest read.

usage: check_sd_slots.py <qemu-system-arm> <prepared dir> <card image>
                         <seconds> <out dir>

The prepared dir must come from prepare.py --emu-sd-slots. The card goes
in slot SD2 (SDC3, sdio idx=2) with snapshot=on. The guest console has only a login prompt, so the check is
host side: QEMU traces every SD-bus command and block read, and the
analysis attributes each block read to the SD card or the eMMC by the
protocol of the command that started it. On a FAT32 card it then reports
whether the guest read the boot sector, the root directory (a mount and
a listing) and the data cluster of every root file (a file was opened),
and whether devb-sdmmc crashed. Exit status 0 means every root file's
data was read and no driver crashed.
"""
import re
import struct
import subprocess
import sys
from pathlib import Path

NORMAL = re.compile(r'sdcard_normal_command (\S+)\s+(\S+)/ CMD(\d+) arg 0x([0-9a-f]+)')
APP = re.compile(r'sdcard_app_command (\S+)\s+')
READ = re.compile(r'sdcard_read_block addr 0x([0-9a-f]+) size 0x([0-9a-f]+)')
CRASH = re.compile(r'Process \d+ \(devb-sdmmc[^)]*\) terminated (SIG\w+)')


def fat32_layout(card):
    """Byte ranges of the boot sector, root dir and root files' data."""
    with open(card, 'rb') as f:
        d = f.read(4 * 1024 * 1024)
    bps, spc, res, nfat = struct.unpack_from('<HBHB', d, 11)
    spf = struct.unpack_from('<I', d, 36)[0]
    root = struct.unpack_from('<I', d, 44)[0]
    if d[82:87] != b'FAT32':
        raise SystemExit(f'{card}: not a FAT32 superfloppy')
    data = (res + nfat * spf) * bps
    cluster = spc * bps

    def at(c):
        return data + (c - 2) * cluster
    ranges = {'boot sector': (0, bps), 'root dir': (at(root), cluster)}
    with open(card, 'rb') as f:
        f.seek(at(root))
        rootdir = f.read(cluster)
    for i in range(0, cluster, 32):
        e = rootdir[i:i + 32]
        if not e[0]:
            break
        if e[0] == 0xe5 or e[11] & 0x08 or e[11] == 0x0f:
            continue
        first = struct.unpack_from('<H', e, 20)[0] << 16 | \
            struct.unpack_from('<H', e, 26)[0]
        name = e[:8].decode().strip() + '.' + e[8:11].decode().strip()
        if first:
            ranges['file ' + name] = (at(first), cluster)
    return ranges


def analyze(trace, console, ranges):
    proto = None
    sd_reads = []
    counts = {}
    for line in trace.read_text(errors='replace').splitlines():
        m = NORMAL.search(line) or APP.search(line)
        if m:
            proto = m.group(1)
            counts[proto] = counts.get(proto, 0) + 1
            continue
        m = READ.search(line)
        if m and proto == 'SD':
            sd_reads.append((int(m.group(1), 16), int(m.group(2), 16)))
    print(f'commands per protocol: {counts}')
    print(f'SD block reads: {len(sd_reads)}')
    seen = {}
    for name, (start, size) in ranges.items():
        seen[name] = any(a < start + size and start < a + n
                         for a, n in sd_reads)
        print(f'  {name:24} 0x{start:08x}: {"READ" if seen[name] else "not read"}')
    crashes = CRASH.findall(console.read_text(errors='replace'))
    print(f'devb-sdmmc crashes on the console: {crashes or "none"}')
    files = [k for k in ranges if k.startswith('file ')]
    return bool(files) and all(seen[k] for k in files) and not crashes


def main():
    if len(sys.argv) != 6:
        raise SystemExit(__doc__)
    qemu, prepared, card, seconds, out = sys.argv[1:]
    out = Path(out)
    out.mkdir(parents=True, exist_ok=True)
    ranges = fat32_layout(card)
    trace, console, log = out / 'sd-trace.txt', out / 'console.txt', out / 'qemu.log'
    for p in (trace, console, log):
        p.unlink(missing_ok=True)
    run = Path(__file__).resolve().parent / 'run.sh'
    cmd = ['sh', str(run), qemu, prepared,
           '-drive', f'if=sd,index=2,format=raw,file={card},snapshot=on',
           '-M', 'rpm=on',
           '-trace', 'sdcard_normal_command', '-trace', 'sdcard_app_command',
           '-trace', 'sdcard_read_block', '-D', str(trace)]
    # run.sh puts the console on stdio; capture it in a file.
    with open(console, 'wb') as con, open(log, 'wb') as err:
        proc = subprocess.Popen(cmd, stdin=subprocess.DEVNULL, stdout=con,
                                stderr=err)
        try:
            proc.wait(timeout=float(seconds))
        except subprocess.TimeoutExpired:
            proc.terminate()
            try:
                proc.wait(timeout=20)
            except subprocess.TimeoutExpired:
                proc.kill()
                proc.wait()
    print(f'QEMU exit status {proc.returncode} after up to {seconds} s')
    ok = analyze(trace, console, ranges)
    print('PASS' if ok else 'FAIL')
    return 0 if ok else 1


if __name__ == '__main__':
    sys.exit(main())
