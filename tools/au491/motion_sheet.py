#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (c) 2026 seidnerj
"""Measure needles in a run's frames and build a contact sheet.

usage: motion_sheet.py <run dir> <out.png> <first s> <last s> <csv out>
Frames are <run dir>/s-<t>.png, as qmp_shots.py writes them. For each frame in [first, last] the sheet
shows a crop of both dials (gear letter, digital speed, needles) labelled
with t and both needle angles (degrees clockwise from 9 o'clock). The CSV has one row per frame. Needs Pillow.
"""
import csv
import glob
import os
import sys

from PIL import Image, ImageDraw, ImageFont

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from needles import DIALS, angle, unwrap  # noqa: E402


def main():
    run, out, first, last, csv_out = sys.argv[1], sys.argv[2], int(sys.argv[3]), int(sys.argv[4]), sys.argv[5]
    shots = []
    for p in glob.glob(os.path.join(run, 's-*.png')):
        t = int(os.path.basename(p)[2:-4])
        if first <= t <= last:
            shots.append((t, p))
    shots.sort()
    font = ImageFont.load_default()
    rows, tiles = [], []
    for t, p in shots:
        im = Image.open(p).convert('RGB')
        px, (w, h) = im.load(), im.size
        ra, _ = angle(px, w, h, *DIALS['rpm'])
        sa, _ = angle(px, w, h, *DIALS['speed'])
        ra, sa = unwrap(ra), unwrap(sa)
        rows.append((t, ra, sa))
        left = im.crop((40, 60, 520, 520))
        right = im.crop((920, 60, 1400, 520))
        tile = Image.new('RGB', (480, 250), 'black')
        tile.paste(left.resize((240, 230)), (0, 20))
        tile.paste(right.resize((240, 230)), (240, 20))
        d = ImageDraw.Draw(tile)
        shown = ['-' if a is None else f'{a:.0f}' for a in (ra, sa)]
        label = f't={t}s  rpm needle {shown[0]} deg  speed needle {shown[1]} deg'
        d.text((4, 4), label, fill='yellow', font=font)
        tiles.append(tile)
    cols = 4
    sheet = Image.new('RGB', (cols * 480, ((len(tiles) + cols - 1) // cols) * 250), 'black')
    for i, tile in enumerate(tiles):
        sheet.paste(tile, ((i % cols) * 480, (i // cols) * 250))
    sheet.save(out, optimize=True)
    with open(csv_out, 'w', newline='') as f:
        wr = csv.writer(f)
        wr.writerow(['t_s', 'rpm_needle_deg', 'speed_needle_deg'])
        for t, ra, sa in rows:
            wr.writerow([t, '' if ra is None else f'{ra:.1f}', '' if sa is None else f'{sa:.1f}'])
    print(f'{len(tiles)} frames -> {out}')


if __name__ == '__main__':
    main()
