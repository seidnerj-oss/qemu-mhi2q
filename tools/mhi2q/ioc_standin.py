#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (c) 2026 seidnerj
"""Host stand-in for the mhi2q IOC (emulator-only).

On the unit, the IOC (a V850 microcontroller) talks to the MMX over the
GSBI3 UART (/dev/ser2, QEMU serial 1) through rstp, a framing multiplexer
("rstp -d /dev/ser2 -b 115200 /dev/rstp/pwrmanlegacy_datanc:0xfe" in
start_ioc_uart.sh). OOC reads 24-byte IOC status frames from rstp channel
0xFE and takes the clamp states (and power state, shutdown requests, ...)
from them. Without an IOC it logs "IOC data timeout" and reports every
clamp off.

This program connects to QEMU's serial 1 when it is a unix socket
(-serial unix:PATH,server=on,wait=off) and sends, every 100 ms, the frame
hw/misc/mmx_ioc.c sends on the Tegra machine: MMI state ON (byte 1 = 0x08),
clamps S and 15 on (byte 2 = 0x03), everything else 0, CRC-8 in byte 0xF.
It answers any rstp INIT with INIT_ACK, logs everything else it receives,
and exits when QEMU closes the socket.

rstp framing (rstp 1.7.5):
0x7E starts a frame; inside a frame 0x7D 0x7E are sent as 0x7D, byte^0x20.
  INIT      7E 00 d0 d1 d2 d3 CRC16
  INIT_ACK  7E 01 CRC16
  DATANC    7E 21 LEN CH SQN PAYLOAD          (no CRC, no ACK, no SQN check)
  others    7E TYPE LEN CH SQN PAYLOAD CRC16  (DATA 10, ACK 11, NACK 12,
                                               SDATA 14, DATAN 20, CHRST 02)
LEN counts CH, SQN and the payload. CRC16 is CRC-16/CCITT-FALSE (poly
0x1021, init 0xFFFF) over the unescaped frame after 0x7E, low byte first.

usage: ioc_standin.py <serial 1 socket>
Never use for a device.
"""
import os
import select
import socket
import sys
import time

SYNC, ESC = 0x7E, 0x7D
INIT, INIT_ACK, CHRST = 0x00, 0x01, 0x02
DATANC = 0x21
CHANNEL = 0xFE
NO_CRC = {DATANC}
NAMES = {0x00: 'INIT', 0x01: 'INIT_ACK', 0x02: 'CHRST', 0x10: 'DATA',
         0x11: 'ACK', 0x12: 'NACK', 0x14: 'SDATA', 0x20: 'DATAN',
         0x21: 'DATANC'}
PERIOD = 0.1
VENDORS = {'A': 'Alpine', 'D': 'Delphi', 'E': 'Esolution', 'H': 'Harman'}


def crc16(data, crc=0xFFFF):
    """CRC-16/CCITT-FALSE."""
    for byte in data:
        crc ^= byte << 8
        for _ in range(8):
            crc = ((crc << 1) ^ 0x1021) if crc & 0x8000 else crc << 1
            crc &= 0xFFFF
    return crc


def crc8(frame):
    """IocI2c frame CRC: MSB-first CRC-8, poly 0xA6, init 0, over
    bytes 0..6 and 0xB..0xE."""
    crc = 0
    for i in list(range(7)) + list(range(0xB, 0xF)):
        crc ^= frame[i]
        for _ in range(8):
            crc = ((crc << 1) ^ 0xA6) & 0xFF if crc & 0x80 else (crc << 1) & 0xFF
    return crc


def ioc_frame(mmi_state=1, clamps=0x03):
    """The 24-byte IOC status frame: MMI state in byte 1 bits 7..3,
    clamps in byte 2 (bit 0 S, 1 15, 2 50, 3 X)."""
    frame = bytearray(24)
    frame[1] = mmi_state << 3
    frame[2] = clamps
    frame[0xF] = crc8(frame)
    return bytes(frame)


