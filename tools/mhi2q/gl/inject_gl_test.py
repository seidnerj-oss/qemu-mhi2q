#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (c) 2026 seidnerj
"""Make a copy of prepared mhi2q media that uses the GL bridge at boot.

usage: inject_gl_test.py <test-client|display-stack|display-stack-trace> <prepared dir> <output dir> <library>

<prepared dir> comes from tools/mhi2q/prepare.py, <library> from
build_guest.sh: gltest-bundled.so or screentest-bundled.so for test-client,
libglbridge-small.so (the shim alone) for display-stack. The copy gets two
changes inside ifs_coreservices2.img, the uncompressed IFS in the ifs2
partition that holds start_qcore.sh:

- the bytes of sbin/mkqnx6fs become the library's (it fits the slot, and
  mkqnx6fs only runs when start_qcore.sh formats a C0-sample partition).
  The entry keeps its name, so nothing that looks it up changes;
- the comment header of start_qcore.sh, which runs early in the IFS2 boot,
  is overwritten in place:
  - test-client: a line that runs /bin/uname with LD_PRELOAD=/sbin/mkqnx6fs;
    the library's init function renders through the glbridge aperture and
    exits;
  - display-stack: LD_LIBRARY_PATH starts with /glbridge, and a shell
    function screen() (which start_display's "screen &" calls instead of the
    binary) links /glbridge/libEGL.so.1, libGLESv2.so.1 and libWFD.so.1 to
    the shim (built with its OpenWF Display stand-in) and starts
    /proc/boot/screen with a copy of graphics_MMX2.conf that blits with
    GLES2 instead of the c2d hardware blitter: composition with
    screen-gles2.so (blit-config) and blits with the firmware's software
    blitter screen-sw.so from the app partition (a class's "usage" names
    its blit module, screen-<usage>.so). The display manager and later
    clients then load the shim instead of the Adreno driver, and Screen
    scans out through the stand-in, which sends each display to the host.

The IFS checksums on every level (coreservices2, its .checksum file,
ifs_startup.img, the ifs2 image) are recomputed. Boot the copy with
with_glhost.py around run.sh's QEMU command.
"""
import shutil
import struct
import sys
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parents[1]))
from emu_sdio import find, fix_checksum  # noqa: E402

SLOT = 'sbin/mkqnx6fs'
SCRIPT = 'proc/boot/start_qcore.sh'
TEST_CLIENT = ('echo "gltest: starting"\n'
               'LD_PRELOAD=/sbin/mkqnx6fs /bin/uname\n'
               'echo "gltest: exit status $?"\n')
# The /dev/i2c2 link keeps the display manager's capture module off the
# rear-camera bus. When CameraDeviceOpen fails there (no ADV7282 at 0x20),
# CService::Initialize returns before CreateServiceManagers, the constructor
# never cleared those pointers, and Uninitialize -> ReleaseServiceManagers
# frees heap garbage (SIGSEGV in about half such boots). The link waits for
# /dev/i2c2 alone: an earlier 5 s wait for /dev/i2c_service sometimes timed
# out and skipped it. start_display starts the display manager only after
# bridgechip_server returns. Every command set must fit the comment header of
# start_qcore.sh (HEADER_BYTES in test_inject_gl_test.py).
DISPLAY_STACK = """export LD_LIBRARY_PATH=/glbridge:$LD_LIBRARY_PATH GLBRIDGE_W=1440 GLBRIDGE_H=542
# OOC registers /dev/ooc/startup but never answers it, and start_display
# reads it in the foreground right after "screen &": link a file over it
# (a later pathname link wins) from bridgechip_server, which it runs first.
bridgechip_server()
{
    waitfor /dev/ooc/startup 30; echo normal >/dev/shmem/ooc-startup
    ln -sfP /dev/shmem/ooc-startup /dev/ooc/startup && echo "glbridge: bypass /dev/ooc/startup"
    # i2c2 is the rear-camera bus (only the display manager's capture module
    # uses it). No ADV7282 answers there, and the camera library crashes in
    # its failure path: make the open fail, as without i2c_service.
    waitfor /dev/i2c2 60 && ln -sfP /glbridge/no-camera /dev/i2c2 &&
        echo "glbridge: bypass /dev/i2c2" || echo "glbridge: no /dev/i2c2 bypass"
    # EMULATOR ONLY: /var/splash.canim (persist, not mounted) is a one-frame
    # placeholder until coding copies the car's splash: link a real one.
    (waitfor /eso/hmi/splashscreen/A4_NavigationPlus.canim 120 &&
     ln -sfP /eso/hmi/splashscreen/A4_NavigationPlus.canim /var/splash.canim &&
     echo "glbridge: splash A4_NavigationPlus") &
    command bridgechip_server "$@"
}
screen()
{
    ln -sfP /sbin/mkqnx6fs /glbridge/libEGL.so.1
    ln -sfP /sbin/mkqnx6fs /glbridge/libGLESv2.so.1
    ln -sfP /sbin/mkqnx6fs /glbridge/libWFD.so.1
    # lsd.sh (the HMI) sets its own path, starting with the graphics dir.
    for l in libEGL.so.1 libGLESv2.so.1; do ln -sfP /sbin/mkqnx6fs /mnt/app/eso/hmi/graphics/$l; done
    ln -sfP /armle/lib/dll/screen-sw.so /glbridge/screen-sw.so
    cat >/dev/shmem/graphics.conf <<CONF
begin khronos
  begin egl display 1
    egl-dlls = libpanel.so libOSUser.so libGSLUser.so egl14.so
    glesv2-dlls = libOSUser.so OpenGLES20.so
    eglsub-dlls = libscreen.so.1 eglsub-screen.so
    gralloc-module = Adreno
  end egl display
  begin wfd device 1
    wfd-dlls = libopenwfd.so
  end wfd device
end khronos
begin winmgr
  begin globals
    blit-config = sw
    input = none
    default-display = 4
  end globals
  begin display 1
    video-mode = 1440 x 542 @ 60
    cursor = off
  end display
  begin display 4
    video-mode = 1024 x 480 @ 60
    cursor = off
  end display
  begin class framebuffer1
    display = 1
    pipeline = 1
    format = rgba8888
    usage = sw
  end class
  begin class framebuffer4
    display = 4
    pipeline = 2
    format = rgba8888
    usage = sw
  end class
end winmgr
CONF
    # Bypass until qcore serves /dev/mmpm (with rpm=on it does, after screen
    # starts).
    waitfor /dev/mmpm 60 || { ln -sfP /dev/null /dev/mmpm; echo "glbridge: bypass /dev/mmpm"; }
    echo "glbridge: starting screen with the GLES2 blitter"
    # BYPASS while qcore sometimes never serves /dev/npa: then no
    # i2c_service, and start_display never launches the display manager.
    [ -e /dev/i2c_service ] || (waitfor /dev/screen 30; echo "glbridge: starting displaymanager"
     on -p 15 -d /eso/bin/apps/displaymanager; /proc/boot/screen_power_app -priority 5 &
     waitfor /dev/dispPowerDaemon 20 && echo power_on 0 >/dev/dispPowerDaemon && echo power_on 1 >/dev/dispPowerDaemon) &
    # Report the display and HMI processes, their thread states and log lines
    # after 300 s (the HMI finishes starting at about 190 s).
    (sleep 300; echo "glbridge: after 300 s"; pidin -f an | grep -i -e display -e screen -e j9
     pidin -p j9; pidin -p screen
     grep -h device_id /dev/screen/0/dpy-*
     sloginfo | grep -v -e Resource_BlockWait -e MMPM | grep -i -e displaym -e screen -e egl -e wfd -e CManager | tail -30) &
    /proc/boot/screen -c /dev/shmem/graphics.conf "$@"
    echo "glbridge: screen exited with status $?"
}
"""
# display-stack-trace: the same, with the shim's trace on in every process
# (the HMI's launcher resets the environment, so a file switches it on).
COMMANDS = {'test-client': TEST_CLIENT, 'display-stack': DISPLAY_STACK,
            'display-stack-trace': ': >/dev/shmem/glbridge-trace\n' + DISPLAY_STACK}


