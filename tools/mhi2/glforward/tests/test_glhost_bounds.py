#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (c) 2026 seidnerj
"""glhost drops guest records whose sizes reach past what the guest sent.

Runs MHI2_GLHOST, or builds glhost on Mesa. Each test feeds one glhost
[u32 op][u32 length][payload] records on stdin, as the guest shim does, and
reads the center pixel or a GL reply back.

Run: python3 -m unittest tools/mhi2/glforward/tests/test_glhost_bounds.py
"""
import os
import shutil
import struct
import subprocess
import tempfile
import unittest
from pathlib import Path

GLFORWARD = Path(__file__).resolve().parents[1]
PACKAGES = ['egl', 'glesv2', 'libavcodec', 'libavutil', 'libswscale']
SIZE = 16

VERTEX_SHADER, FRAGMENT_SHADER = 0x8B31, 0x8B30
ARRAY_BUFFER, ELEMENT_ARRAY_BUFFER, STATIC_DRAW = 0x8892, 0x8893, 0x88E4
UNSIGNED_BYTE, FLOAT = 0x1401, 0x1406
TEXTURE_2D, TEXTURE_MIN_FILTER, NEAREST = 0x0DE1, 0x2801, 0x2600
RGB, RGBA = 0x1907, 0x1908
UNPACK_ALIGNMENT, UNPACK_ROW_LENGTH, UNPACK_SKIP_ROWS = 0x0CF5, 0x0CF2, 0x0CF3
PACK_SKIP_PIXELS = 0x0D04
TRIANGLES, COLOR_BUFFER_BIT = 4, 0x4000

VS = (b'attribute vec2 pos; varying vec2 uv;'
      b' void main() { uv = pos * 0.5 + 0.5; gl_Position = vec4(pos, 0.0, 1.0); }')
FS_TEXTURE = (b'precision mediump float; varying vec2 uv; uniform sampler2D t;'
              b' void main() { gl_FragColor = texture2D(t, uv); }')
FS_RED = b'precision mediump float; void main() { gl_FragColor = vec4(1.0, 0.0, 0.0, 1.0); }'
TRIANGLE = struct.pack('<6f', -1, -1, 3, -1, -1, 3)  # covers the whole window

RED, BLUE, BLACK = (bytes.fromhex(c) for c in ('ff0000ff', '0000ffff', '000000ff'))
TEXEL, OTHER_TEXEL = bytes.fromhex('112233ff'), bytes.fromhex('445566ff')

# Guest object names, high enough that glhost's /tmp/mhi2-source-<id>.glsl
# dumps do not touch anyone else's.
VS_ID, FS_ID, PROGRAM, VBO, FILLER, EBO, TEXTURE = range(700001, 700008)


def words(*values):
    return struct.pack(f'<{len(values)}I', *values)


