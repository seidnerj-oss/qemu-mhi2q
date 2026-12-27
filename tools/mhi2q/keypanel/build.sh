#!/bin/sh
# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (c) 2026 seidnerj
# Build the guest DSIKeyPanel provider for --emu-keypanel.
# usage: build.sh <output dir>   (writes <output dir>/keypanel.so)
#
# Needs clang and ld.lld. The library imports socket calls from the guest's
# libsocket.so.3; a stub with that soname gives it the DT_NEEDED entry, so
# no firmware file is needed to build. Thumb and -Oz keep it small.
set -eu
OUT=$1
SRC=$(cd "$(dirname "$0")" && pwd)
mkdir -p "$OUT"
CFLAGS="--target=armv7a-none-eabi -mfloat-abi=soft -mthumb -fPIC
        -ffreestanding -fno-builtin -fno-stack-protector -Oz"

printf 'void socket(void){}\nvoid connect(void){}\nvoid bind(void){}\nvoid listen(void){}\nvoid accept(void){}\n' \
    >"$OUT/libsocket-stub.c"
# shellcheck disable=SC2086
clang $CFLAGS -c "$OUT/libsocket-stub.c" -o "$OUT/libsocket-stub.o"
ld.lld -shared -soname libsocket.so.3 -o "$OUT/libsocket.so.3" \
    "$OUT/libsocket-stub.o"

# shellcheck disable=SC2086
clang $CFLAGS -Wall -c "$SRC/keypanel.c" -o "$OUT/keypanel.o"
ld.lld -shared -s --hash-style=sysv -z noexecstack -init kp_init \
    -o "$OUT/keypanel.so" "$OUT/keypanel.o" "$OUT/libsocket.so.3"
rm -f "$OUT/libsocket-stub.c" "$OUT/libsocket-stub.o" "$OUT/keypanel.o" \
    "$OUT/libsocket.so.3"
echo "$OUT/keypanel.so"
