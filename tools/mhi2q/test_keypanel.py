# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (c) 2026 seidnerj
"""Tests for --emu-keypanel: python3 -m unittest tools/mhi2q/test_keypanel.py

Covers the host CLI (keypanel_input.py), the input record format as the
guest provider parses it (keypanel/keypanel.c built for the host with
-DKP_PARSER_TEST), and the media changes (emu_keypanel.py, prepare.py).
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


@unittest.skipUnless(shutil.which('cc'), 'needs a host C compiler')
class GuestParserTest(unittest.TestCase):
    """The provider's parser accepts what the CLI sends, and nothing else."""

    @classmethod
    def setUpClass(cls):
        cls.work = tempfile.TemporaryDirectory()
        cls.parser = Path(cls.work.name) / 'kpparse'
        subprocess.run(['cc', '-DKP_PARSER_TEST', '-Wall', '-Werror', '-o',
                        str(cls.parser), str(HERE / 'keypanel/keypanel.c')],
                       check=True)

    @classmethod
    def tearDownClass(cls):
        cls.work.cleanup()

    def run_parser(self, data):
        return subprocess.run([str(self.parser)], input=data, check=True,
                              capture_output=True).stdout.decode().split('\n')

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
