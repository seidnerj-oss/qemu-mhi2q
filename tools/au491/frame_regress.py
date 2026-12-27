#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (c) 2026 seidnerj
"""Check screendumps of an mhi2-au491 run against a reference picture.

usage: frame_regress.py <run dir> <spec.json> <entry>

<run dir> holds s-<t>.png frames and shots.log (qmp_shots.py), console.log
(the guest's serial log) and, if the entry checks it, manifest.txt with lines
"<NAME> <sha256>". References are pictures of the firmware's screens, so none
are included: make your own from a run you looked at, and keep them private.

An entry of <spec.json>:
  "reference": "good.png"                relative to the spec
  "frame": "s-560.png"                   the frame to check, and/or
  "frame_at": {"clock": "08:05:00"}      the guest log clock it must have
                                         reached; alone, the first such frame
  "console_min": {"<regex>": 10}         optional: at least this many matches
  "console_absent": ["<regex>"]          optional: no match
  "manifest": {"EMMC": "<sha256 prefix>"}  optional: the inputs of the run
  "regions": {"<name>": {"kind": ..., "box": [x0, y0, x1, y1], ...}}
Kinds:
  match     like the reference: "max_diff", the mean gray difference
  nonempty  "min_pixels" pixels of at least "level"
  not_red   at most "max_red" of the box red, "min_bright" pixels of "level"
  needle    no box; "dial" speed or rpm, and "range": [lo, hi] degrees, or
            "angles": [...] with "tol"

GL output varies a little between hosts and runs, so regions are compared
at the best offset within +/-SHIFT pixels, never by a hash of the frame.
Prints one PASS or FAIL line per check. Exits 1 if any check fails, 4 if no
frame got far enough to be checked. Needs Pillow.
"""
import json
import re
import sys
from pathlib import Path

from PIL import Image

sys.path.insert(0, str(Path(__file__).resolve().parent))
from needles import DIALS, angle, unwrap  # noqa: E402

SHIFT = 2


def gray(im, box):
    return im.convert('L').crop(box)


def crop_diff(im, ref, box):
    """Mean |im - ref| over box, minimized over shifts of im by +/-SHIFT px."""
    want = gray(ref, box).tobytes()
    best = 255.0
    for dy in range(-SHIFT, SHIFT + 1):
        for dx in range(-SHIFT, SHIFT + 1):
            got = gray(im, (box[0] + dx, box[1] + dy, box[2] + dx, box[3] + dy)).tobytes()
            best = min(best, sum(abs(a - b) for a, b in zip(got, want)) / len(want))
    return best


