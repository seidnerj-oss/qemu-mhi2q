# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (c) 2026 seidnerj
"""Tests for ioc_standin and run.sh's IOC_SOCKET wiring:
python3 -m unittest tools/mhi2q/test_ioc_standin.py"""
import json
import shutil
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

HERE = Path(__file__).resolve().parent
sys.path.insert(0, str(HERE))
import ioc_standin as ioc  # noqa: E402

MMX_IOC_C = HERE.parent.parent / 'hw' / 'misc' / 'mmx_ioc.c'


def mmx_ioc_frame():
    """Build hw/misc/mmx_ioc.c's frame by compiling its own code."""
    src = MMX_IOC_C.read_text()
    crc = src[src.index('#define MMX_IOC_CRC_POLY'):
              src.index('static void mmx_ioc_send_frame')]
    send = src[src.index('uint8_t frame[24] = { 0 };'):
               src.index('frame[0xf] = mmx_ioc_frame_crc(frame);')]
    program = ('#include <stdint.h>\n#include <stdio.h>\n#include <stddef.h>\n'
               '#define ARRAY_SIZE(a) (sizeof(a) / sizeof((a)[0]))\n'
               + crc + 'int main(void) {\n    mmx_ioc_crc8_init();\n    '
               + send + 'frame[0xf] = mmx_ioc_frame_crc(frame);\n'
               '    for (int i = 0; i < 24; i++) printf("%02x", frame[i]);\n'
               '    return 0;\n}\n')
    with tempfile.TemporaryDirectory() as work:
        c, exe = Path(work) / 'f.c', Path(work) / 'f'
        c.write_text(program)
        subprocess.run([shutil.which('cc') or 'cc', '-o', str(exe), str(c)],
                       check=True, capture_output=True)
        out = subprocess.run([str(exe)], check=True, capture_output=True,
                             text=True).stdout
    return bytes.fromhex(out)


class IocStandinTest(unittest.TestCase):
    def test_crc16_ccitt_false(self):
        self.assertEqual(ioc.crc16(b'123456789'), 0x29B1)
        # first entries of the CRC table: 0000 1021 2042 3063
        self.assertEqual([ioc.crc16(bytes((i,)), 0) for i in range(4)],
                         [0x0000, 0x1021, 0x2042, 0x3063])

    def test_crc8_and_frame(self):
        frame = ioc.ioc_frame()
        self.assertEqual(len(frame), 24)
        self.assertEqual(frame[1], 0x08)
        self.assertEqual(frame[2], 0x03)
        self.assertEqual(frame[0xF], ioc.crc8(frame))
        others = bytes(frame[i] for i in range(24) if i not in (1, 2, 0xF))
        self.assertEqual(others, bytes(21))
        # bytes 7..0xA and 0x10.. are not covered
        bumped = bytearray(frame)
        bumped[7] = bumped[0x10] = 0xFF
        self.assertEqual(ioc.crc8(bumped), frame[0xF])
        bumped[3] = 1
        self.assertNotEqual(ioc.crc8(bumped), frame[0xF])

    @unittest.skipUnless(shutil.which('cc') and MMX_IOC_C.exists(),
                         'needs cc and hw/misc/mmx_ioc.c')
    def test_frame_matches_mmx_ioc_c(self):
        self.assertEqual(ioc.ioc_frame(), mmx_ioc_frame())

    def test_escape(self):
        self.assertEqual(ioc.escape(bytes((0x7D, 0x7E, 0x00, 0x5E))),
                         bytes((0x7D, 0x5D, 0x7D, 0x5E, 0x00, 0x5E)))
        body = bytes(range(256))
        frames = ioc.Parser().feed(bytes((0x7E, 0x21, 0x02 + 0x10, 0xFE, 0))
                                   + ioc.escape(body[0x70:0x80]))
        self.assertEqual(frames, [('frame', bytes((0x21, 0x12, 0xFE, 0))
                                   + body[0x70:0x80])])

    def test_datanc_frame(self):
        frame = ioc.ioc_frame()
        wire = ioc.datanc(5, frame)
        self.assertEqual(wire[:5], bytes((0x7E, 0x21, 0x1A, 0xFE, 5)))
        self.assertNotIn(0x7E, wire[1:])
        self.assertEqual(ioc.Parser().feed(wire),
                         [('frame', bytes((0x21, 0x1A, 0xFE, 5)) + frame)])
        # a sqn of 0x7E is escaped
        self.assertEqual(ioc.datanc(0x7E, frame)[4:6], bytes((0x7D, 0x5E)))

    def test_init_answered_with_init_ack(self):
        body = b'H\x01\x02\x03'
        crc = ioc.crc16(bytes((ioc.INIT,)) + body)
        wire = bytes((0x7E, 0x00)) + ioc.escape(body + bytes((crc & 0xFF,
                                                              crc >> 8)))
        (kind, frame), = ioc.Parser().feed(wire)
        self.assertEqual((kind, frame[0]), ('frame', ioc.INIT))
        self.assertIn('from Harman, crc ok', ioc.describe(frame))
        ack = ioc.init_ack()
        self.assertEqual(ack[:2], bytes((0x7E, 0x01)))
        (_, back), = ioc.Parser().feed(ack)
        self.assertEqual(back[1] | back[2] << 8, ioc.crc16(b'\x01'))

    def test_data_frame_crc_logged(self):
        body = bytes((0x10, 3, 0xFE, 7, 0x42))
        crc = ioc.crc16(body)
        wire = bytes((0x7E,)) + ioc.escape(body + bytes((crc & 0xFF,
                                                          crc >> 8)))
        (kind, frame), = ioc.Parser().feed(wire)
        self.assertEqual(kind, 'frame')
        self.assertIn('DATA', ioc.describe(frame))
        self.assertIn('crc ok', ioc.describe(frame))

    def test_resync_on_partial(self):
        frames = ioc.Parser().feed(bytes((0x7E, 0x10, 0x05, 0xFE))
                                   + ioc.init_ack())
        self.assertEqual(frames[0][0], 'partial')
        self.assertEqual(frames[1], ('frame', ioc.init_ack()[1:]))


