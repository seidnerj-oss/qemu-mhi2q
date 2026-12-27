# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (c) 2026 seidnerj
"""Tests for --emu-keypanel: python3 -m unittest tools/mhi2q/test_keypanel.py

Covers the host CLI (keypanel_input.py), the input record format as the
guest provider parses it and the services it offers, extra ones included
(keypanel/keypanel.c built for the host with -DKP_HOST_TEST, and by build.sh
for the guest), and the media changes (emu_keypanel.py, prepare.py).
"""
import json
import re
import shutil
import socket
import subprocess
import sys
import tempfile
import threading
import unittest
import unittest.mock
from pathlib import Path

HERE = Path(__file__).resolve().parent
sys.path.insert(0, str(HERE.parent / 'mhi2'))
sys.path.insert(0, str(HERE))
import emu_keypanel  # noqa: E402
import keypanel_input  # noqa: E402
import prepare  # noqa: E402
import qnx6_read  # noqa: E402

DSISTARTUP = (b'{\n\t"on_startup_normal" : [\n\t\t{"cmd":"fork","commands" :\n'
              b'\t\t\t[\n' + emu_keypanel.COMMENT + b'\n'
              + emu_keypanel.SLEEP + b'\n'
              b'\t\t\t\t{"cmd":"run","app":"trdevapp","timeout":20000}\n'
              b'\t\t\t]\n\t\t}\n\t]\n}\n')


def parse(text):
    """Parse the firmware's JSON dialect (# comment lines)."""
    return json.loads(re.sub(rb'(?m)^\s*#.*$', b'', text))


def records(*argv):
    return keypanel_input.records(keypanel_input.parse_args(['sock', *argv]))


class CliTest(unittest.TestCase):
    def test_key_tap_presses_then_releases(self):
        self.assertEqual(records('key', 'MENU'), b'K 1 78 1\nK 1 78 0\n')
        self.assertEqual(records('key', 'menu', 'tap'),
                         b'K 1 78 1\nK 1 78 0\n')

    def test_key_press_release_and_numeric_code(self):
        self.assertEqual(records('key', 'MENU', 'press'), b'K 1 78 1\n')
        self.assertEqual(records('key', '50', 'release'), b'K 1 50 0\n')

    def test_encoder_signed_ticks(self):
        self.assertEqual(records('enc', 'select', '+1'), b'E 1 16 1\n')
        self.assertEqual(records('enc', 'select', '-1'), b'E 1 16 -1\n')
        self.assertEqual(records('enc', 'volume', '3'), b'E 1 17 3\n')

    def test_rejects_bad_input(self):
        for argv in (['key', 'NOPE'], ['enc', 'select', 'x'],
                     ['enc', 'tune', '1'], ['key', 'MENU', 'hold']):
            with self.assertRaises(SystemExit), \
                    unittest.mock.patch('sys.stderr'):
                records(*argv)
        with self.assertRaises(SystemExit):
            records('enc', 'select', '0')

    def test_main_writes_records_to_socket(self):
        with tempfile.TemporaryDirectory() as work:
            path = str(Path(work) / 'kp.sock')
            server = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
            server.bind(path)
            server.listen(1)
            got = []

            def accept():
                conn, _ = server.accept()
                with conn:
                    got.append(conn.makefile('rb').read())

            thread = threading.Thread(target=accept)
            thread.start()
            with unittest.mock.patch('sys.stdout'):
                keypanel_input.main([path, 'enc', 'select', '-2'])
            thread.join(5)
            server.close()
        self.assertEqual(got, [b'E 1 16 -2\n'])


KEYPANEL_UUID = 'beff9a63a8c2503f8909dd7157fda6dc'
POWER_UUID = '61e1c5fa94ae558dafb5945bc71781da'
EXTRA_UUID = '00112233445566778899aabbccddeeff'
# A service of its own: echoes a call's first argument, takes X records.
EXTRA_SOURCE = '''
#include "keypanel.h"
static void call(u16 reply, unsigned method, const u8 *args, unsigned len)
{
    if (method == 7 && len == 4) {
        kp_begin(reply, 8);
        kp_put32(kp_get32(args) + 1);
        kp_send();
    }
}
static int record(u16 reply, const char *line)
{
    const char *p = line + 1;
    int value;

    if (line[0] != 'X' || !kp_parse_int(&p, &value)) {
        return 0;
    }
    kp_begin(reply, 9);
    kp_put8(value);
    kp_send();
    kp_say("X ");
    kp_say_int(value);
    kp_say("\\n");
    return 1;
}
static const struct kp_service extra = {
    "Extra",
    {0x00, 0x11, 0x22, 0x33, 0x44, 0x55, 0x66, 0x77,
     0x88, 0x99, 0xaa, 0xbb, 0xcc, 0xdd, 0xee, 0xff},
    {1}, call, record,
};
const struct kp_service *const kp_extra_services[] = {&extra, 0};
'''


