#!/bin/sh
# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (c) 2026 seidnerj
# Make a FAT32 SD card image for the mhi2q machine (macOS), for run.sh's extra arguments:
#   -drive if=sd,index=2,format=raw,file=<output image>,snapshot=on
# usage: make_sd_card.sh <source folder> <output image> <size in MiB>
# The card has no partition table (the guest's mcd mounts a whole-disk FAT
# volume, /dev/sda0, at /fs/sda0). QEMU's SD card needs a power-of-two
# size up to 2 GiB, and FAT32 needs at least 64 MiB here.
set -eu
SRC=$1
OUT=$2
MIB=$3

case $MIB in
64|128|256|512|1024|2048) ;;
*) echo "size must be 64, 128, 256, 512, 1024 or 2048 MiB" >&2; exit 1 ;;
esac
[ -d "$SRC" ] || { echo "no folder $SRC" >&2; exit 1; }
[ ! -e "$OUT" ] || { echo "$OUT exists" >&2; exit 1; }

TMP=$(mktemp -d)
trap 'rm -rf "$TMP"' EXIT
hdiutil create -quiet -size "${MIB}m" -fs "MS-DOS FAT32" -volname SDCARD \
    -layout NONE -srcfolder "$SRC" -format UDTO -o "$TMP/card"
SIZE=$(stat -f %z "$TMP/card.cdr")
WANT=$((MIB * 1024 * 1024))
if [ "$SIZE" -gt "$WANT" ]; then
    echo "hdiutil made $SIZE bytes, more than $WANT" >&2
    exit 1
fi
mv "$TMP/card.cdr" "$OUT"
# hdiutil may round down; pad to the exact power of two QEMU wants.
truncate -s "$WANT" "$OUT"
echo "$OUT: $WANT bytes, FAT32, from $SRC"
