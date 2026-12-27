#!/bin/sh
# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (c) 2026 seidnerj
# Boot the mhi2q machine from files made by tools/mhi2q/prepare.py.
# usage: [IOC_SOCKET=<path>] run.sh <qemu-system-arm> <prepared dir> [extra qemu args...]
# The QNX console (GSBI4, /dev/ser1) is on stdio. If <prepared dir>/bct.bin
# exists (proc/boot/mmx2_oem_bct_128gb.bin from IFS2), it is published in
# SMEM as the board configuration table that qcsku reads.
# With IOC_SOCKET set, serial 1 (GSBI3, /dev/ser2, the IOC UART) is a unix
# socket at that path and ioc_standin.py (emulator-only) feeds it IOC status
# frames with clamps S and 15 on; its log goes to stderr. The stand-in exits
# when QEMU closes the socket, and is killed when this script exits.
# PYTHON names the interpreter for it (python3 if unset).
set -eu
QEMU=$1
DIR=$2
shift 2

MACHINE=mhi2q
if [ -e "$DIR/bct.bin" ]; then
    MACHINE="$MACHINE,bct=$DIR/bct.bin"
fi

EXEC=exec
if [ -n "${IOC_SOCKET:-}" ]; then
    if [ -S "$IOC_SOCKET" ]; then
        rm -f "$IOC_SOCKET"
    fi
    "${PYTHON:-python3}" "$(dirname "$0")/ioc_standin.py" "$IOC_SOCKET" >&2 &
    IOC_PID=$!
    trap 'kill "$IOC_PID" 2>/dev/null || true' EXIT
    trap 'exit 130' INT
    trap 'exit 143' TERM
    set -- -serial "unix:$IOC_SOCKET,server=on,wait=off" "$@"
    EXEC=
fi

$EXEC "$QEMU" -M "$MACHINE" -bios "$DIR/ifs.bin" \
    -drive "if=sd,format=raw,file=$DIR/emmc.img,snapshot=on" \
    -display none -serial mon:stdio "$@"
