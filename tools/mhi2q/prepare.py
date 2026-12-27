#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (c) 2026 seidnerj
"""Prepare mhi2q boot inputs from an unpacked MHI2Q firmware package.

Writes, into the output directory:
  ifs.bin        mifs.mbn without its MBN header, signature and certificates;
                 this is what the boot loader places at 0x80200000 (-bios)
  emmc.img       a GPT disk with every partition QNX startup and the IFS2 boot
                 scripts open by name (see LAYOUT)
  bct.bin        with --bct, a copy of that file for run.sh (SMEM item 12)
  manifest.json  the partition table written and any diagnostic patch

The package itself is never modified.

--emu-edit takes your own edits as a Python file that defines one or both of:

  stage(name, root, argument)
      Called for each file system that is created empty (ols, navdb, ...),
      by partition name. Write the files it should hold under root.
  edit(disk, partitions, argument)
      Called after the built-in edits. disk is the path of emmc.img, and
      partitions maps each name to its (offset, size) in bytes. Edit the
      image in place. What it returns goes into manifest.json.

argument is the text after "=", or None. The module can import the emu_*
modules next to this script.
"""
import argparse
import functools
import importlib.util
import json
import shutil
import struct
import sys
import tempfile
import uuid
import zlib
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent.parent / 'mhi2'))
sys.path.insert(0, str(Path(__file__).resolve().parent))
from emu_map_wait import skip_map_wait  # noqa: E402
import qnx6_image  # noqa: E402
import emu_car_coding  # noqa: E402
import emu_keypanel  # noqa: E402
import emu_no_ioc  # noqa: E402
import emu_no_rcc  # noqa: E402
import emu_no_sdcc_slots  # noqa: E402
import emu_sd_slots  # noqa: E402
import emu_sdio  # noqa: E402

SECTOR = 512
ALIGN = 2048  # 1 MiB in sectors
BASIC_DATA = uuid.UUID('ebd0a0a2-b9e5-4433-87c0-68b6b72699c7')
MBN_HEADER = 40
GPT_ENTRIES = 128
QNX6_BLOCK = 4096

# What fills a partition: a package image, nothing (raw, zeroed), or a new
# empty QNX6 file system of the given size in MiB.
PKG = 'package'
RAW = 'raw'

# GPT order. The unit's /dev/emmc/uda0 indices for the file systems are
# 15..28, 32 and 33 (public listing), so the 14 file systems in the fstab
# take 15..28 and the cinemo key and slc0 partitions take 32 and 33. Which
# name sits at which index inside those ranges, the boot partition order
# before them and the sizes are UNVERIFIED. Names come from QNX startup
# (ifs2, eifs, startup_config, cust_info, splash, bootram, CDT), the boot
# scripts (/dev/emmc/<name>) and the fstab in IFS2.
LAYOUT = [
    ('sbl1', RAW, 1), ('sbl2', RAW, 1), ('sbl3', RAW, 1), ('rpm', RAW, 1),
    ('tz', RAW, 1), ('spare6', RAW, 1),
    ('ifs2', PKG, 'mifs-stage2/{v}/default/ifs2.img'),
    ('eifs', PKG, 'eifs/{v}/default/eifs.mbn'),
    ('startup_config', RAW, 1), ('cust_info', RAW, 1), ('splash', RAW, 1),
    ('bootram', RAW, 1), ('CDT', RAW, 1), ('spare14', RAW, 1),
    # 15..28: /mnt file systems from the IFS2 fstab
    ('system', PKG, 'efs-sys/{v}/default/system.img'),
    ('persist', PKG, 'efs-pers/{v}/default/persist.img'),
    ('app', PKG, 'app/{v}/default/app.img'),
    ('boardbook', 16), ('speech', 16), ('gracenotedb', 16),
    ('mmebackup', 16), ('icab', 16), ('adb', 16), ('gecache', 16),
    # ota holds core dumps and error logs; at 64 MiB it filled up during
    # one HMI boot. The unit's size is UNVERIFIED.
    ('ols', 16), ('navdb', 16), ('media', 16), ('ota', 512),
    ('spare29', RAW, 1), ('spare30', RAW, 1), ('spare31', RAW, 1),
    ('key', 4), ('slc0', 16),
]


