#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (c) 2026 seidnerj
"""Check the host's op 140, the mhi2q WFD stand-in's scanned-out buffer.

Sends a 3x2 RGBA8888 buffer for port 4 (B, G, R, A bytes, rows top-down)
and checks <frame path>-port4.ppm holds it as RGB in the same row order.
Also checks that a buffer in a format other than RGBA8888/RGBX8888 is
ignored. (A record whose size does not match is a protocol error: the host
stops reading, as for any invalid record.)
"""
import os
import struct
import subprocess
import tempfile


def u(*values):
    return struct.pack('<' + 'I' * len(values), *values)


with tempfile.TemporaryDirectory() as directory:
    frame = os.path.join(directory, 'frame.ppm')
    port4 = os.path.join(directory, 'frame-port4.ppm')
    with open(os.path.join(directory, 'glhost.log'), 'wb') as log:
        process = subprocess.Popen([os.environ.get('MHI2_GLHOST', '/tmp/mhi2-glhost')],
                                   stdin=subprocess.PIPE, stdout=subprocess.PIPE,
                                   stderr=log, env={**os.environ, 'MHI2_GL_FRAME': frame})

        def send(op, data):
            process.stdin.write(u(op, len(data)) + data)
            process.stdin.flush()

        def sync():
            """Op 120 replies, so every earlier record has been handled."""
            send(120, u(0, 0, 1, 1, 0x1908, 0x1401))
            assert len(process.stdout.read(4)) == 4

        send(1, u(8, 8))
        rows = [[(10, 20, 30), (40, 50, 60), (70, 80, 90)],
                [(100, 110, 120), (130, 140, 150), (160, 170, 180)]]
        pixels = b''.join(bytes((b, g, r, 255)) for row in rows for r, g, b in row)
        send(140, u(4, 3, 2, 6) + pixels)             # format 6 (RGB565) is ignored
        sync()
        assert not os.path.exists(port4), 'unsupported format was written'
        send(140, u(4, 3, 2, 8) + pixels)
        sync()
        with open(port4, 'rb') as f:
            data = f.read()
        header = b'P6\n3 2\n255\n'
        assert data.startswith(header), data[:16]
        expected = b''.join(bytes(pixel) for row in rows for pixel in row)
        assert data[len(header):] == expected, data[len(header):]
        process.stdin.close()
        assert process.wait(timeout=10) == 0
print('wfd frame: ok')
