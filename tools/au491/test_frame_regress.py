#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (c) 2026 seidnerj
"""Checks of the screendump tools (needles.py, motion_sheet.py, qmp_shots.py,
frame_regress.py) on drawn pictures. Run: python3 -m pytest tools/au491"""
import json
import math
import socket
import subprocess
import sys
import tempfile
import threading
from pathlib import Path

import pytest

pytest.importorskip('PIL')
from PIL import Image, ImageDraw  # noqa: E402

HERE = Path(__file__).resolve().parent
sys.path.insert(0, str(HERE))
import frame_regress  # noqa: E402
import needles  # noqa: E402

SPEC = {'dials': {
    'reference': 'good.png',
    'frame_at': {'clock': '08:05:00'},
    'console_min': {'frame drawn': 3},
    'console_absent': ['signals failure'],
    'manifest': {'EMMC': 'ab12'},
    'regions': {
        'label': {'kind': 'match', 'box': [600, 200, 700, 240], 'max_diff': 4},
        'gear': {'kind': 'nonempty', 'box': [600, 300, 700, 360], 'level': 160, 'min_pixels': 200},
        'banner': {'kind': 'not_red', 'box': [425, 42, 1015, 82], 'level': 160, 'max_red': 0.3,
                   'min_bright': 300},
        'speed': {'kind': 'needle', 'dial': 'speed', 'angles': [-20, 60], 'tol': 2},
        'rpm': {'kind': 'needle', 'dial': 'rpm', 'range': [20, 40]}}}}


def picture(speed=-20, rpm=30, shift=0):
    im = Image.new('RGB', (1440, 540))
    d = ImageDraw.Draw(im)
    for dial, degrees in (('speed', speed), ('rpm', rpm)):
        cx, cy = needles.DIALS[dial]
        x, y = (-math.cos(math.radians(degrees)), -math.sin(math.radians(degrees)))
        d.line([(cx + 150 * x, cy + 150 * y), (cx + 260 * x, cy + 260 * y)],
               fill=(230, 20, 20), width=5)
    for x in range(600, 700, 20):
        d.rectangle((x + shift, 205, x + 8 + shift, 235), fill='white')
    d.rectangle((630, 310, 670, 350), fill='white')
    d.rectangle((500, 50, 900, 60), fill='white')
    return im


def make_run(path, im, console='', clock='08:06:00'):
    path.mkdir()
    (path / 'good.png').write_bytes(b'')
    picture().save(path / 'good.png')
    (path / 'spec.json').write_text(json.dumps(SPEC))
    early = '08:01:00.000 boot\n'
    text = early + 'frame drawn\n' * 3 + f'{clock}.000 app\n' + console
    (path / 'console.log').write_text(text)
    (path / 'shots.log').write_text(f'shot 100 at 100.1s console_bytes {len(early)} {{}}\n'
                                    f'shot 300 at 300.1s console_bytes {len(text)} {{}}\n')
    (path / 'manifest.txt').write_text('EMMC ' + 'ab12'.ljust(64, '0') + '\n')
    Image.new('RGB', (1440, 540)).save(path / 's-100.png')
    im.save(path / 's-300.png')
    return path


def failed(run):
    return {name for name, ok, _ in frame_regress.run_checks(run, run / 'spec.json', 'dials') if not ok}


def test_needle_angles():
    for degrees in (-40, 0, 90, 150):
        im = picture(speed=degrees)
        got, _ = needles.angle(im.load(), *im.size, *needles.DIALS['speed'])
        assert abs(needles.unwrap(got) - degrees) < 2
    assert needles.angle(Image.new('RGB', (1440, 540)).load(), 1440, 540, 280, 290)[0] is None


def test_good_frames_pass(tmp_path):
    assert failed(make_run(tmp_path / 'same', picture())) == set()
    assert failed(make_run(tmp_path / 'moved', picture(speed=60, rpm=22, shift=1))) == set()


def test_each_fault_fails_its_own_check(tmp_path):
    def blank(box, color='black'):
        im = picture()
        ImageDraw.Draw(im).rectangle(box, fill=color)
        return im
    for name, im, want in (
            ('label', blank((600, 200, 700, 240)), {'label'}),
            ('gear', blank((600, 300, 700, 360)), {'gear'}),
            ('banner', blank((425, 42, 1015, 82), (200, 20, 20)), {'banner'}),
            ('speed', picture(speed=20), {'speed'}),
            ('rpm', picture(rpm=60), {'rpm'})):
        assert failed(make_run(tmp_path / name, im)) == want, name
    run = make_run(tmp_path / 'log', picture(), console='signals failure\n')
    (run / 'manifest.txt').write_text('EMMC ' + '0' * 64 + '\n')
    assert failed(run) == {'console signals failure', 'manifest EMMC'}


def test_exit_status(tmp_path):
    def status(run):
        return subprocess.run([sys.executable, str(HERE / 'frame_regress.py'), str(run),
                               str(run / 'spec.json'), 'dials'], capture_output=True).returncode
    assert status(make_run(tmp_path / 'good', picture())) == 0
    assert status(make_run(tmp_path / 'bad', picture(speed=20))) == 1
    assert status(make_run(tmp_path / 'early', picture(), clock='08:04:59')) == 4


def test_motion_sheet(tmp_path):
    run = make_run(tmp_path / 'run', picture())
    subprocess.run([sys.executable, str(HERE / 'motion_sheet.py'), str(run), str(tmp_path / 'o.png'),
                    '200', '400', str(tmp_path / 'o.csv')], check=True, capture_output=True)
    header, row = (tmp_path / 'o.csv').read_text().split()
    t, rpm, speed = map(float, row.split(','))
    assert t == 300 and abs(rpm - 30) < 2 and abs(speed + 20) < 2
    assert Image.open(tmp_path / 'o.png').size == (4 * 480, 250)


def test_qmp_shots(tmp_path):
    (tmp_path / 'console.log').write_text('12345')
    with tempfile.TemporaryDirectory(dir='/tmp') as short:
        path = short + '/q'
        server = socket.socket(socket.AF_UNIX)
        server.bind(path)
        server.listen(1)
        commands = []

        def qemu():
            f = server.accept()[0].makefile('rwb', buffering=0)
            f.write(b'{"QMP": {}}\n')
            for line in f:
                m = json.loads(line)
                commands.append(m['execute'])
                if m['execute'] == 'screendump':
                    Image.new('RGB', (4, 2), 'red').save(m['arguments']['filename'])
                f.write(b'{"event": "X"}\n{"return": {}}\n')

        threading.Thread(target=qemu, daemon=True).start()
        out = subprocess.run([sys.executable, str(HERE / 'qmp_shots.py'), path, '0', str(tmp_path), '7', '3'],
                             check=True, capture_output=True, text=True).stdout
    assert commands == ['qmp_capabilities', 'screendump', 'screendump', 'quit']
    assert 'console_bytes 5' in out and out.startswith('shot 3 at ')
    assert Image.open(tmp_path / 's-7.png').getpixel((0, 0)) == (255, 0, 0)
    assert not (tmp_path / 's-7.ppm').exists()
