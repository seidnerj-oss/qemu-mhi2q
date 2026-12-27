#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (c) 2026 seidnerj
"""Inventory Adreno (GL_Z400_BINARY_AMD, 0x8740) program binaries in a firmware tree.

Each blob starts with its own total length, a checksum word, then 6, 14, 2.
Writes each unique blob to <out>/<sha256-prefix>.bin and prints where it was
found. The blobs are firmware data: keep <out> outside the repository.

usage: scan_program_binaries.py <extracted-firmware-root> <out-dir>
"""
import sys, re, struct, hashlib
from pathlib import Path
root = Path(sys.argv[1]); out = Path(sys.argv[2]); out.mkdir(exist_ok=True)
pat = re.compile(rb'(?s)(....)(....)\x06\x00\x00\x00\x0e\x00\x00\x00\x02\x00\x00\x00')
seen = {}
for p in root.rglob('*'):
    if not p.is_file() or p.stat().st_size < 1024: continue
    d = p.read_bytes()
    if d[:4] != b'\x7fELF' and not p.suffix in ('.bin', '.kzb'): continue
    for m in pat.finditer(d):
        n = struct.unpack('<I', m.group(1))[0]
        if 256 <= n <= 65536 and m.start() + n <= len(d):
            blob = d[m.start():m.start()+n]
            h = hashlib.sha256(blob).hexdigest()[:12]
            seen.setdefault(h, []).append((str(p.relative_to(root)), hex(m.start()), n))
            (out / f'{h}.bin').write_bytes(blob)
for h, locs in sorted(seen.items(), key=lambda x: x[1][0]):
    print(h, locs[0][2], '; '.join(f'{a}@{b}' for a, b, _ in locs))
print(len(seen), 'unique program binaries')
