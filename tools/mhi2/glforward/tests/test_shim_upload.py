#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (c) 2026 seidnerj
"""The guest shim sizes texture uploads as glhost checks them, and keeps
vertex state per GL context rather than per thread.

Builds shim_upload.c, the real gl_shim.c on the host with its pipe transport,
and pipes it both ways to mhi2-glhost (MHI2_GLHOST, or built on Mesa). Each
scenario uploads a 3x3 RGB texture whose middle texel differs from the rest,
draws it over the window and reads the center pixel back. RGB rows are 9
bytes, so under the default GL_UNPACK_ALIGNMENT of 4 GL reads 12-byte rows (33
bytes in all). The context-* scenarios draw the same texture after another
context, another thread or a thread with no context has changed vertex state;
a draw that picks up the wrong state misses the center or aborts.

Run: python3 -m unittest tools/mhi2/glforward/tests/test_shim_upload.py
"""
import os
import shutil
import subprocess
import tempfile
import unittest
from pathlib import Path

GLFORWARD = Path(__file__).resolve().parents[1]
PACKAGES = ['egl', 'glesv2', 'libavcodec', 'libavutil', 'libswscale']
SIZE = 16
MIDDLE = '445566ff'  # the texture's middle texel, under the window center

SCENARIOS = [
    'image-default-alignment',              # 33 bytes with padded rows, not 27
    'image-alignment-one',                  # 27 bytes packed tight
    'image-invalid-alignment-ignored',      # GL ignores alignment 3; still 33
    'sub-image-default-alignment',          # glTexSubImage2D sizes the same way
    'packed-rgba-under-alignment-eight',    # the shim's own images; app state restored
    'context-switch-keeps-attribs',         # another context's client array stays there
    'context-switch-keeps-array-buffer',    # GL_ARRAY_BUFFER binding is per context
    'context-switch-keeps-element-buffer',  # so is GL_ELEMENT_ARRAY_BUFFER
    'context-moves-thread',                 # state follows the context to another thread
    'context-none-ignores-calls',           # with no context, calls change nothing
]


class ShimUploadTest(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        build = tempfile.TemporaryDirectory()
        cls.addClassCleanup(build.cleanup)
        cls.glhost = os.environ.get('MHI2_GLHOST')
        if not cls.glhost:
            if not shutil.which('pkg-config') or \
                    subprocess.run(['pkg-config', '--exists'] + PACKAGES).returncode:
                raise unittest.SkipTest('no Mesa EGL/GLES and FFmpeg (pkg-config)')
            cls.glhost = os.path.join(build.name, 'mhi2-glhost')
            subprocess.run(['bash', str(GLFORWARD / 'build_host.sh'), cls.glhost], check=True)
        cls.shim = os.path.join(build.name, 'shim_upload')
        subprocess.run([os.environ.get('CC', 'cc'), '-O1', '-Wall', '-Werror',
                        '-Wno-unused-function', '-Wno-unused-variable',
                        str(GLFORWARD / 'tests/shim_upload.c'), '-o', cls.shim, '-pthread'],
                       check=True)

    def center_pixel(self, tmp, scenario):
        """Center pixel (hex RGBA) and glhost's log for one scenario."""
        out, log_path = Path(tmp) / 'pixel.txt', Path(tmp) / 'glhost.log'
        host_env = dict(os.environ, MHI2_GL_WINDOW=f'{SIZE}x{SIZE}',
                        MHI2_GL_FRAME=os.path.join(tmp, 'frame.ppm'))
        shim_env = dict(os.environ, GLBRIDGE_W=str(SIZE), GLBRIDGE_H=str(SIZE))
        with open(log_path, 'w') as log:
            host = subprocess.Popen([self.glhost], stdin=subprocess.PIPE, stdout=subprocess.PIPE,
                                    stderr=log, env=host_env, cwd=tmp)
        shim = subprocess.Popen([self.shim, scenario, str(out)], stdin=host.stdout,
                                stdout=host.stdin, env=shim_env)
        host.stdin.close()
        host.stdout.close()
        try:
            self.assertEqual(shim.wait(timeout=60), 0, log_path.read_text())
        finally:
            shim.kill()
            shim.wait()
            host.wait(timeout=30)
        return out.read_text().strip(), log_path.read_text()

    def test_scenarios(self):
        for scenario in SCENARIOS:
            with self.subTest(scenario), tempfile.TemporaryDirectory() as tmp:
                pixel, log = self.center_pixel(tmp, scenario)
                self.assertNotIn('dropped', log)
                self.assertEqual(pixel, MIDDLE, log)


if __name__ == '__main__':
    unittest.main()
