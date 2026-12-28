# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (c) 2026 seidnerj
"""Tests for run.sh, with a stand-in for QEMU that prints its arguments.

Run: python3 -m unittest tools/pioneer-gemini/test_run.py
"""
import subprocess
import tempfile
import unittest
from pathlib import Path

RUN = Path(__file__).resolve().parent / 'run.sh'


class RunTest(unittest.TestCase):
    def setUp(self):
        work = tempfile.TemporaryDirectory()
        self.addCleanup(work.cleanup)
        self.work = Path(work.name)
        (self.work / 'mtdparts.txt').write_text('mtdparts=x:-(all)\n')
        self.qemu = self.work / 'qemu'
        self.qemu.write_text('#!/bin/sh\nprintf "%s\\n" "$@"\n')
        self.qemu.chmod(0o755)

    def args(self, *options, extra=()):
        run = subprocess.run([RUN, *options, self.qemu, self.work, *extra],
                             check=True, capture_output=True, text=True)
        return run.stdout.splitlines()

    @staticmethod
    def values(args, option):
        return [args[i + 1] for i, arg in enumerate(args) if arg == option]

    def test_default(self):
        args = self.args(extra=['-serial', 'null'])
        self.assertEqual(self.values(args, '-serial'), ['mon:stdio', 'null'])
        self.assertNotIn('-chardev', args)
        self.assertTrue(self.values(args, '-append')[0]
                        .endswith(' mtdparts=x:-(all)'))

    def test_append_repeats_and_comes_last(self):
        args = self.args('--append', 'a=1 b', '--append', 'c')
        self.assertTrue(self.values(args, '-append')[0]
                        .endswith(' mtdparts=x:-(all) a=1 b c'))

    def test_console_socket(self):
        args = self.args('--console-sock', '/tmp/a b')
        self.assertEqual(self.values(args, '-serial'), ['chardev:con0'])
        self.assertEqual(self.values(args, '-monitor'), ['stdio'])
        self.assertEqual(self.values(args, '-chardev'), [
            'socket,id=con0,path=/tmp/a b,server=on,wait=off,'
            'logfile=/dev/stdout,logappend=on'])

    def test_mcu_socket_is_uart1(self):
        mcu = 'socket,id=mcu0,path=/tmp/m,server=on,wait=off'
        args = self.args('--mcu-sock', '/tmp/m', extra=['-serial', 'null'])
        self.assertEqual(self.values(args, '-serial'),
                         ['mon:stdio', 'chardev:mcu0', 'null'])
        self.assertEqual(self.values(args, '-chardev'), [mcu])
        args = self.args('--mcu-sock', '/tmp/m', '--console-sock', '/tmp/c')
        self.assertEqual(self.values(args, '-serial'),
                         ['chardev:con0', 'chardev:mcu0'])

    def test_bad_usage(self):
        for args in ([], ['--append'], ['--append', 'x', self.qemu],
                     ['--other', 'x', self.qemu, self.work]):
            run = subprocess.run([RUN, *args], capture_output=True, text=True)
            self.assertEqual(run.returncode, 2)
            self.assertIn('usage:', run.stderr)


if __name__ == '__main__':
    unittest.main()
