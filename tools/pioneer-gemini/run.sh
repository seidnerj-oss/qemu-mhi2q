#!/bin/sh
# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (c) 2026 seidnerj
# Boot the pioneer-gemini machine from files made by
# tools/pioneer-gemini/prepare.py.
# usage: run.sh [options] <qemu-system-arm> <prepared dir> [extra qemu args...]
#   --console-sock <path>  serve UART0 on a Unix socket, so that a host program
#                          can use the console; its output still goes to stdout
#   --mcu-sock <path>      serve UART1 (the link to the unit's MCU) on a Unix
#                          socket
#   --append <args>        more kernel command line arguments (repeatable)
# The kernel's log (UART0) and QEMU's monitor are on stdio. The next -serial
# options are UART1 (unless --mcu-sock is given), UART2 and UART3. QEMU is the
# server on both sockets and does not wait for a client. Nothing is written to
# the prepared files.
set -eu
usage() {
    echo "usage: $0 [--console-sock <path>] [--mcu-sock <path>]" \
         "[--append <kernel args>] <qemu-system-arm> <prepared dir>" \
         "[extra qemu args...]" >&2
    exit 2
}

APPEND=
CONSOLE_SOCK=
MCU_SOCK=
while [ $# -ge 2 ]; do
    case $1 in
    --console-sock) CONSOLE_SOCK=$2 ;;
    --mcu-sock) MCU_SOCK=$2 ;;
    --append) APPEND="$APPEND $2" ;;
    -*) usage ;;
    *) break ;;
    esac
    shift 2
done
[ $# -ge 2 ] || usage
QEMU=$1
DIR=$2
shift 2

# The kernel has no high memory support and uses the first 696 MiB
# (vmalloc=320M). res_chunkmem is the vendor's chunk memory, 64 MiB at the top
# of that; res_fb0 is the framebuffer, above it. Both places are UNVERIFIED.
# The RTOS stand-in hands out buffers from 0x30000000 to 0x32002000, so the
# machine needs 1 GiB. log_buf_len keeps the messages printed before the
# console driver starts.
CMDLINE="console=ttyS0,115200 init=/init mem=1024M@0x00 vmalloc=320M"
CMDLINE="$CMDLINE log_buf_len=1M res_chunkmem=0x4000000@0x27800000"
CMDLINE="$CMDLINE res_fb0=0x500000@0x2c000000"
CMDLINE="$CMDLINE root=/dev/mtdblock0 rootfstype=squashfs ro"
CMDLINE="$CMDLINE $(cat "$DIR/mtdparts.txt")$APPEND"

# The order of the -serial options is the order of the UARTs.
if [ -n "$MCU_SOCK" ]; then
    set -- -chardev "socket,id=mcu0,path=$MCU_SOCK,server=on,wait=off" \
        -serial chardev:mcu0 "$@"
fi
if [ -n "$CONSOLE_SOCK" ]; then
    CONSOLE="socket,id=con0,path=$CONSOLE_SOCK,server=on,wait=off"
    set -- -chardev "$CONSOLE,logfile=/dev/stdout,logappend=on" \
        -serial chardev:con0 -monitor stdio "$@"
else
    set -- -serial mon:stdio "$@"
fi

exec "$QEMU" -M pioneer-gemini,rtos-handshake=on -m 1024M \
    -kernel "$DIR/kernel.img" -append "$CMDLINE" \
    -drive "if=mtd,format=raw,readonly=on,file=$DIR/nand.img" \
    -display none "$@"