def partition_start(disk, name):
    """Byte offset of a GPT partition by name in a 512-byte-sector disk."""
    disk.seek(512)
    header = disk.read(92)
    entries_lba, count, entry_size = struct.unpack_from('<QII', header, 72)
    disk.seek(entries_lba * 512)
    table = disk.read(count * entry_size)
    for i in range(count):
        entry = table[i * entry_size:(i + 1) * entry_size]
        if entry[56:128].decode('utf-16-le').split('\0')[0] == name:
            return struct.unpack_from('<Q', entry, 32)[0] * 512
    raise SystemExit(f'no {name} partition')


def patch(image, library, commands):
    startup = find(image, 0, 'ifs_startup.img')[3]
    core2 = find(image, startup, 'ifs_coreservices2.img')[3]
    checksum = find(image, startup, '.checksum.ifs_coreservices2.img')

    record, _, _, start, size = find(image, core2, SLOT)
    if len(library) > size:
        raise SystemExit(f'library is {len(library)} bytes, slot holds {size}')
    struct.pack_into('<I', image, record + 28, len(library))
    image[start:start + size] = library + bytes(size - len(library))

    _, _, _, start, size = find(image, core2, SCRIPT)
    text = bytes(image[start:start + size])
    first = text.index(b'\n') + 1
    header = first
    while text.startswith(b'##', header):
        header = text.index(b'\n', header) + 1
    filler = header - first - len(commands)
    if filler < 2:
        raise SystemExit('start_qcore.sh header too small')
    # Short comment lines keep the byte count without one very long line.
    lines = ['#' * 63 + '\n'] * ((filler - 1) // 64)
    lines.append('#' * (filler - 64 * len(lines) - 1) + '\n')
    image[start + first:start + header] = (commands + ''.join(lines)).encode()

    image[checksum[3]:checksum[3] + 4] = fix_checksum(image, core2)
    fix_checksum(image, startup)
    fix_checksum(image, 0)


def main():
    if len(sys.argv) != 5 or sys.argv[1] not in COMMANDS:
        sys.exit(__doc__)
    commands = COMMANDS[sys.argv[1]]
    prepared, output, library = map(Path, sys.argv[2:])
    library = library.read_bytes()
    output.mkdir(parents=True, exist_ok=True)
    for path in prepared.iterdir():
        if path.is_file():
            shutil.copyfile(path, output / path.name)
    with open(output / 'emmc.img', 'r+b') as disk:
        offset = partition_start(disk, 'ifs2')
        disk.seek(offset + 8)
        size = struct.unpack('<I', disk.read(4))[0]
        disk.seek(offset)
        image = bytearray(disk.read(size))
        patch(image, library, commands)
        disk.seek(offset)
        disk.write(image)
    print(f'{output}: ifs2 at 0x{offset:x}, {len(library)}-byte library as /{SLOT}, '
          f'{SCRIPT} set up for {sys.argv[1]}')


if __name__ == '__main__':
    main()
