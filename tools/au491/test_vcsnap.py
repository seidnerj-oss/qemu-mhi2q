#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (c) 2026 seidnerj
"""Checks of vcsnap.py against a stand-in for QEMU that speaks QMP.
Run: python3 -m pytest tools/au491"""
import json
import subprocess
import sys
import tempfile
from pathlib import Path

import pytest

VCSNAP = Path(__file__).resolve().parent / 'vcsnap.py'
# Logs its arguments, answers QMP, writes a file for migrate, and changes the
# eMMC image it runs on, as a guest would.
FAKE_QEMU = '''#!%s
import json, os, socket, sys
args = sys.argv[1:]
here = os.path.dirname(os.path.abspath(__file__))
with open(here + '/runs', 'a') as f:
    f.write(json.dumps(args) + '\\n')
value = lambda key: args[args.index(key) + 1]
emmc = [a for a in args if a.startswith('if=sd')][0].split('file=')[1]
with open(emmc, 'a') as f:
    f.write('+session')
with open(value('-serial')[5:], 'w') as f:
    f.write('ready\\n')
status = 'paused' if '-incoming' in args else 'running'
s = socket.socket(socket.AF_UNIX)
s.bind(value('-qmp')[5:].split(',')[0])
s.listen(1)
while True:
    c = s.accept()[0].makefile('rwb')
    send = lambda m: (c.write(json.dumps(m).encode() + b'\\n'), c.flush())
    send({'QMP': {}})
    for line in c:
        m = json.loads(line)
        reply = {}
        if m['execute'] == 'migrate':
            open(m['arguments']['uri'][5:], 'w').write('state')
        elif m['execute'] == 'query-migrate':
            reply = {'status': 'completed'}
        elif m['execute'] == 'query-status':
            reply = {'status': status}
        send({'return': reply})
        if m['execute'] == 'quit':
            sys.exit()
''' % sys.executable


@pytest.fixture
def setup():
    # Not tmp_path: a Unix socket path must stay under 104 bytes.
    with tempfile.TemporaryDirectory(dir='/tmp') as work:
        work = Path(work)
        (work / 'qemu').write_text(FAKE_QEMU)
        (work / 'qemu').chmod(0o755)
        for name in ('bios', 'nor', 'emmc'):
            (work / name).write_text(name)
        (work / 'guest/lib').mkdir(parents=True)
        (work / 'guest/lib/a.so').write_text('library')
        yield work
        run(work, 'down')


def run(work, command, *extra, accel='tcg', timeout='20',
        probe='grep -q ready console-boot.log'):
    args = [command, '--dir', work / 'snap']
    if command != 'down':
        args += ['--qemu', work / 'qemu', '--qmp-sock', work / 'q', '--accel', accel,
                 '--probe', probe, '--ready-timeout', timeout]
    if command == 'up':
        args += ['--bios', work / 'bios', '--nor', work / 'nor', '--emmc', work / 'emmc',
                 '--guest-files', work / 'guest']
    if extra:
        args += ['--', *extra]
    return subprocess.run([sys.executable, str(VCSNAP), *map(str, args)],
                          capture_output=True, text=True)


def runs(work):
    return [json.loads(line) for line in (work / 'runs').read_text().splitlines()]


def test_up_boots_once_and_restores_after_that(setup):
    first = run(setup, 'up', '-serial', 'null')
    assert first.returncode == 0, first.stderr
    assert json.loads(first.stdout)['pid']
    assert ['-incoming' in args for args in runs(setup)] == [False, True]
    assert all('-serial null' in ' '.join(args) for args in runs(setup))
    # The session wrote to its own clone, not to the snapshot or the input.
    snap = setup / 'snap'
    assert (setup / 'emmc').read_text() == 'emmc'
    assert (snap / 'snap/emmc.img').read_text() == 'emmc+session'
    assert (snap / 'run/emmc.img').read_text() == 'emmc+session+session'
    assert run(setup, 'up', '-serial', 'null').returncode == 0
    assert len(runs(setup)) == 3 and '-incoming' in runs(setup)[2]
    assert (snap / 'run/emmc.img').read_text() == 'emmc+session+session'


@pytest.mark.parametrize('change', ['nor', 'guest/lib/a.so'])
def test_up_boots_again_when_an_input_changed(setup, change):
    assert run(setup, 'up').returncode == 0
    (setup / change).write_text('changed')
    assert run(setup, 'up').returncode == 0
    assert ['-incoming' in args for args in runs(setup)] == [False, True, False, True]


def test_resume_needs_no_inputs_but_the_same_qemu(setup):
    assert run(setup, 'resume').returncode != 0
    assert run(setup, 'up').returncode == 0
    for name in ('bios', 'nor', 'emmc', 'guest/lib/a.so'):
        (setup / name).unlink()
    resumed = run(setup, 'resume')
    assert resumed.returncode == 0, resumed.stderr
    assert str(setup / 'snap/snap/guest') in ' '.join(runs(setup)[-1])
    assert run(setup, 'resume', accel='tcg,thread=single').returncode != 0
    assert run(setup, 'resume', '-serial', 'null').returncode != 0
    (setup / 'qemu').write_text(FAKE_QEMU + '# another build')
    assert run(setup, 'resume').returncode != 0


def test_up_fails_when_the_probe_never_succeeds(setup):
    result = run(setup, 'up', timeout='1', probe='false')
    assert result.returncode != 0 and 'not ready after 1 s' in result.stderr
    assert not (setup / 'snap/snap/meta.json').exists()