def strip_mbn(mbn):
    """Return the loadable image: MBN code without signature and certs."""
    (image_id, _, _, dest, image_size, code_size, _, sig_size, _,
     cert_size) = struct.unpack('<10I', mbn[:MBN_HEADER])
    if code_size + sig_size + cert_size != image_size:
        raise SystemExit('unexpected MBN header in mifs.mbn')
    print(f'mifs.mbn: image id {image_id}, load 0x{dest:08x}, '
          f'{code_size} bytes of code')
    return mbn[MBN_HEADER:MBN_HEADER + code_size]


def empty_qnx6(path, mib, fill):
    """Write a writable QNX6 file system of mib MiB to path.

    It is empty unless fill is a function, which is called with the
    source directory to add files to it.

    The builder records no free inodes unless INODE_SLACK is set (as
    prepare_speech does), and the guest then fails every mkdir with
    ENOSPC; reserve 64 inodes per MiB.
    """
    saved = qnx6_image.INODE_SLACK
    qnx6_image.INODE_SLACK = mib * 64
    try:
        with tempfile.TemporaryDirectory() as root:
            if fill:
                fill(root)
            qnx6_image.build(root, str(path), 16,
                             mib * 1024 * 1024 // QNX6_BLOCK)
    finally:
        qnx6_image.INODE_SLACK = saved


def resolve(layout, mmx, variant, work, fills):
    """Turn LAYOUT into (name, source path or None, size in bytes).

    fills maps an empty file system's name to a function that adds files
    to it (see empty_qnx6).
    """
    parts = []
    for entry in layout:
        name = entry[0]
        if len(entry) == 2:
            src = work / f'{name}.qnx6'
            empty_qnx6(src, entry[1], fills.get(name))
            parts.append((name, src, src.stat().st_size))
        elif entry[1] == PKG:
            src = mmx / entry[2].format(v=variant)
            parts.append((name, src, src.stat().st_size))
        else:
            parts.append((name, None, entry[2] * 1024 * 1024))
    return parts


def gpt_header(cur, alt, last_usable, disk, entries_lba, entries_crc):
    h = struct.pack('<8sIIIIQQQQ16sQIII', b'EFI PART', 0x10000, 92, 0, 0,
                    cur, alt, 34, last_usable, disk.bytes_le, entries_lba,
                    GPT_ENTRIES, 128, entries_crc)
    h = h[:16] + struct.pack('<I', zlib.crc32(h)) + h[20:]
    return h.ljust(SECTOR, b'\0')


def write_gpt_disk(path, size_mib, parts):
    """Write the disk; return [(index, name, first lba, last lba, bytes)]."""
    total = size_mib * 1024 * 1024 // SECTOR
    lba = ALIGN
    layout = []
    for index, (name, src, size) in enumerate(parts, 1):
        count = max(ALIGN, -(-size // (SECTOR * ALIGN)) * ALIGN)
        layout.append((index, name, lba, lba + count - 1, src, size))
        lba += count
    last_usable = total - 34
    if lba - 1 > last_usable:
        raise SystemExit(f'disk too small: need --emmc-mib '
                         f'{-(-(lba + 34) * SECTOR // (1 << 20))}')
    if len(layout) > GPT_ENTRIES:
        raise SystemExit('too many partitions')

    entries = b''.join(
        struct.pack('<16s16sQQQ72s', BASIC_DATA.bytes_le,
                    uuid.uuid4().bytes_le, first, last, 0,
                    name.encode('utf-16le'))
        for _, name, first, last, _, _ in layout).ljust(GPT_ENTRIES * 128,
                                                        b'\0')
    crc = zlib.crc32(entries)
    disk = uuid.uuid4()

    with open(path, 'wb') as f:
        f.truncate(total * SECTOR)
        mbr = bytearray(SECTOR)
        mbr[446:462] = struct.pack('<BBBBBBBBII', 0, 0, 2, 0, 0xee, 0xff,
                                   0xff, 0xff, 1, min(total - 1, 0xffffffff))
        mbr[510:512] = b'\x55\xaa'
        f.write(mbr)
        f.write(gpt_header(1, total - 1, last_usable, disk, 2, crc))
        f.write(entries)
        f.seek((total - 33) * SECTOR)
        f.write(entries)
        f.write(gpt_header(total - 1, 1, last_usable, disk, total - 33, crc))
        for index, name, first, last, src, size in layout:
            if src:
                f.seek(first * SECTOR)
                with src.open('rb') as data:
                    shutil.copyfileobj(data, f, 8 * 1024 * 1024)
            print(f'{index:2} {name:16} sectors {first:8}-{last:8} '
                  f'{size:10} bytes')
    return [(i, n, first, last, size)
            for i, n, first, last, _, size in layout]


def load_edit(spec):
    """Load MODULE[=ARGUMENT]; return (path, module, argument)."""
    path, equals, argument = spec.partition('=')
    found = importlib.util.spec_from_file_location(Path(path).stem, path)
    if not found or not Path(path).is_file():
        raise SystemExit(f'--emu-edit: {path} is not a Python file')
    module = importlib.util.module_from_spec(found)
    found.loader.exec_module(module)
    if not hasattr(module, 'stage') and not hasattr(module, 'edit'):
        raise SystemExit(f'--emu-edit: {path} defines neither stage() nor '
                         'edit()')
    return path, module, argument if equals else None


def edit_fills(edits, keypanel):
    """Return resolve()'s fills: the key panel's files, then each stage()."""
    def fill(name, root):
        if name == 'ols' and keypanel:
            emu_keypanel.stage(root, keypanel)
        for _, module, argument in edits:
            if hasattr(module, 'stage'):
                module.stage(name, Path(root), argument)
    return {entry[0]: functools.partial(fill, entry[0])
            for entry in LAYOUT if len(entry) == 2}


def run_edits(edits, disk, table):
    """Call each edit(); return the manifest's list of edits."""
    partitions = {name: (first * SECTOR, (last - first + 1) * SECTOR)
                  for _, name, first, last, _ in table}
    done = []
    for path, module, argument in edits:
        result = (module.edit(disk, partitions, argument)
                  if hasattr(module, 'edit') else None)
        print(f'--emu-edit: {path}: {result}')
        done.append({'module': path, 'argument': argument, 'result': result})
    return done


def main():
    ap = argparse.ArgumentParser(description=__doc__,
                                 formatter_class=argparse.RawTextHelpFormatter)
    ap.add_argument('package', type=Path,
                    help='unpacked package directory (contains MMX2QC/)')
    ap.add_argument('output', type=Path, help='output directory')
    ap.add_argument('--variant', required=True,
                    help='hardware variant directory in the package, e.g. 10')
    ap.add_argument('--emmc-mib', type=int, required=True,
                    help='eMMC image size in MiB (the app image alone is '
                         'about 1 GiB)')
    ap.add_argument('--bct', type=Path,
                    help='board configuration table to copy to bct.bin, '
                         'e.g. proc/boot/mmx2_oem_bct_128gb.bin from IFS2')
    ap.add_argument('--emu-skip-map-wait', action='store_true',
                    help='DIAGNOSTIC, emulator-only: patch the app partition '
                         'of the generated eMMC so the HMI does not wait 20 s '
                         'per startup retry for a map database that is not '
                         'installed (WAIT_FOR_MAP_AVAILABLE 20000 -> 00001). '
                         'Never use for a device.')
    ap.add_argument('--emu-sdio-args', action='store_true',
                    help='emulator-only: add the SDC1 controller (registers, '
                         'DML, BAM, IRQs) to the eMMC driver call in '
                         'start_qcore.sh of the generated eMMC. Without it '
                         'the driver finds no controller and nothing mounts. '
                         'Never use for a device.')
    ap.add_argument('--emu-no-ioc', action='store_true',
                    help='emulator-only BYPASS for the missing IOC: skip '
                         'the blocking debug mount listing in '
                         'start_qcore.sh and set RUN_MODE=normal in '
                         'startup.sh instead of reading /dev/ooc/startup, '
                         'so boot.sh runs and the broker starts. Never use '
                         'for a device.')
    ap.add_argument('--emu-no-emmc-temp', action='store_true',
                    help='emulator-only BYPASS for rpm=on: set the eMMC '
                         'driver\'s temp_log_freq to 0 in start_qcore.sh. '
                         'Its temperature read waits on a PMIC ADC the '
                         'emulator does not convert, which stalls every '
                         'disk request. Never use for a device.')
    ap.add_argument('--emu-no-rcc', action='store_true',
                    help='emulator-only BYPASS for the missing RCC and OOC: '
                         'the service manager uses on_startup_normal without '
                         'waiting for OOC, and persistence keeps every '
                         'partition in its local SQLite file, so '
                         'DSIPersistence registers and the HMI starts. '
                         'Never use for a device.')
    ap.add_argument('--emu-no-ooc-wait', action='store_true',
                    help='emulator-only BYPASS for the missing OOC alone: '
                         'the service manager uses on_startup_normal without '
                         'waiting for OOC, and persistence keeps its RCC '
                         'backend (for runs with an RCC peer such as '
                         'tools/mhi2/rcc_peer.py). Part of --emu-no-rcc. '
                         'Never use for a device.')
    ap.add_argument('--emu-car-coding', action='store_true',
                    help='emulator-only BYPASS for the missing car coding: '
                         'lsd.sh stores an A4 B9 Limousine coding in '
                         'persistence '
                         '(DIAG_COD) before starting the HMI, so '
                         'CarCodingHelper finds a known car type. Needs '
                         'persistence running (--emu-no-rcc). Never use for '
                         'a device.')
    ap.add_argument('--emu-no-sdcc-slots', action='store_true',
                    help='emulator-only BYPASS: do not start the drivers '
                         'for SDCC slots 2-4 (two SD card slots and WLAN '
                         'SDIO), which the emulator does not model; they '
                         'crash or retry timed-out commands. The eMMC '
                         'driver is untouched. Never use for a device.')
    ap.add_argument('--emu-sd-slots', action='store_true',
                    help='emulator-only: start the two SD card slot drivers '
                         'without their PMIC card-detect and write-protect '
                         'pins, so a card in slot SD2 (-drive if=sd,index=2) '
                         'mounts. Slot SD1 does not work yet. The WLAN SDIO '
                         'driver stays off as with --emu-no-sdcc-slots. '
                         'Never use for a device.')
    ap.add_argument('--emu-keypanel', type=Path, metavar='LIBRARY',
                    help='emulator-only: install a DSIKeyPanel provider in '
                         'place of the RCC board\'s, so keypanel_input.py '
                         'can send keys and rotary input through the third '
                         'serial port (GSBI5). LIBRARY is keypanel.so from '
                         'keypanel/build.sh; it goes on the ols partition '
                         'and the service manager starts it. Needs '
                         '--emu-no-rcc. Never use for a device.')
    ap.add_argument('--emu-edit', action='append', default=[],
                    metavar='MODULE[=ARGUMENT]',
                    help='emulator-only: apply your own edits from a Python '
                         'file (see above). Repeat it for more; they run in '
                         'this order. Never use for a device.')
    args = ap.parse_args()
    edits = [load_edit(spec) for spec in args.emu_edit]
    if args.emu_no_ooc_wait and args.emu_no_rcc:
        raise SystemExit('--emu-no-rcc already includes --emu-no-ooc-wait')
    if args.emu_sd_slots and args.emu_no_sdcc_slots:
        raise SystemExit('--emu-sd-slots and --emu-no-sdcc-slots both set '
                         'the SD slot drivers; pick one')
    if args.emu_keypanel and not args.emu_no_rcc:
        raise SystemExit('--emu-keypanel needs --emu-no-rcc')
    if args.emmc_mib <= 0 or args.emmc_mib & (args.emmc_mib - 1):
        raise SystemExit('--emmc-mib must be a power of two (QEMU eMMC)')

    mmx = args.package / 'MMX2QC'
    mifs = mmx / 'mifs-stage1' / args.variant / 'default' / 'mifs.mbn'
    args.output.mkdir(parents=True, exist_ok=True)
    (args.output / 'ifs.bin').write_bytes(strip_mbn(mifs.read_bytes()))

    disk = args.output / 'emmc.img'
    with tempfile.TemporaryDirectory() as work:
        parts = resolve(LAYOUT, mmx, args.variant, Path(work),
                        edit_fills(edits, args.emu_keypanel))
        table = write_gpt_disk(disk, args.emmc_mib, parts)

    map_wait = None
    if args.emu_skip_map_wait:
        app = dict((n, (first, src)) for (n, src, _), (_, _, first, _, _)
                   in zip(parts, table))['app']
        map_wait = skip_map_wait(app[1], disk, app[0] * SECTOR)
        print(f'--emu-skip-map-wait: patched disk offset 0x{map_wait:x}')

    sdio = None
    if args.emu_sdio_args:
        ifs2 = next(first for _, n, first, _, _ in table if n == 'ifs2')
        sdio = emu_sdio.patch_disk(disk, ifs2 * SECTOR, emu_sdio.patch_ifs2)
        print(f'--emu-sdio-args: patched disk offset 0x{sdio:x}')

    no_ioc = None
    if args.emu_no_ioc:
        layout = {n: (first, last) for _, n, first, last, _ in table}
        system = layout['system']
        no_ioc = emu_no_ioc.patch_disk(
            disk, layout['ifs2'][0] * SECTOR, system[0] * SECTOR,
            (system[1] - system[0] + 1) * SECTOR)
        print('--emu-no-ioc: patched disk offsets ' +
              ', '.join(f'0x{o:x}' for o in no_ioc))

    no_temp = None
    if args.emu_no_emmc_temp:
        ifs2 = next(first for _, n, first, _, _ in table if n == 'ifs2')
        no_temp = emu_sdio.patch_disk(
            disk, ifs2 * SECTOR,
            lambda image: emu_sdio.patch_script(image, emu_sdio.drop_temp_poll))
        print(f'--emu-no-emmc-temp: patched disk offset 0x{no_temp:x}')

    no_rcc = None
    no_ooc = None
    if args.emu_no_rcc or args.emu_no_ooc_wait:
        system = next((first, last) for _, n, first, last, _ in table
                      if n == 'system')
        flag = '--emu-no-rcc' if args.emu_no_rcc else '--emu-no-ooc-wait'
        patched = emu_no_rcc.patch_disk(
            disk, system[0] * SECTOR, (system[1] - system[0] + 1) * SECTOR,
            emu_no_rcc.EDITS if args.emu_no_rcc else emu_no_rcc.OOC_EDITS)
        if args.emu_no_rcc:
            no_rcc = patched
        else:
            no_ooc = patched
        print(f'{flag}: patched disk offsets ' +
              ', '.join(f'0x{o:x}' for o in patched))

    car_coding = None
    if args.emu_car_coding:
        app = next((first, last) for _, n, first, last, _ in table
                   if n == 'app')
        car_coding = emu_car_coding.patch_disk(
            disk, app[0] * SECTOR, (app[1] - app[0] + 1) * SECTOR)
        print(f'--emu-car-coding: patched disk offset 0x{car_coding:x}')

    no_sdcc = None
    if args.emu_no_sdcc_slots:
        system = next((first, last) for _, n, first, last, _ in table
                      if n == 'system')
        no_sdcc = emu_no_sdcc_slots.patch_disk(
            disk, system[0] * SECTOR, (system[1] - system[0] + 1) * SECTOR,
            ('sd', 'wlan'))
        print('--emu-no-sdcc-slots: patched disk offsets ' +
              ', '.join(f'0x{o:x}' for o in no_sdcc))

    sd_slots = None
    if args.emu_sd_slots:
        system = next((first, last) for _, n, first, last, _ in table
                      if n == 'system')
        start, size = system[0] * SECTOR, (system[1] - system[0] + 1) * SECTOR
        sd_slots = (emu_sd_slots.patch_disk(disk, start, size) +
                    emu_no_sdcc_slots.patch_disk(disk, start, size, ('wlan',)))
        print('--emu-sd-slots: patched disk offsets ' +
              ', '.join(f'0x{o:x}' for o in sd_slots))

    keypanel = None
    if args.emu_keypanel:
        system = next((first, last) for _, n, first, last, _ in table
                      if n == 'system')
        keypanel = emu_keypanel.patch_disk(
            disk, system[0] * SECTOR, (system[1] - system[0] + 1) * SECTOR)
        print(f'--emu-keypanel: provider on ols, startup entry at disk '
              f'offset 0x{keypanel:x}')

    edited = run_edits(edits, disk, table)

    if args.bct:
        shutil.copyfile(args.bct, args.output / 'bct.bin')

    manifest = {
        'package': str(args.package), 'variant': args.variant,
        'partitions': [{'index': i, 'name': n, 'first_lba': first,
                        'last_lba': last, 'bytes': size}
                       for i, n, first, last, size in table],
        'bct': str(args.bct) if args.bct else None,
        'emulator_only': True,
        'diagnostic_emu_skip_map_wait': map_wait,
        'emu_sdio_args': (emu_sdio.SDIO_ARGS.decode() if sdio is not None
                          else None),
        'emu_no_ioc_bypass': no_ioc is not None,
        'emu_no_emmc_temp_bypass': no_temp is not None,
        'emu_no_rcc_bypass': no_rcc is not None,
        'emu_no_ooc_wait_bypass': no_ooc is not None,
        'emu_car_coding': (emu_car_coding.CODING.hex() if car_coding is not None
                           else None),
        'emu_no_sdcc_slots_bypass': no_sdcc is not None,
        'emu_sd_slots': sd_slots is not None,
        'emu_keypanel': (str(args.emu_keypanel) if keypanel is not None
                         else None),
        'emu_edits': edited,
    }
    (args.output / 'manifest.json').write_text(
        json.dumps(manifest, indent=2) + '\n')


if __name__ == '__main__':
    main()
