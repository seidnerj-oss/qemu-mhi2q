#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (c) 2026 seidnerj
"""Measure the needle angles in screendumps of the mhi2-au491 dials.

usage: needles.py <png>...
Prints, per frame: rpm-needle angle and speed-needle angle in degrees
(0 = pointing left, increasing clockwise), and the red pixel count used.
A needle is the red stroke in an annulus around each dial's hub. Needs Pillow.
"""
import math
import sys

from PIL import Image

DIALS = {'rpm': (280, 290), 'speed': (1160, 290)}
R_IN, R_OUT = 140, 270


def angle(px, w, h, cx, cy):
    hits = []
    # y >= 95 skips the red line under the top banner.
    for y in range(max(95, cy - R_OUT), min(h, cy + R_OUT)):
        for x in range(max(0, cx - R_OUT), min(w, cx + R_OUT)):
            d = math.hypot(x - cx, y - cy)
            if not R_IN <= d <= R_OUT:
                continue
            r, g, b = px[x, y][:3]
            if r > 170 and g < 110 and b < 110 and r - g > 90:
                # 0 deg = left (9 o'clock), clockwise positive (screen y down)
                hits.append((math.degrees(math.atan2(y - cy, x - cx)) - 180) % 360)
    if len(hits) < 15:
        return None, len(hits)
    hits.sort()
    return hits[len(hits) // 2], len(hits)


def unwrap(a):
    """angle() moved to -90..270, so that a needle near its rest is negative."""
    return None if a is None else (a + 90) % 360 - 90


def main():
    for p in sys.argv[1:]:
        im = Image.open(p).convert('RGB')
        px, (w, h) = im.load(), im.size
        out = []
        for name, (cx, cy) in DIALS.items():
            a, n = angle(px, w, h, cx, cy)
            out.append(f'{name} {"-" if a is None else f"{a:6.1f}"} ({n:4d}px)')
        print(p.rsplit('/', 1)[-1], '  '.join(out))


if __name__ == '__main__':
    main()