def escape(body):
    out = bytearray()
    for byte in body:
        if byte in (SYNC, ESC):
            out += bytes((ESC, byte ^ 0x20))
        else:
            out.append(byte)
    return bytes(out)


def datanc(sqn, payload, channel=CHANNEL):
    body = bytes((DATANC, 2 + len(payload), channel, sqn & 0xFF)) + payload
    return bytes((SYNC,)) + escape(body)


def init_ack():
    crc = crc16(bytes((INIT_ACK,)))
    return bytes((SYNC,)) + escape(bytes((INIT_ACK, crc & 0xFF, crc >> 8)))


def expected(body):
    """Length of the unescaped frame body starting at TYPE, or None."""
    if not body:
        return None
    if body[0] == INIT:
        return 7
    if body[0] == INIT_ACK:
        return 3
    if len(body) < 2:
        return None
    return 2 + body[1] + (0 if body[0] in NO_CRC else 2)


class Parser:
    """Turn the raw byte stream from the guest into frame bodies."""

    def __init__(self):
        self.body = None
        self.escaped = False

    def feed(self, data):
        frames = []
        for byte in data:
            if byte == SYNC:
                if self.body:
                    frames.append(('partial', bytes(self.body)))
                self.body, self.escaped = bytearray(), False
                continue
            if self.body is None:
                continue
            if byte == ESC:
                self.escaped = True
                continue
            if self.escaped:
                byte ^= 0x20
                self.escaped = False
            self.body.append(byte)
            want = expected(self.body)
            if want is not None and len(self.body) >= want:
                frames.append(('frame', bytes(self.body)))
                self.body = None
        return frames


def describe(body):
    kind = NAMES.get(body[0], f'type 0x{body[0]:02x}')
    text = f'{kind} {body.hex()}'
    if body[0] == INIT:
        ok = crc16(body[:5]) == body[5] | body[6] << 8
        vendor = VENDORS.get(chr(body[1] & 0x7F), 'unknown')
        text += f' (from {vendor}, crc {"ok" if ok else "BAD"})'
    elif body[0] not in NO_CRC and body[0] != INIT_ACK and len(body) >= 4:
        ok = crc16(body[:-2]) == body[-2] | body[-1] << 8
        text += f' (ch 0x{body[2]:02x} sqn {body[3]}, crc ' \
                f'{"ok" if ok else "BAD"})'
    return text


def log(message):
    print(f'{time.strftime("%H:%M:%S")} IOC {message}', flush=True)


def connect(path):
    while True:
        if os.path.exists(path):
            sock = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
            try:
                sock.connect(path)
                return sock
            except OSError:
                sock.close()
        time.sleep(0.5)


def run(path):
    sock = connect(path)
    frame = ioc_frame()
    log(f'connected to {path}; sending DATANC ch 0x{CHANNEL:02x} '
        f'frame {frame.hex()} every {int(PERIOD * 1000)} ms')
    parser = Parser()
    sqn, sent, due = 0, 0, time.monotonic()
    while True:
        now = time.monotonic()
        if now >= due:
            sock.sendall(datanc(sqn, frame))
            sqn, sent, due = (sqn + 1) & 0xFF, sent + 1, due + PERIOD
            if sent in (1, 10, 100) or sent % 3000 == 0:
                log(f'sent {sent} frames')
        ready, _, _ = select.select([sock], [], [], max(0, due - now))
        if not ready:
            continue
        data = sock.recv(4096)
        if not data:
            log(f'socket closed after {sent} frames')
            return
        for kind, body in parser.feed(data):
            log(('rx ' if kind == 'frame' else 'rx partial ')
                + describe(body))
            if kind == 'frame' and body[0] == INIT:
                sock.sendall(init_ack())
                log('tx INIT_ACK')


if __name__ == '__main__':
    if len(sys.argv) != 2:
        raise SystemExit(__doc__)
    try:
        run(sys.argv[1])
    except (KeyboardInterrupt, BrokenPipeError, ConnectionResetError):
        pass
