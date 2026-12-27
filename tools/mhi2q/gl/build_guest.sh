#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (c) 2026 seidnerj
# Build the mhi2q guest GL libraries with Homebrew clang + lld (no QNX SDK):
#   libEGL.so.1, libGLESv2.so.1  forwarding shim (same object, two sonames)
#   gltest.so                    LD_PRELOAD test client (renders on DT_INIT)
#   gltest-bundled.so            the same with the shim linked in
#   screentest-bundled.so        Screen window and EGLImage test, shim linked in
#   libglbridge-small.so         the shim alone at -Os (inject_gl_test.py display-stack)
# The shim uses QNX Screen windows and pixmaps (GLBRIDGE_SCREEN), not the
# Tegra NvRm/CWM layer. The firmware's libraries are EABI5 soft-float; so are
# these.
# usage: build_guest.sh <output-dir>
set -euo pipefail
cd "$(dirname "$0")/../../.."
out=${1:?usage: build_guest.sh <output-dir>}
mkdir -p "$out"
clang=$(brew --prefix llvm)/bin/clang
cflags=(--target=armv7a-none-eabi -mfloat-abi=soft -marm -fPIC -ffreestanding
        -fno-builtin -fno-stack-protector -O2 -Wno-incompatible-library-redeclaration
        -Werror=implicit-function-declaration
        -DGLBRIDGE_SCREEN)
ldflags=(-shared --hash-style=sysv -z noexecstack)

"$clang" "${cflags[@]}" -c tools/mhi2/glforward/guest/gl_shim.c -o "$out/gl_shim.o"
for name in libEGL.so.1 libGLESv2.so.1; do
    ld.lld "${ldflags[@]}" -soname "$name" -o "$out/$name" "$out/gl_shim.o"
done

"$clang" "${cflags[@]}" -c tools/mhi2q/gl/guest/gltest.c -o "$out/gltest.o"
ld.lld "${ldflags[@]}" -soname gltest.so -init gltest_init -o "$out/gltest.so" \
    "$out/gltest.o" "$out/libEGL.so.1" "$out/libGLESv2.so.1"

# gltest-bundled.so: the test client with the shim linked in and nothing
# exported, small enough for inject_gl_test.py's slot in the boot IFS.
small=("${cflags[@]/-O2/-Os}" -fvisibility=hidden)
"$clang" "${small[@]}" -c tools/mhi2/glforward/guest/gl_shim.c -o "$out/gl_shim-small.o"
"$clang" "${small[@]}" -c tools/mhi2q/gl/guest/gltest.c -o "$out/gltest-small.o"
ld.lld "${ldflags[@]}" -z max-page-size=4096 --strip-all -soname gltest.so \
    -init gltest_init -o "$out/gltest-bundled.so" "$out/gltest-small.o" "$out/gl_shim-small.o"

# screentest-bundled.so: the Screen window and EGLImage test (screentest.c),
# which brings its own stand-in libscreen functions.
"$clang" "${small[@]}" -c tools/mhi2q/gl/guest/screentest.c -o "$out/screentest-small.o"
ld.lld "${ldflags[@]}" -z max-page-size=4096 --strip-all -soname screentest.so \
    -init screentest_init -o "$out/screentest-bundled.so" "$out/screentest-small.o" "$out/gl_shim-small.o"

# libglbridge-small.so: the shim alone at -Os with its exports, small enough
# for the inject_gl_test.py slot, where it stands in for libEGL.so.1,
# libGLESv2.so.1 and, with the OpenWF Display stand-in (GLBRIDGE_WFD),
# libWFD.so.1.
"$clang" "${cflags[@]/-O2/-Os}" -DGLBRIDGE_WFD -c tools/mhi2/glforward/guest/gl_shim.c -o "$out/gl_shim-os.o"
ld.lld "${ldflags[@]}" -z max-page-size=4096 --strip-all -soname libEGL.so.1 \
    -o "$out/libglbridge-small.so" "$out/gl_shim-os.o"
