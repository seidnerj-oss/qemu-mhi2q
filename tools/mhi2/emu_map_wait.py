# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (c) 2026 seidnerj
"""Emulator-only patch shared by the MHI2 (Tegra) and MHI2Q media tools.

Without a map database the HMI re-arms a 20 s navigation wait on every
startup retry (WAIT_FOR_MAP_AVAILABLE in lsd.sh) and its 300 s startup
watchdog fires. skip_map_wait makes a same-length edit of that define in a
generated disk image; the source app image is only read.
"""

MAP_WAIT_OLD = b'-DWAIT_FOR_MAP_AVAILABLE=20000'
MAP_WAIT_NEW = b'-DWAIT_FOR_MAP_AVAILABLE=00001'
CHUNK = 8 * 1024 * 1024


def find_all(path, needle):
    """Offsets of every occurrence of needle in the file at path."""
    hits = []
    tail = b''
    pos = 0
    with path.open('rb') as src:
        while chunk := src.read(CHUNK):
            data = tail + chunk
            index = data.find(needle)
            while index >= 0:
                hits.append(pos - len(tail) + index)
                index = data.find(needle, index + 1)
            tail = data[-(len(needle) - 1):]
            pos += len(chunk)
    return hits


def skip_map_wait(app, disk, app_offset):
    """Patch the copy of app that starts at byte app_offset of disk.

    Returns the disk byte offset of the edit. Exactly one match is required.
    """
    assert len(MAP_WAIT_OLD) == len(MAP_WAIT_NEW)
    hits = find_all(app, MAP_WAIT_OLD)
    if len(hits) != 1:
        raise SystemExit('--emu-skip-map-wait: expected exactly one %r in the '
                         'app image, found %d' % (MAP_WAIT_OLD, len(hits)))
    where = app_offset + hits[0]
    with disk.open('r+b') as out:
        out.seek(where)
        assert out.read(len(MAP_WAIT_OLD)) == MAP_WAIT_OLD
        out.seek(where)
        out.write(MAP_WAIT_NEW)
    return where
