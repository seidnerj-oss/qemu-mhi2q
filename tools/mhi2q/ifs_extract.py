# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (c) 2026 seidnerj
"""Extract one file from an imagefs in a QNX IFS file.

usage: ifs_extract.py <ifs> <startup-header-offset> <path-in-image> <out>
The offset is the one ifs_list.py prints; parsing lives there too. Untrusted input: parses bytes only."""
import hashlib
import os
import sys

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from ifs_list import images, entries  # noqa: E402

src, base, want, out = sys.argv[1], int(sys.argv[2], 0), sys.argv[3], sys.argv[4]
d = open(src, "rb").read()
img = next((img for off, img in images(d) if off == base), None)
if img is None:
    sys.exit(f"no imagefs behind a startup header at {base:#x}")
print("imagefs bytes", len(img), img[:7])
for kind, name, size, data in entries(img):
    if kind == "F" and name == want:
        open(out, "wb").write(data)
        print(name, size, hashlib.sha256(data).hexdigest())
        break
else:
    sys.exit(f"{want} not found")