FAKE_QEMU = '''#!{python}
"""Stands in for qemu-system-arm: records argv, serves the unix: serial
socket, reads one frame from the IOC stand-in, then exits."""
import json, socket, sys
sys.path.insert(0, {here!r})
import ioc_standin as ioc
out = {{'argv': sys.argv[1:], 'frame': None}}
unix = [a for a in sys.argv if a.startswith('unix:')]
if unix:
    srv = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
    srv.bind(unix[0][5:].split(',')[0])
    srv.listen(1)
    srv.settimeout(10)
    conn, _ = srv.accept()
    parser, frames = ioc.Parser(), []
    while not frames:
        frames = parser.feed(conn.recv(4096))
    out['frame'] = frames[0][1].hex()
    conn.close()
    srv.close()
open({out!r}, 'w').write(json.dumps(out))
'''


class RunShTest(unittest.TestCase):
    """run.sh wires serial 1 to the stand-in only when IOC_SOCKET is set."""

    def run_sh(self, ioc_socket):
        work = Path(tempfile.mkdtemp(prefix='ioc', dir='/tmp'))
        self.addCleanup(shutil.rmtree, work)
        out = work / 'out.json'
        qemu = work / 'qemu'
        qemu.write_text(FAKE_QEMU.format(python=sys.executable,
                                         here=str(HERE), out=str(out)))
        qemu.chmod(0o755)
        env = {'PATH': '/usr/bin:/bin', 'PYTHON': sys.executable}
        sock = None
        if ioc_socket:
            sock = str(work / 'ioc.sock')
            env['IOC_SOCKET'] = sock
        subprocess.run(['sh', str(HERE / 'run.sh'), str(qemu), str(work)],
                       env=env, check=True, capture_output=True, timeout=30)
        return json.loads(out.read_text()), sock

    def test_ioc_socket_feeds_serial_1(self):
        result, sock = self.run_sh(ioc_socket=True)
        argv = result['argv']
        serials = [argv[i + 1] for i, a in enumerate(argv) if a == '-serial']
        self.assertEqual(serials, ['mon:stdio',
                                   f'unix:{sock},server=on,wait=off'])
        self.assertEqual(result['frame'],
                         ioc.datanc(0, ioc.ioc_frame())[1:].hex())
        left = subprocess.run(['pgrep', '-f', sock], capture_output=True,
                              text=True).stdout
        self.assertEqual(left, '')

    def test_no_ioc_socket_leaves_serial_1_alone(self):
        result, _ = self.run_sh(ioc_socket=False)
        self.assertEqual([a for a in result['argv'] if a.startswith('unix:')],
                         [])
        self.assertIsNone(result['frame'])


if __name__ == '__main__':
    unittest.main()
