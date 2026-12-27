#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (c) 2026 seidnerj
"""Send key and rotary-encoder input to the mhi2q HMI while it runs.

Needs media prepared with --emu-keypanel and QEMU's third serial port
(GSBI5, the guest's /dev/ser3) on a Unix socket, for example:

  -serial file:console.txt -serial null \\
  -serial unix:/tmp/mhi2q-kp.sock,server=on,wait=off

then, once the console shows "KP ready":

  keypanel_input.py /tmp/mhi2q-kp.sock key MENU
  keypanel_input.py /tmp/mhi2q-kp.sock enc select +1

The guest provider (keypanel/keypanel.c) reads one text record per line
and sends it to the HMI as DSIKeyPanel updateKey2 or updateEncoder2:

  K <keyboard> <code> <state>   key; state 1 pressed, 0 released
  E <keyboard> <code> <ticks>   encoder; signed ticks

Keyboard 1 is the center-console controller. Key 78 (MENU) and encoder 16
(select) are verified against the HMI; the others come from the HMI's key
table and are UNVERIFIED in this emulator.
"""
import argparse
import socket
import sys

KEYBOARD = 1
KEYS = {'MENU': 78}
ENCODERS = {'select': 16, 'volume': 17}


def key_record(code, pressed):
    return f'K {KEYBOARD} {code} {1 if pressed else 0}\n'.encode()


def encoder_record(code, ticks):
    return f'E {KEYBOARD} {code} {ticks}\n'.encode()


def key_code(name):
    if name.upper() in KEYS:
        return KEYS[name.upper()]
    if name.isdigit():
        return int(name)
    raise argparse.ArgumentTypeError(
        f'unknown key {name!r}: use a code or one of {", ".join(KEYS)}')


def records(args):
    """Return the bytes one command sends."""
    if args.command == 'key':
        if args.action == 'tap':
            return key_record(args.key, True) + key_record(args.key, False)
        return key_record(args.key, args.action == 'press')
    if args.ticks == 0:
        raise SystemExit('encoder ticks must not be 0')
    return encoder_record(ENCODERS[args.encoder], args.ticks)


def parse_args(argv):
    ap = argparse.ArgumentParser(description=__doc__,
                                 formatter_class=argparse.RawTextHelpFormatter)
    ap.add_argument('socket', help="QEMU's Unix socket for the GSBI5 serial")
    sub = ap.add_subparsers(dest='command', required=True)
    key = sub.add_parser('key', help='press and/or release a key')
    key.add_argument('key', type=key_code,
                     help=f'key name ({", ".join(KEYS)}) or numeric code')
    key.add_argument('action', nargs='?', choices=('tap', 'press', 'release'),
                     default='tap',
                     help='tap (press, then release), press or release')
    enc = sub.add_parser('enc', help='turn an encoder')
    enc.add_argument('encoder', choices=sorted(ENCODERS))
    enc.add_argument('ticks', type=int, help='signed ticks, e.g. +1 or -2')
    return ap.parse_args(argv)


def main(argv):
    args = parse_args(argv)
    data = records(args)
    with socket.socket(socket.AF_UNIX, socket.SOCK_STREAM) as s:
        s.connect(args.socket)
        s.sendall(data)
    sys.stdout.write(data.decode())


if __name__ == '__main__':
    main(sys.argv[1:])
