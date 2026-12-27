#!/bin/sh
# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (c) 2026 seidnerj
# Boot the mhi2-au491 machine from files made by tools/au491/prepare.py, with
# the guest libraries made by tools/au491/build_guest.sh.
# usage: run.sh <qemu-system-arm> <prepared dir> <guest dir> [extra qemu args...]
# The guest's boot log and QEMU's monitor are on stdio. Nothing is written to the
# prepared files. To see the displays, run it under the GL host renderer:
#   MHI2_GL_WINDOW=1440x540 MHI2_SHADER_CACHE=<shader cache> \
#       python3 tools/mhi2q/gl/with_glhost.py <mhi2-glhost> /tmp/au491-gl \
#       frame.ppm glhost.log -- tools/au491/run.sh ...
# and use the monitor command "screendump <file>.ppm".
set -eu
QEMU=$1
DIR=$2
GUEST=$3
shift 3

exec "$QEMU" -M "mhi2-au491,guest-files=$GUEST" -bios "$DIR/stage1.bin" \
    -drive "if=pflash,format=raw,file=$DIR/nor.img,snapshot=on" \
    -drive "if=sd,index=0,format=raw,file=$DIR/emmc.img,snapshot=on" \
    -display none -serial mon:stdio "$@"
