#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (c) 2026 seidnerj
"""Prepare pioneer-gemini boot inputs from a DMH-AP6650BT's own partitions.

Writes, into the output directory:
  kernel.img     a copy of the kernel partition (legacy uImage)
  nand.img       a 256 MiB SPI-NAND data image with one slot of the unit's
                 partitions (see LAYOUT); erased space is 0xff
  mtdparts.txt   the kernel argument that names those partitions

The root file system is repacked with one setting changed: DirectFB's
"gal" module (the Vivante GPU driver) is disabled, because the machine has no
GPU and the module waits for it forever. The input files are never modified.

Needs unsquashfs and mksquashfs with lzo support (squashfs-tools).
The output is for the emulator only and contains firmware: keep it private.
"""
import argparse
import shutil
import subprocess
import sys
import tempfile
from pathlib import Path

KIB = 1024
MIB = 1024 * KIB
NAND_SIZE = 256 * MIB
UIMAGE_MAGIC = bytes.fromhex('27051956')
SQUASHFS_MAGIC = b'hsqs'
ENVIRON_RC = 'init.environ.rc'
DISABLE_GPU = 'disable-module=gal'

# (name, size, which input fills it). The unit's init and services look the
# partitions up by these names. The rest of the chip becomes "userdata".
LAYOUT = (
    ('rootfs.', 5 * MIB, 'rootfs'),
    ('opt.', 768 * KIB, None),
    ('spsdk.', 58112 * KIB, 'spsdk'),
    ('spapp.', 77056 * KIB, 'spapp'),
    ('runtime_cfg', 256 * KIB, 'runtime_cfg'),
    ('vendordata', 256 * KIB, None),
    ('vd_restore', 256 * KIB, None),
    ('nvm', 48 * MIB, None),
)


def mtdparts():
    """Kernel argument for LAYOUT."""
    parts = [f'{size // KIB}k({name})' for name, size, _ in LAYOUT]
    return 'mtdparts=sp_spinand.0:' + ','.join(parts + ['-(userdata)'])


def build_nand(output, inputs):
    """Write the flash image; inputs maps LAYOUT's input names to files."""
    offset = 0
    with open(output, 'wb') as image:
        for name, size, source in LAYOUT:
            data = Path(inputs[source]).read_bytes() if source else b''
            if len(data) > size:
                raise ValueError(f'{inputs[source]}: {len(data)} bytes do not '
                                 f'fit partition {name} ({size} bytes)')
            image.write(data.ljust(size, b'\xff'))
            offset += size
        image.write(b'\xff' * (NAND_SIZE - offset))


def disable_gpu(environ_rc):
    """Add DISABLE_GPU to the DFBARGS setting in the text of init.environ.rc."""
    lines = environ_rc.splitlines(keepends=True)
    found = [i for i, line in enumerate(lines)
             if line.split()[:2] == ['export', 'DFBARGS']]
    if len(found) != 1:
        raise ValueError(f'{ENVIRON_RC}: expected one DFBARGS setting, '
                         f'found {len(found)}')
    line = lines[found[0]].rstrip()
    if DISABLE_GPU not in line:
        lines[found[0]] = f'{line},{DISABLE_GPU}\n'
    return ''.join(lines)


def repack_rootfs(source, output, work):
    """Write a copy of the root file system with the GPU module disabled."""
    tree = Path(work) / 'rootfs'
    subprocess.run(['unsquashfs', '-quiet', '-no-progress', '-d', str(tree),
                    str(source)], check=True)
    environ_rc = tree / ENVIRON_RC
    environ_rc.write_text(disable_gpu(environ_rc.read_text()))
    # The unit's kernel reads lzo squashfs only.
    subprocess.run(['mksquashfs', str(tree), str(output), '-all-root',
                    '-comp', 'lzo', '-noappend', '-quiet', '-no-progress'],
                   check=True)


def check_magic(path, magic, what):
    with open(path, 'rb') as file:
        if file.read(len(magic)) != magic:
            raise ValueError(f'{path}: not a {what}')


def main():
    parser = argparse.ArgumentParser(
        description=__doc__, formatter_class=argparse.RawTextHelpFormatter)
    parser.add_argument('--kernel', type=Path, required=True,
                        help='kernel partition (legacy uImage)')
    parser.add_argument('--rootfs', type=Path, required=True,
                        help='root file system partition (squashfs)')
    parser.add_argument('--spsdk', type=Path, required=True,
                        help='/usr/local partition (squashfs)')
    parser.add_argument('--spapp', type=Path, required=True,
                        help='/application partition (squashfs)')
    parser.add_argument('--runtime-cfg', type=Path, required=True,
                        help='runtime_cfg partition')
    parser.add_argument('--output', type=Path, required=True,
                        help='output directory, must not exist')
    args = parser.parse_args()

    for tool in ('unsquashfs', 'mksquashfs'):
        if not shutil.which(tool):
            sys.exit(f'{tool} not found: install squashfs-tools')
    try:
        check_magic(args.kernel, UIMAGE_MAGIC, 'legacy uImage')
        for path in (args.rootfs, args.spsdk, args.spapp):
            check_magic(path, SQUASHFS_MAGIC, 'squashfs image')
        args.output.mkdir(parents=True)
        with tempfile.TemporaryDirectory(dir=args.output) as work:
            rootfs = Path(work) / 'rootfs.sqfs'
            repack_rootfs(args.rootfs, rootfs, work)
            build_nand(args.output / 'nand.img',
                       {'rootfs': rootfs, 'spsdk': args.spsdk,
                        'spapp': args.spapp, 'runtime_cfg': args.runtime_cfg})
        shutil.copyfile(args.kernel, args.output / 'kernel.img')
        (args.output / 'mtdparts.txt').write_text(mtdparts() + '\n')
    except (OSError, ValueError, subprocess.CalledProcessError) as error:
        sys.exit(f'prepare.py: {error}')
    print(f'wrote {args.output}')


if __name__ == '__main__':
    main()