def connect(uuid, reply):
    """The HMI's message that opens a service on proxy stub 0x0050."""
    return f'msg 0c00000050{uuid}{"00" * 24}{reply:04x}\n'.encode()


@unittest.skipUnless(shutil.which('cc'), 'needs a host C compiler')
class GuestProviderTest(unittest.TestCase):
    """The provider's records, services and messages, run on the host."""

    @classmethod
    def setUpClass(cls):
        cls.work = tempfile.TemporaryDirectory()
        extra = Path(cls.work.name) / 'extra.c'
        extra.write_text(EXTRA_SOURCE)
        for name, sources in (('plain', []), ('extra', [str(extra)])):
            subprocess.run(['cc', '-DKP_HOST_TEST', '-Wall', '-Werror', '-I',
                            str(HERE / 'keypanel'), '-o',
                            str(Path(cls.work.name) / name),
                            str(HERE / 'keypanel/keypanel.c'), *sources],
                           check=True)

    @classmethod
    def tearDownClass(cls):
        cls.work.cleanup()

    def run_provider(self, name, data):
        return subprocess.run([str(Path(self.work.name) / name)], input=data,
                              check=True, capture_output=True
                              ).stdout.decode().splitlines()

    def run_parser(self, data):
        """What the provider makes of records, once the key panel is open."""
        lines = self.run_provider('plain', connect(KEYPANEL_UUID, 0x1234)
                                  + data)
        return [line.removeprefix('KP input ').replace(
                    'KP bad input record', 'bad')
                for line in lines[3:] if not line.startswith('send ')]

    def test_cli_records_round_trip(self):
        data = (records('key', 'MENU') + records('enc', 'select', '+1') +
                records('enc', 'select', '-1'))
        self.assertEqual(self.run_parser(data)[:4],
                         ['K 1 78 1', 'K 1 78 0', 'E 1 16 1', 'E 1 16 -1'])

    def test_rejects_malformed_records(self):
        bad = [b'', b'X 1 2 3', b'K 1 78', b'K 1 78 2', b'K 1 78 1 9',
               b'E 1 16', b'E a 16 1', b'E 1 16 99999999999', b'K1 78 1x']
        out = self.run_parser(b'\n'.join(bad) + b'\n')
        self.assertEqual(out[:len(bad)], ['bad'] * len(bad))

    def test_key_message(self):
        lines = self.run_provider('plain', connect(KEYPANEL_UUID, 0x1234)
                                  + b'K 1 78 1\n')
        self.assertEqual(lines, [
            'send 0d0050006400c8', 'send 071234',
            'KP CONNECT: the HMI opened DSIKeyPanel',
            'send 0612340026' '00000001' '0000004e' '00000001' '00000064'
            '00000001', 'KP input K 1 78 1'])

    def test_records_need_an_open_service(self):
        self.assertEqual(self.run_provider('plain', b'K 1 78 1\n'),
                         ['KP bad input record'])

    def test_clamp_15_on_for_each_kind_of_subscription(self):
        clamp = 'send 0612350010' '0001010100' '00000081'
        for call, answered in (
                ('0009', True),
                ('000a' '00' '00000002' '00000003' '00000004', True),
                ('000a' '00' '00000001' '00000003', False),
                ('000b' '00000004', True), ('000b' '00000005', False),
                ('0005', False)):
            lines = self.run_provider('plain', connect(POWER_UUID, 0x1235)
                                      + f'msg 060065{call}\n'.encode())
            self.assertEqual(lines[0], 'send 0d0050006500c9')
            self.assertEqual(lines[3:], [clamp, 'KP sent clamp 15 on']
                             if answered else [], call)

    def test_extra_service(self):
        data = (connect(KEYPANEL_UUID, 0x1234) + connect(EXTRA_UUID, 0x1236)
                + b'msg 0600660007000000ff\nX -3\nK 1 78 0\nY 1\n')
        lines = self.run_provider('extra', data)
        self.assertEqual(lines[3], 'send 0d0050006600ca')
        self.assertEqual(lines[6:9], ['send 061236000800000100',
                                      'send 0612360009fd', 'X -3'])
        self.assertEqual(lines[10:], ['KP input K 1 78 0',
                                      'KP bad input record'])

    def test_registers_every_service(self):
        # Accept the connection (4), ask for the agent (3), confirm it (7).
        agent = '78a07e56255a43098bdeb1e1c73bc71c'
        data = f'msg 0400000009\nmsg 0300000008{agent}\nmsg 070002\n'
        # Only the link that dialed the broker registers.
        self.assertEqual(self.run_provider('extra', data.encode()),
                         ['send 0400080002'])
        self.assertEqual(self.run_provider(
            'extra', b'dialed\n' + data.encode())[-3:],
            [f'KP registered {name} with the broker'
             for name in ('DSIKeyPanel', 'DSIPowerManagement', 'Extra')])

    @unittest.skipUnless(shutil.which('ld.lld') and shutil.which('clang'),
                         'needs clang and ld.lld')
    def test_guest_build(self):
        out = Path(self.work.name) / 'guest'
        for sources in ([], [str(Path(self.work.name) / 'extra.c')]):
            run = subprocess.run(['sh', str(HERE / 'keypanel/build.sh'),
                                  str(out), *sources], capture_output=True,
                                 text=True)
            if 'unable to create target' in run.stderr:
                self.skipTest('clang has no ARM target')
            self.assertEqual(run.returncode, 0, run.stderr)
            self.assertEqual([p.name for p in out.iterdir()],
                             ['keypanel.so'])
            library = (out / 'keypanel.so').read_bytes()
            self.assertEqual(library[:5], b'\x7fELF\x01')
            # The guest has no compiler support library.
            self.assertNotIn(b'__aeabi', library)
            self.assertEqual(b'Extra\0' in library, bool(sources))

    def test_tolerates_spaces_and_carriage_return(self):
        self.assertEqual(self.run_parser(b'E  1 16  -3 \r\n')[0], 'E 1 16 -3')


