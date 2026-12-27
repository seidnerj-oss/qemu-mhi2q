#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (c) 2026 seidnerj
# Build the guest libraries for mhi2-au491 (QNX, ARMv7, soft-float) with clang
# and lld, no QNX SDK, into <output-dir>/lib, the layout that the machine's
# guest-files option takes:
#   libEGL.so, libGLESv2.so  GL forwarding shim (tools/mhi2/glforward)
#   libnvspislave.so         cluster link stand-in (guest/spislave.c)
# Arguments after the directory go to the compiler for the link stand-in:
# -DLINK_MOTION_STEPS, -DLINK_NO_TACHO_RANGE_LAMPS, or more .c files (see
# guest/link.h).
# CLANG and LLD name the tools; without them Homebrew's are used, or the ones
# on PATH.
# usage: build_guest.sh <output-dir> [compiler arguments...]
set -euo pipefail
out=${1:?usage: build_guest.sh <output-dir> [compiler arguments...]}
shift
here=$(cd "$(dirname "$0")" && pwd)
if [[ -z ${CLANG:-} ]]; then
    CLANG=clang
    if command -v brew >/dev/null && [[ -x $(brew --prefix llvm)/bin/clang ]]; then
        CLANG=$(brew --prefix llvm)/bin/clang
    fi
fi
LLD=${LLD:-ld.lld}
objects=$(mktemp -d)
trap 'rm -rf "$objects"' EXIT
cflags=(--target=armv7a-none-eabi -mfloat-abi=soft -mcpu=cortex-a9 -marm
        -mno-unaligned-access -fPIC -ffreestanding -fno-builtin
        -fno-stack-protector -Wno-incompatible-library-redeclaration
        -Werror=implicit-function-declaration -O2)
ldflags=(-shared --hash-style=sysv -z noexecstack)
mkdir -p "$out/lib"

"$CLANG" "${cflags[@]}" -c "$here/../mhi2/glforward/guest/gl_shim.c" -o "$objects/gl_shim.o"
for name in libEGL.so libGLESv2.so; do
    "$LLD" "${ldflags[@]}" -soname "$name" -o "$out/lib/$name" "$objects/gl_shim.o"
done

flags=()
sources=("$here/guest/spislave.c")
for arg in "$@"; do
    case $arg in
    *.c) sources+=("$arg") ;;
    *) flags+=("$arg") ;;
    esac
done
link=()
for source in "${sources[@]}"; do
    object=$objects/link-${#link[@]}.o
    "$CLANG" "${cflags[@]}" ${flags[@]+"${flags[@]}"} -I "$here/guest" -c "$source" -o "$object"
    link+=("$object")
done
"$LLD" "${ldflags[@]}" -soname libnvspislave.so -o "$out/lib/libnvspislave.so" "${link[@]}"
