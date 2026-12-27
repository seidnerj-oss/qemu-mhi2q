#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (c) 2026 seidnerj
"""Take QMP screendumps at given seconds after a start time, then quit QEMU.

usage: qmp_shots.py <qmp socket> <start epoch> <run dir> <seconds...>
Writes <run dir>/s-<t>.png and logs to stdout; keep that as
<run dir>/shots.log for frame_regress.py. The guest's console is expected in
<run dir>/console.log (-serial file:...). Needs Pillow.
"""
import json
import os
import socket
import sys
import time

from PIL import Image


def qmp(sock, f, cmd, **args):
    msg = {'execute': cmd}
    if args:
        msg['arguments'] = args
    sock.sendall(json.dumps(msg).encode() + b'\n')
    while True:
        line = f.readline()
        if not line:
            raise EOFError('QMP closed')
        reply = json.loads(line)
        if 'return' in reply or 'error' in reply:
            return reply


def main():
    path, start, out = sys.argv[1], float(sys.argv[2]), os.path.abspath(sys.argv[3])
    shots = sorted(int(s) for s in sys.argv[4:])
    sock = socket.socket(socket.AF_UNIX)
    for _ in range(100):
        try:
            sock.connect(path)
            break
        except OSError:
            time.sleep(0.2)
    else:
        sys.exit(f'cannot connect to {path}')
    f = sock.makefile('r')
    f.readline()
    qmp(sock, f, 'qmp_capabilities')
    for t in shots:
        while time.time() < start + t:
            time.sleep(0.1)
        ppm = os.path.join(out, f's-{t}.ppm')
        reply = qmp(sock, f, 'screendump', filename=ppm)
        took = time.time() - start
        # Guest progress at the shot: frame_regress.py reads the console up
        # to this offset for the log clock.
        try:
            console = os.path.getsize(os.path.join(out, 'console.log'))
        except OSError:
            console = -1
        png = ppm[:-4] + '.png'
        if 'return' in reply:
            Image.open(ppm).save(png)
            os.unlink(ppm)
        print(f'shot {t} at {took:.1f}s console_bytes {console} {reply} -> {png}', flush=True)
    qmp(sock, f, 'quit')


if __name__ == '__main__':
    main()