class GlhostTest(unittest.TestCase):
    environment = {}

    @classmethod
    def setUpClass(cls):
        cls.exe = os.environ.get('MHI2_GLHOST')
        if cls.exe:
            return
        if not shutil.which('pkg-config') or \
                subprocess.run(['pkg-config', '--exists'] + PACKAGES).returncode:
            raise unittest.SkipTest('no Mesa EGL/GLES and FFmpeg (pkg-config)')
        build = tempfile.TemporaryDirectory()
        cls.addClassCleanup(build.cleanup)
        cls.exe = os.path.join(build.name, 'mhi2-glhost')
        subprocess.run(['bash', str(GLFORWARD / 'build_host.sh'), cls.exe], check=True)

    def setUp(self):
        work = tempfile.TemporaryDirectory()
        self.addCleanup(work.cleanup)
        self.log_path = Path(work.name) / 'glhost.log'
        self.frame_path = Path(work.name) / 'frame.ppm'
        env = dict(os.environ, MHI2_GL_WINDOW=f'{SIZE}x{SIZE}', **self.environment,
                   MHI2_GL_FRAME=str(self.frame_path))
        with open(self.log_path, 'w') as log:
            self.host = subprocess.Popen([self.exe], stdin=subprocess.PIPE, stdout=subprocess.PIPE,
                                         stderr=log, env=env, cwd=work.name)
        self.addCleanup(self.stop)
        self.send(1, words(SIZE, SIZE))

    def stop(self):
        try:
            self.host.stdin.close()
        except BrokenPipeError:
            pass
        self.host.wait(timeout=30)
        self.host.stdout.close()
        for shader in (VS_ID, FS_ID):
            Path(f'/tmp/mhi2-source-{shader}.glsl').unlink(missing_ok=True)

    def send(self, op, payload=b''):
        self.host.stdin.write(words(op, len(payload)) + payload)

    def ask(self, op, payload, n):
        self.send(op, payload)
        self.host.stdin.flush()
        reply = self.host.stdout.read(n)
        self.assertEqual(len(reply), n, f'glhost exited: {self.log_path.read_text()}')
        return reply

    def pixel(self):
        return self.ask(120, words(SIZE // 2, SIZE // 2, 1, 1, RGBA, UNSIGNED_BYTE), 4)

    def assertNoGlError(self):
        self.assertEqual(self.ask(105, b'', 4), words(0))

    def assertDropped(self, call):
        self.assertIn(f'dropped {call}', self.log_path.read_text())

    def assertNothingDropped(self):
        self.assertNotIn('dropped', self.log_path.read_text())

    # GL calls, in the shim's record layouts

    def program(self, fragment):
        for shader, kind, source in ((VS_ID, VERTEX_SHADER, VS), (FS_ID, FRAGMENT_SHADER, fragment)):
            self.send(7, words(shader, kind))
            self.send(8, words(shader, len(source)) + source)
            self.send(9, words(shader))
        self.send(10, words(PROGRAM))
        self.send(11, words(PROGRAM, VS_ID))
        self.send(11, words(PROGRAM, FS_ID))
        self.send(14, words(PROGRAM, 0, 3) + b'pos')
        self.send(12, words(PROGRAM))
        self.send(13, words(PROGRAM))

    def clear(self):
        self.send(3, struct.pack('<4f', 0, 0, 1, 1))
        self.send(4, words(COLOR_BUFFER_BIT))

    def buffer_data(self, target, name, size, data):
        self.send(15, words(1, name))
        self.send(16, words(target, name))
        self.send(17, words(target, size, STATIC_DRAW) + data)

    def vertex_buffer(self):
        self.buffer_data(ARRAY_BUFFER, VBO, len(TRIANGLE), TRIANGLE)
        self.send(19, words(0, 2, FLOAT, 0, 0, 0))
        self.send(20, words(0))

    def draw_arrays(self, count):
        self.send(31, words(TRIANGLES, 0, count))


class TextureUploadTest(GlhostTest):
    """GL reads w x h texels of the format under the unpack state."""

    def setUp(self):
        super().setUp()
        self.program(FS_TEXTURE)
        self.vertex_buffer()
        # Leave known bytes in glhost's record buffer past each later record.
        self.buffer_data(ARRAY_BUFFER, FILLER, 65536, b'\xab' * 65536)
        self.send(16, words(ARRAY_BUFFER, VBO))
        self.send(50, words(1, TEXTURE))
        self.send(51, words(TEXTURE_2D, TEXTURE))
        self.send(53, words(TEXTURE_2D, TEXTURE_MIN_FILTER, NEAREST))

    def tex_image(self, w, h, fmt, data):
        self.send(52, words(TEXTURE_2D, 0, fmt, w, h, 0, fmt, UNSIGNED_BYTE, len(data)) + data)

    def tex_sub_image(self, w, h, fmt, data):
        self.send(56, words(TEXTURE_2D, 0, 0, 0, w, h, fmt, UNSIGNED_BYTE, len(data)) + data)

    def drawn(self):
        self.clear()
        self.draw_arrays(3)
        return self.pixel()

    def test_full_payload(self):
        self.tex_image(SIZE, SIZE, RGBA, TEXEL * SIZE * SIZE)
        self.assertEqual(self.drawn(), TEXEL)
        self.assertNothingDropped()

    def test_short_payload(self):
        """16x16 RGBA needs 1024 bytes; GL would read 1020 past the 4 sent."""
        self.tex_image(SIZE, SIZE, RGBA, TEXEL)
        self.assertEqual(self.drawn(), BLACK)  # no image: the texture is incomplete
        self.assertDropped('glTexImage2D')

    def test_short_sub_image(self):
        self.tex_image(SIZE, SIZE, RGBA, TEXEL * SIZE * SIZE)
        self.tex_sub_image(SIZE, SIZE, RGBA, OTHER_TEXEL)
        self.assertEqual(self.drawn(), TEXEL)
        self.assertDropped('glTexSubImage2D')

    def test_sub_image_without_data(self):
        self.tex_image(SIZE, SIZE, RGBA, TEXEL * SIZE * SIZE)
        self.tex_sub_image(SIZE, SIZE, RGBA, b'')
        self.assertEqual(self.drawn(), TEXEL)
        self.assertDropped('glTexSubImage2D')

    def test_row_alignment(self):
        """3x3 RGB is 27 bytes packed tight, but 33 with 4-byte row alignment."""
        self.tex_image(3, 3, RGB, OTHER_TEXEL[:3] * 9)
        self.assertEqual(self.drawn(), BLACK)
        self.assertDropped('glTexImage2D')

    def test_tight_rows_at_alignment_one(self):
        self.send(55, words(UNPACK_ALIGNMENT, 1))
        self.tex_image(3, 3, RGB, OTHER_TEXEL[:3] * 9)
        self.assertEqual(self.drawn(), OTHER_TEXEL)
        self.assertNothingDropped()

    def test_row_length(self):
        """GLES 3 GL_UNPACK_ROW_LENGTH 32 spreads 16x16 RGBA over 1984 bytes."""
        self.send(55, words(UNPACK_ROW_LENGTH, 2 * SIZE))
        self.tex_image(SIZE, SIZE, RGBA, TEXEL * SIZE * SIZE)
        self.assertEqual(self.drawn(), BLACK)
        self.assertDropped('glTexImage2D')

    def test_unpack_state_that_wraps_the_size(self):
        """A 2^34-byte stride times 2^30 skipped rows is 0 in 64 bits."""
        self.send(55, words(UNPACK_ROW_LENGTH, 1 << 30))
        self.send(55, words(UNPACK_SKIP_ROWS, 1 << 30))
        self.send(52, words(TEXTURE_2D, 0, RGBA, 1, 1, 0, RGBA, FLOAT, 16) + bytes(16))
        self.assertNoGlError()
        self.assertDropped('glTexImage2D')

    def test_allocation_without_data(self):
        self.tex_image(SIZE, SIZE, RGBA, b'')
        self.assertNoGlError()
        self.assertNothingDropped()


class ClientArrayDrawTest(GlhostTest):
    """Every vertex fetched lies inside the array the guest sent (record 128).

    A dropped draw leaves the clear color, blue."""

    def setUp(self):
        super().setUp()
        self.program(FS_RED)
        self.clear()

    def client_array(self, stride):
        self.send(128, words(0, 2, FLOAT, 0, stride, len(TRIANGLE)) + TRIANGLE)
        self.send(20, words(0))

    def draw_inline(self, *indices):
        self.send(129, words(TRIANGLES, len(indices), UNSIGNED_BYTE, len(indices)) + bytes(indices))

    def draw_buffered(self, *indices):
        self.buffer_data(ELEMENT_ARRAY_BUFFER, EBO, len(indices), bytes(indices))
        self.send(32, words(TRIANGLES, len(indices), UNSIGNED_BYTE, 0))

    def test_draws_inside_the_array(self):
        draws = {'arrays': lambda: self.draw_arrays(3), 'inline': lambda: self.draw_inline(0, 1, 2),
                 'buffered': lambda: self.draw_buffered(0, 1, 2)}
        self.client_array(0)
        for name, draw in draws.items():
            with self.subTest(name):
                self.clear()
                draw()
                self.assertEqual(self.pixel(), RED)
        self.assertNothingDropped()

    def test_arrays_past_the_end(self):
        """6 vertices from a 3-vertex array: GL would read 24 bytes past it."""
        self.client_array(0)
        self.draw_arrays(6)
        self.assertEqual(self.pixel(), BLUE)
        self.assertDropped('glDrawArrays')

    def test_stride_past_the_end(self):
        """Stride 12 over 24 bytes holds vertices 0 and 1 only."""
        self.client_array(12)
        self.draw_arrays(3)
        self.assertEqual(self.pixel(), BLUE)
        self.assertDropped('glDrawArrays')

    def test_inline_index_past_the_end(self):
        self.client_array(0)
        self.draw_inline(0, 1, 2, 0, 1, 9)
        self.assertEqual(self.pixel(), BLUE)
        self.assertDropped('glDrawElements')

    def test_buffered_index_past_the_end(self):
        self.client_array(0)
        self.draw_buffered(0, 1, 2, 0, 1, 9)
        self.assertEqual(self.pixel(), BLUE)
        self.assertDropped('glDrawElements')

    def test_no_index_buffer(self):
        """With no index buffer GL takes the offset as a host address."""
        self.client_array(0)
        self.send(32, words(TRIANGLES, 3, UNSIGNED_BYTE, 0x1000))
        self.assertEqual(self.pixel(), BLUE)
        self.assertDropped('glDrawElements without an index buffer')

    def test_vertex_buffer_draw(self):
        self.vertex_buffer()
        self.draw_buffered(0, 1, 2)
        self.assertEqual(self.pixel(), RED)
        self.assertNothingDropped()


class PixelStoreTest(GlhostTest):
    """glhost's own transfers ignore, and keep, the guest's pack and unpack state."""

    def setUp(self):
        super().setUp()
        self.program(FS_TEXTURE)
        self.vertex_buffer()
        self.clear()

    def pixel_store(self, name, value):
        self.send(55, words(name, value))

    def assertKept(self, name, value):
        self.assertEqual(self.ask(104, words(name), 64)[:4], words(value))

    def test_read_back(self):
        """Skipped pixels would put the reply past the 4 bytes glhost allocates."""
        self.pixel_store(PACK_SKIP_PIXELS, 4)
        self.assertEqual(self.pixel(), BLUE)
        self.assertKept(PACK_SKIP_PIXELS, 4)

    def test_swapped_frame(self):
        self.pixel_store(PACK_SKIP_PIXELS, 4)
        self.send(5)
        self.assertNoGlError()  # the reply comes after the frame is written
        self.assertEqual(self.frame_path.read_bytes(), b'P6\n16 16\n255\n' + BLUE[:3] * SIZE * SIZE)
        self.assertKept(PACK_SKIP_PIXELS, 4)

    def test_stored_frame_upload(self):
        frame = 7
        stored = self.ask(131, words(0, 0, SIZE, SIZE, RGBA, UNSIGNED_BYTE, frame), SIZE * SIZE * 4)
        self.assertEqual(stored, BLUE * SIZE * SIZE)
        self.send(50, words(1, TEXTURE))
        self.send(51, words(TEXTURE_2D, TEXTURE))
        self.send(53, words(TEXTURE_2D, TEXTURE_MIN_FILTER, NEAREST))
        self.pixel_store(UNPACK_SKIP_ROWS, SIZE // 2)
        self.assertEqual(self.ask(132, words(frame, SIZE, SIZE), 4), words(1))
        self.assertKept(UNPACK_SKIP_ROWS, SIZE // 2)
        self.send(3, struct.pack('<4f', 1, 0, 0, 1))
        self.send(4, words(COLOR_BUFFER_BIT))
        self.draw_arrays(3)
        self.send(5)
        self.assertNoGlError()
        self.assertEqual(self.frame_path.read_bytes()[-SIZE * SIZE * 3:], BLUE[:3] * SIZE * SIZE)


class Gles2PixelStoreTest(GlhostTest):
    """An extension can give a GLES 2 context parameters glhost does not track."""
    environment = {'MESA_GLES_VERSION_OVERRIDE': '2.0'}

    def test_only_the_alignments_are_set(self):
        self.send(55, words(UNPACK_ALIGNMENT, 1))
        self.assertEqual(self.ask(104, words(UNPACK_ALIGNMENT), 64)[:4], words(1))
        self.assertIn('OpenGL ES 2.0', self.log_path.read_text())
        self.assertNothingDropped()
        self.send(55, words(UNPACK_ROW_LENGTH, 32))
        self.assertNoGlError()
        self.assertDropped('glPixelStorei')


class BufferDataTest(GlhostTest):
    """The guest's GLsizeiptr is 32-bit signed: sizes above 2^31 - 1 are invalid."""

    def test_allocation_without_data(self):
        self.buffer_data(ARRAY_BUFFER, VBO, 4096, b'')
        self.assertNoGlError()
        self.assertNothingDropped()

    def test_size_that_wraps_the_length_check(self):
        """12 + 0xfffffff8 is 4 in 32 bits, so the record seemed to hold its data."""
        self.buffer_data(ARRAY_BUFFER, VBO, 0xfffffff8, b'')
        self.assertNoGlError()
        self.assertDropped('glBufferData')

    def test_size_above_the_guest_range(self):
        self.buffer_data(ARRAY_BUFFER, VBO, 0x80000000, b'')
        self.assertNoGlError()
        self.assertDropped('glBufferData')

    def test_sub_data(self):
        """Sub-data replaces the buffer's bytes; a size that wraps ends the stream."""
        self.program(FS_RED)
        self.vertex_buffer()
        self.send(18, words(ARRAY_BUFFER, 0, len(TRIANGLE)) + bytes(len(TRIANGLE)))
        self.clear()
        self.draw_arrays(3)
        self.assertEqual(self.pixel(), BLUE)  # all three vertices are now 0,0
        self.send(18, words(ARRAY_BUFFER, 0, 0xfffffff8))
        self.host.stdin.flush()
        self.assertEqual(self.host.wait(timeout=30), 0)
        self.assertIn('Invalid graphics record: op=18', self.log_path.read_text())


if __name__ == '__main__':
    unittest.main()