def red_fraction(im, box):
    b = im.convert('RGB').crop(box).tobytes()
    px = zip(b[0::3], b[1::3], b[2::3])
    red = sum(1 for r, g, bl in px if r > 150 and r - max(g, bl) > 80)
    return red / (len(b) // 3)


def bright_pixels(im, box, level):
    return sum(1 for v in gray(im, box).tobytes() if v >= level)


def check_region(im, ref, c):
    kind, box = c['kind'], c.get('box')
    if kind == 'match':
        d = crop_diff(im, ref, box)
        return d <= c['max_diff'], f'mean diff {d:.1f} (max {c["max_diff"]})'
    if kind == 'nonempty':
        n = bright_pixels(im, box, c['level'])
        return n >= c['min_pixels'], f'{n} px >= {c["level"]} (min {c["min_pixels"]})'
    if kind == 'not_red':
        f = red_fraction(im, box)
        n = bright_pixels(im, box, c['level'])
        ok = f <= c['max_red'] and n >= c['min_bright']
        return ok, f'red {f:.2f} (max {c["max_red"]}), {n} bright px (min {c["min_bright"]})'
    if kind == 'needle':
        a, n = angle(im.convert('RGB').load(), im.width, im.height, *DIALS[c['dial']])
        if a is None:
            return False, f'no needle found ({n} red px)'
        a = unwrap(a)
        if 'angles' in c:
            ok = min(abs(a - want) for want in c['angles']) <= c['tol']
            return ok, f'{a:.1f} deg (want one of {c["angles"]} +/- {c["tol"]})'
        lo, hi = c['range']
        return lo <= a <= hi, f'{a:.1f} deg (want {lo}..{hi})'
    raise ValueError(f'unknown check kind {kind}')


def check_console(run, entry):
    console = (run / 'console.log').read_text(errors='replace')
    out = []
    for pattern, least in entry.get('console_min', {}).items():
        n = len(re.findall(pattern, console))
        out.append((f'console {pattern}', n >= least, f'{n} (min {least})'))
    for pattern in entry.get('console_absent', []):
        n = len(re.findall(pattern, console))
        out.append((f'console {pattern}', n == 0, f'{n} (want 0)'))
    return out


def check_manifest(run, want):
    text = (run / 'manifest.txt').read_text() if want else ''
    out = []
    for name, prefix in want.items():
        m = re.search(rf'^{re.escape(name)}\s+([0-9a-f]{{64}})', text, re.M)
        got = m.group(1)[:len(prefix)] if m else 'absent'
        out.append((f'manifest {name}', got == prefix, f'{got} (want {prefix})'))
    return out


CLOCK = re.compile(rb'^(\d\d:\d\d:\d\d)\.\d{3} ', re.M)


def shot_clocks(run):
    """{shot second: guest log clock 'HH:MM:SS' or None} for each screendump.
    The same wall second catches the guest at different stages from run to
    run, so frames are judged by the last log time before the shot."""
    console = (run / 'console.log').read_bytes()
    shots = (run / 'shots.log').read_text()
    out = {}
    for m in re.finditer(r'^shot (\d+) at [\d.]+s console_bytes (\d+)', shots, re.M):
        clocks = CLOCK.findall(console[:int(m.group(2))])
        out[int(m.group(1))] = clocks[-1].decode() if clocks else None
    return out


def pick_frame(run, entry):
    """The frame to judge and a progress result; no frame if the run fell
    short of 'frame_at' (an element can be missing only because it has not
    been drawn yet)."""
    frame = entry.get('frame')
    want = entry.get('frame_at', {}).get('clock')
    if not want:
        return frame, ('progress', True, f'{frame}: no clock asked for')
    clocks = shot_clocks(run)
    for t in sorted(clocks):
        if clocks[t] and clocks[t] >= want and frame in (None, f's-{t}.png'):
            return f's-{t}.png', ('progress', True, f's-{t}: log clock {clocks[t]} >= {want}')
    return None, ('progress', False, f'{frame or "every shot"} is before log clock {want} (shots: {clocks})')


def run_checks(run, spec_path, entry_name):
    spec = json.loads(Path(spec_path).read_text())
    entry = spec[entry_name]
    base = Path(spec_path).resolve().parent
    frame, progress = pick_frame(run, entry)
    if frame is None:
        return [progress]
    im = Image.open(run / frame)
    ref = Image.open(base / entry['reference'])
    if im.size != ref.size:
        return [('frame size', False, f'{im.size} vs reference {ref.size}')]
    results = [progress] + check_console(run, entry) + check_manifest(run, entry.get('manifest', {}))
    for name, c in entry['regions'].items():
        ok, why = check_region(im, ref, c)
        results.append((name, ok, why))
    return results


def main():
    if len(sys.argv) != 4:
        sys.exit('usage: frame_regress.py <run dir> <spec.json> <entry>')
    results = run_checks(Path(sys.argv[1]), sys.argv[2], sys.argv[3])
    for name, ok, why in results:
        print(f'{"PASS" if ok else "FAIL"}  {name}: {why}')
    failed = [name for name, ok, _ in results if not ok]
    print(f'{len(results) - len(failed)}/{len(results)} checks passed')
    if failed == ['progress']:
        print('result: no frame got far enough to be checked')
        sys.exit(4)
    sys.exit(1 if failed else 0)


if __name__ == '__main__':
    main()
