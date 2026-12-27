#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (c) 2026 seidnerj
"""Run a QEMU command with the GL host renderer attached to the glbridge chardev.

usage: with_glhost.py <glhost> <fifo-base> <frame.ppm> <log> -- <qemu command...>

Creates <fifo-base>.in and <fifo-base>.out, starts <glhost> on them (frames to
<frame.ppm>, messages to <log>), appends -chardev pipe,id=glbridge,path=<fifo-base>
to the QEMU command, runs it, and stops the renderer when QEMU exits.
"""
import os
import signal
import stat
import subprocess
import sys


def main():
    if len(sys.argv) < 7 or sys.argv[5] != '--':
        sys.exit(__doc__)
    glhost, base, frame, log = sys.argv[1:5]
    qemu = sys.argv[6:]
    # On SIGTERM run the cleanup below too, or a stray renderer keeps
    # reading the FIFOs and steals the next run's records.
    signal.signal(signal.SIGTERM, lambda *_: sys.exit(143))
    for name in (base + '.in', base + '.out'):
        if not os.path.exists(name):
            os.mkfifo(name, 0o600)
        if not stat.S_ISFIFO(os.stat(name).st_mode):
            sys.exit(f'{name} exists and is not a FIFO')
    # O_RDWR keeps each FIFO open, so neither side blocks or sees EOF early.
    guest_in = os.open(base + '.in', os.O_RDWR)
    guest_out = os.open(base + '.out', os.O_RDWR)
    env = dict(os.environ, MHI2_GL_FRAME=frame)
    with open(log, 'w') as log_file:
        host = subprocess.Popen([glhost], stdin=guest_out, stdout=guest_in,
                                stderr=log_file, env=env)
        try:
            result = subprocess.call(qemu + ['-chardev', f'pipe,id=glbridge,path={base}'])
        finally:
            host.terminate()
            try:
                host.wait(timeout=5)
            except subprocess.TimeoutExpired:
                host.kill()
    sys.exit(result)


if __name__ == '__main__':
    main()
