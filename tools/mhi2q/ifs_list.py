# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (c) 2026 seidnerj
"""List every imagefs in a QNX IFS file: startup header + LZO1X or UCL (NRV2B) blocks, or a raw imagefs.

usage: ifs_list.py <ifs>
Prints each startup header found, then one line per directory entry: F <size> <path> / D <path> /
L <path> -> <target>. LZO needs liblzo2; UCL is decoded in Python. Untrusted input: parses bytes only."""
import ctypes
import struct
import sys
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent.parent / "mhi2"))
from lzo_library import load_lzo2  # noqa: E402

STARTUP_MAGIC = b"\xeb\x7e\xff\x00"
S_IFMT, S_IFREG, S_IFDIR, S_IFLNK = 0o170000, 0o100000, 0o040000, 0o120000
# startup_header.flags1 compression field (QNX startup.h): 0x04 zlib, 0x08 LZO, 0x0c UCL.
COMPRESS_MASK, COMPRESS_LZO, COMPRESS_UCL = 0x1C, 0x08, 0x0C


def lzo1x(block):
    lib = load_lzo2()
    buf = ctypes.create_string_buffer(1 << 20)
    ol = ctypes.c_size_t(1 << 20)
    r = lib.lzo1x_decompress_safe(block, ctypes.c_size_t(len(block)), buf, ctypes.byref(ol), None)
    if r != 0:
        raise ValueError(f"LZO error {r}")
    return buf.raw[:ol.value]


def nrv2b(block):
    """Decode one UCL NRV2B (8-bit bit buffer) stream, as mkifs writes it; stops at the end marker."""
    out = bytearray()
    ip = bb = 0
    last_off = 1

    def bit():
        nonlocal ip, bb
        if bb & 0x7F:
            bb = (bb * 2) & 0x1FF
        else:
            bb = block[ip] * 2 + 1
            ip += 1
        return (bb >> 8) & 1

    while True:
        while bit():
            out.append(block[ip])
            ip += 1
        off = 1
        while True:
            off = off * 2 + bit()
            if bit():
                break
        if off == 2:
            off = last_off
        else:
            off = ((off - 3) * 256 + block[ip]) & 0xFFFFFFFF
            ip += 1
            if off == 0xFFFFFFFF:
                return bytes(out)
            off += 1
            last_off = off
        n = bit() * 2 + bit()
        if n == 0:
            n = 1
            while True:
                n = n * 2 + bit()
                if bit():
                    break
            n += 2
        n += off > 0xD00
        if off > len(out):
            raise ValueError("NRV2B offset before start")
        for _ in range(n + 1):
            out.append(out[-off])


def blocks(d, p, decode):
    """Concatenate BE16-length compressed blocks starting at p until a zero length."""
    out = bytearray()
    while True:
        n = struct.unpack_from(">H", d, p)[0]
        p += 2
        if n == 0:
            return bytes(out)
        try:
            out += decode(d[p:p + n])
        except (ValueError, IndexError) as e:
            raise ValueError(f"{e} at {p:#x}") from None
        p += n


def images(d):
    """Yield (startup offset, imagefs bytes) for every startup header in d."""
    pos = 0
    while (i := d.find(STARTUP_MAGIC, pos)) >= 0:
        pos = i + 4
        ssize = struct.unpack_from("<I", d, i + 0x20)[0]
        if not 0 < ssize < len(d) - i:
            continue
        # Decode before testing for a raw imagefs: a compressed stream's first literal run can spell "imagefs".
        decode = nrv2b if d[i + 6] & COMPRESS_MASK == COMPRESS_UCL else lzo1x
        try:
            img = blocks(d, i + ssize, decode)
        except (ValueError, struct.error):
            img = b""
        if img[:7] == b"imagefs":
            yield i, img
        elif d[i + ssize:i + ssize + 7] == b"imagefs":
            yield i, d[i + ssize:]


def entries(img):
    """Yield (kind, path, size_or_target, data) per imagefs dirent; kind is F, D, L or ?."""
    hdr_dir_size, dir_off = struct.unpack_from("<II", img, 12)
    q = dir_off
    while q < hdr_dir_size:
        size, _ext, _ino, mode = struct.unpack_from("<HHII", img, q)
        if size == 0:
            return
        kind = mode & S_IFMT
        if kind == S_IFREG:
            offset, fsize = struct.unpack_from("<II", img, q + 24)
            yield "F", img[q + 32:q + size].split(b"\0")[0].decode(errors="replace"), fsize, img[offset:offset + fsize]
        elif kind == S_IFDIR:
            yield "D", img[q + 24:q + size].split(b"\0")[0].decode(errors="replace"), None, None
        elif kind == S_IFLNK:
            sym_off, sym_size = struct.unpack_from("<HH", img, q + 24)
            name = img[q + 28:q + size].split(b"\0")[0].decode(errors="replace")
            target = img[q + 28 + sym_off:q + 28 + sym_off + sym_size].split(b"\0")[0].decode(errors="replace")
            yield "L", name, target, None
        else:
            yield "?", f"mode={mode:o}", None, None
        q += size


def main(argv):
    d = open(argv[1], "rb").read()
    for off, img in images(d):
        ents = list(entries(img))
        print(f"== startup at {off:#x}: imagefs {len(img)} bytes, {len(ents)} entries")
        for kind, name, extra, _ in ents:
            if kind == "F":
                print(f"F {extra:10d} {name}")
            elif kind == "L":
                print(f"L {name} -> {extra}")
            else:
                print(f"{kind} {name}")


if __name__ == "__main__":
    main(sys.argv)
