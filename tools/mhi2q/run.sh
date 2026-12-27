#!/bin/sh
# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (c) 2026 seidnerj
# Boot the mhi2q machine from files made by tools/mhi2q/prepare.py.
# usage: run.sh <qemu-system-arm> <prepared dir> [extra qemu args...]
# The QNX console (GSBI4, /dev/ser1) is on stdio. If <prepared dir>/bct.bin
# exists (proc/boot/mmx2_oem_bct_128gb.bin from IFS2), it is published in
# SMEM as the board configuration table that qcsku reads.
set -eu
QEMU=$1
DIR=$2
shift 2

MACHINE=mhi2q
if [ -e "$DIR/bct.bin" ]; then
    MACHINE="$MACHINE,bct=$DIR/bct.bin"
fi

exec "$QEMU" -M "$MACHINE" -bios "$DIR/ifs.bin" \
    -drive "if=sd,format=raw,file=$DIR/emmc.img,snapshot=on" \
    -display none -serial mon:stdio "$@"
