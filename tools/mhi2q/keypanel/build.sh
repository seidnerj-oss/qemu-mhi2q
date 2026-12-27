#!/bin/sh
# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (c) 2026 seidnerj
# Build the guest service provider for --emu-keypanel.
# usage: build.sh <output dir> [<more services>.c ...]
# Writes <output dir>/keypanel.so. keypanel.h describes the extra sources.
#
# Needs clang and ld.lld. The library imports socket calls from the guest's
# libsocket.so.3; a stub with that soname gives it the DT_NEEDED entry, so
# no firmware file is needed to build. Thumb and -Oz keep it small.
set -eu
OUT=$1
shift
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

rm -rf "$OUT/objects"
mkdir "$OUT/objects"
n=0
for source in "$SRC/keypanel.c" "$@"; do
    # shellcheck disable=SC2086
    clang $CFLAGS -Wall -Werror=implicit-function-declaration -I "$SRC" \
        -c "$source" -o "$OUT/objects/$n.o"
    n=$((n + 1))
done
ld.lld -shared -s -Bsymbolic --hash-style=sysv -z noexecstack -init kp_init \
    -o "$OUT/keypanel.so" "$OUT"/objects/*.o "$OUT/libsocket.so.3"
rm -rf "$OUT/objects" "$OUT/libsocket-stub.c" "$OUT/libsocket-stub.o" \
    "$OUT/libsocket.so.3"
echo "$OUT/keypanel.so"