class MediaTest(unittest.TestCase):
    def test_entry_runs_after_the_sleep_same_length(self):
        self.assertEqual(len(emu_keypanel.NEW), len(emu_keypanel.OLD))
        part = bytearray(b'\0' * 64 + DSISTARTUP + b'\0' * 64)
        at = emu_keypanel.patch_system(part)
        self.assertEqual(at, 64 + DSISTARTUP.index(emu_keypanel.COMMENT))
        self.assertEqual(len(part), 64 + len(DSISTARTUP) + 64)
        dsi = parse(bytes(part[64:64 + len(DSISTARTUP)]))
        block = dsi['on_startup_normal'][0]['commands']
        self.assertEqual(block[0], {'cmd': 'sleep', 'timeout': 26000,
                                    'blocking': True})
        self.assertEqual(block[1], {'cmd': 'system-call',
                                    'commandline': 'sh /mnt/ols/kp/run.sh &'})
        self.assertEqual(block[2]['app'], 'trdevapp')

    def test_patch_disk(self):
        part = b'\0' * 64 + DSISTARTUP + b'\0' * 64
        with tempfile.NamedTemporaryFile() as disk:
            disk.write(b'\xff' * 512 + part + b'\xff' * 512)
            disk.flush()
            at = emu_keypanel.patch_disk(disk.name, 512, len(part))
            data = Path(disk.name).read_bytes()
        self.assertEqual(data[at:at + len(emu_keypanel.NEW)],
                         emu_keypanel.NEW)
        self.assertEqual(data[:512], b'\xff' * 512)
        self.assertEqual(data[512 + len(part):], b'\xff' * 512)

    def test_refuses_missing_or_repeated(self):
        with self.assertRaises(SystemExit):
            emu_keypanel.patch_system(bytearray(b'nothing here'))
        with self.assertRaises(SystemExit):
            emu_keypanel.patch_system(bytearray(DSISTARTUP * 2))

    def test_run_script(self):
        script = emu_keypanel.RUN_SH.decode()
        self.assertIn('-u3 0x16440000', script)
        self.assertIn('lo0 alias 10.0.0.15', script)
        self.assertIn('lo0 alias 10.0.0.16', script)
        self.assertTrue(script.rstrip().endswith(
            'LD_PRELOAD=/mnt/ols/kp/keypanel.so /bin/uname'))

    def test_ols_image_holds_provider(self):
        with tempfile.TemporaryDirectory() as work:
            lib = Path(work) / 'keypanel.so'
            lib.write_bytes(b'\x7fELF' + bytes(range(256)) * 4)
            image = Path(work) / 'ols.qnx6'
            prepare.empty_qnx6(
                image, 16, lambda root: emu_keypanel.stage(root, lib))
            fs = qnx6_read.Qnx6(str(image), 0)
            self.addCleanup(fs.f.close)
            kp = dict(fs.listdir(1))['kp']
            files = dict(fs.listdir(kp))
            self.assertEqual(fs.read_file(files['keypanel.so']),
                             lib.read_bytes())
            self.assertEqual(fs.read_file(files['run.sh']),
                             emu_keypanel.RUN_SH)
            self.assertEqual(fs.inode(files['run.sh'])['mode'], 0o100755)


if __name__ == '__main__':
    unittest.main()
