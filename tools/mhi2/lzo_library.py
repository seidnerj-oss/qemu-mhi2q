"""Locate liblzo2 on system paths and in pkg-config prefixes (e.g. Homebrew)."""
import ctypes
import ctypes.util
import os
from pathlib import Path
import subprocess
import sys


def load_lzo2():
    # LZO2_LIBRARY: full path to a liblzo2 built outside system paths (for
    # example a private build on a shared host where nothing may be installed).
    explicit = os.environ.get('LZO2_LIBRARY')
    if explicit:
        return ctypes.CDLL(explicit)
    name = ctypes.util.find_library('lzo2')
    if name:
        try:
            return ctypes.CDLL(name)
        except OSError:
            pass
    # Apple's loader search does not include Homebrew's Apple Silicon prefix.
    # Ask the installed package rather than hardcoding /opt/homebrew or /usr/local.
    try:
        prefix = subprocess.check_output(
            ['pkg-config', '--variable=libdir', 'lzo2'], text=True).strip()
        if prefix:
            suffix = 'dylib' if sys.platform == 'darwin' else 'so'
            return ctypes.CDLL(str(Path(prefix)/f'liblzo2.{suffix}'))
    except (OSError, subprocess.CalledProcessError):
        pass
    raise OSError('liblzo2 not found; install liblzo2 (Linux) or brew install lzo (macOS)')
