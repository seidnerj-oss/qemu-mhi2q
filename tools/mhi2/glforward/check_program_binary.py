#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (c) 2026 seidnerj
"""Check that the host links Qualcomm program binaries from their embedded GLSL.

Builds a synthetic GL_Z400_BINARY_AMD blob with the firmware layout (sections
separated by 0xba5eba11, the last one holding the vertex and fragment source
XORed with 0xff and NUL-terminated), sends it with the glProgramBinaryOES
record (139), draws with the program and reads back a pixel. Also checks that
an unknown format and a blob without source are rejected without a crash.
"""
import os
import struct
import subprocess

MARKER = struct.pack('<I', 0xba5eba11)


def u(*values):
    return struct.pack('<' + 'I' * len(values), *values)


def blob(vertex, fragment):
    source = bytes(c ^ 0xff for c in vertex + b'\0' + fragment + b'\0')
    body = MARKER.join([u(14, 1, 0), b'\x01' * 36, b'\x02' * 64, source])
    return u(len(body) + 8, 0x1234) + body


vertex = b'attribute vec2 position;\nvoid main(){gl_Position=vec4(position,0.,1.);}'
fragment = b'precision mediump float;\nvoid main(){gl_FragColor=vec4(.75,.5,.25,1.);}'

with open('/tmp/mhi2-program-binary-check.log', 'wb') as log:
    process = subprocess.Popen([os.environ.get('MHI2_GLHOST', '/tmp/mhi2-glhost')],
                               stdin=subprocess.PIPE, stdout=subprocess.PIPE,
                               stderr=log)

    def send(op, data):
        process.stdin.write(u(op, len(data)) + data)
        process.stdin.flush()

    send(1, u(32, 32))
    send(2, u(0, 0, 32, 32))
    # Rejected without crashing: wrong format, and a blob with no source.
    send(10, u(5))
    send(139, u(5, 0x1234, 8) + b'\0' * 8)
    send(139, u(5, 0x8740, 12) + MARKER + b'\xff' * 8)
    data = blob(vertex, fragment)
    send(10, u(4))
    send(139, u(4, 0x8740, len(data)) + data)
    send(13, u(4))
    send(20, u(0))
    vertices = struct.pack('<6f', -1, -1, 3, -1, -1, 3)
    send(128, u(0, 2, 0x1406, 0, 0, len(vertices)) + vertices)
    send(31, u(4, 0, 3))
    send(120, u(3, 3, 1, 1, 0x1908, 0x1401))
    pixel = process.stdout.read(4)
    assert len(pixel) == 4 and all(abs(a - b) <= 1 for a, b in
                                  zip(pixel, (191, 128, 64, 255))), pixel
    # A uniform declared with different precisions in the two stages, as
    # in USERHINT.kzb, links after the host relaxes it to highp.
    # Morph is never set, so it is 0; the color differs from program 4's,
    # which stays bound if this link fails.
    mixed = blob(b'attribute vec2 position;\nuniform mediump float Morph;\n'
                 b'void main(){gl_Position=vec4(position+vec2(Morph),0.,1.);}',
                 b'precision lowp float;\nuniform float Morph;\n'
                 b'void main(){gl_FragColor=vec4(.25+Morph,.75,.5,1.);}')
    send(10, u(6))
    send(139, u(6, 0x8740, len(mixed)) + mixed)
    send(13, u(6))
    send(31, u(4, 0, 3))
    send(120, u(3, 3, 1, 1, 0x1908, 0x1401))
    pixel = process.stdout.read(4)
    assert len(pixel) == 4 and all(abs(a - b) <= 1 for a, b in
                                  zip(pixel, (64, 191, 128, 255))), pixel
    # An external-image program (samplerExternalOES) sampling a texture bound
    # to GL_TEXTURE_EXTERNAL_OES, as libipte and the display manager do.
    external = blob(b'attribute vec2 position;\n'
                    b'void main(){gl_Position=vec4(position,0.,1.);}',
                    b'#extension GL_OES_EGL_image_external : require\n'
                    b'precision mediump float;\nuniform samplerExternalOES tex;\n'
                    b'void main(){gl_FragColor=texture2D(tex,vec2(.5));}')
    send(50, u(1, 9))
    send(51, u(0x8D65, 9))
    send(53, u(0x8D65, 0x2801, 0x2601))
    send(52, u(0x8D65, 0, 0x1908, 1, 1, 0, 0x1908, 0x1401, 4) + bytes((32, 96, 160, 255)))
    send(10, u(7))
    send(139, u(7, 0x8740, len(external)) + external)
    send(13, u(7))
    send(31, u(4, 0, 3))
    send(120, u(3, 3, 1, 1, 0x1908, 0x1401))
    pixel = process.stdout.read(4)
    assert len(pixel) == 4 and all(abs(a - b) <= 1 for a, b in
                                  zip(pixel, (32, 96, 160, 255))), pixel
    # The display manager sets no parameters on its external textures and
    # relies on the external defaults (LINEAR, CLAMP_TO_EDGE). With the 2D
    # defaults a non-power-of-two texture without mipmaps is incomplete and
    # samples as opaque black.
    send(50, u(1, 10))
    send(51, u(0x8D65, 10))
    send(52, u(0x8D65, 0, 0x1908, 3, 1, 0, 0x1908, 0x1401, 12) +
         bytes((200, 100, 50, 255)) * 3)
    send(31, u(4, 0, 3))
    send(120, u(3, 3, 1, 1, 0x1908, 0x1401))
    pixel = process.stdout.read(4)
    assert len(pixel) == 4 and all(abs(a - b) <= 1 for a, b in
                                  zip(pixel, (200, 100, 50, 255))), pixel
    # GLES 2 creates a texture on the first bind of an unused name, without
    # glGenTextures; the display manager binds its layer textures that way.
    # Two such names must be two textures: binding the first again samples
    # its own image, not the one uploaded last.
    send(51, u(0x8D65, 77))
    send(52, u(0x8D65, 0, 0x1908, 1, 1, 0, 0x1908, 0x1401, 4) + bytes((10, 220, 90, 255)))
    send(51, u(0x8D65, 78))
    send(52, u(0x8D65, 0, 0x1908, 1, 1, 0, 0x1908, 0x1401, 4) + bytes((250, 5, 5, 255)))
    send(51, u(0x8D65, 77))
    send(31, u(4, 0, 3))
    send(120, u(3, 3, 1, 1, 0x1908, 0x1401))
    pixel = process.stdout.read(4)
    assert len(pixel) == 4 and all(abs(a - b) <= 1 for a, b in
                                  zip(pixel, (10, 220, 90, 255))), pixel
    # The external and 2D bindings of a unit are separate: unbinding the 2D
    # target must not take away the external image an external-sampler
    # program reads, which is what the display manager does between layers.
    send(51, u(0x0DE1, 0))
    send(31, u(4, 0, 3))
    send(120, u(3, 3, 1, 1, 0x1908, 0x1401))
    pixel = process.stdout.read(4)
    assert len(pixel) == 4 and all(abs(a - b) <= 1 for a, b in
                                  zip(pixel, (10, 220, 90, 255))), pixel
    # Each EGL context of a process has its own texture state. The display
    # manager's startup animation (its own context) leaves GL_TEXTURE1 active
    # and binds its images there; the layer context, still on unit 0, then
    # binds a layer image that its sampler (unit 0) must read. Op 119 names
    # the client process and, in its second word, the current context.
    send(119, u(0, 2))
    send(54, u(0x84C1))
    send(51, u(0x8D65, 78))
    send(119, u(0, 0))
    send(31, u(4, 0, 3))
    send(120, u(3, 3, 1, 1, 0x1908, 0x1401))
    pixel = process.stdout.read(4)
    assert len(pixel) == 4 and all(abs(a - b) <= 1 for a, b in
                                  zip(pixel, (10, 220, 90, 255))), pixel
    send(51, u(0x8D65, 79))
    send(52, u(0x8D65, 0, 0x1908, 1, 1, 0, 0x1908, 0x1401, 4) + bytes((40, 80, 240, 255)))
    send(31, u(4, 0, 3))
    send(120, u(3, 3, 1, 1, 0x1908, 0x1401))
    pixel = process.stdout.read(4)
    assert len(pixel) == 4 and all(abs(a - b) <= 1 for a, b in
                                  zip(pixel, (40, 80, 240, 255))), pixel
    # Kanzi and EAL load the same blob layout with glShaderBinary (110) into
    # a vertex and a fragment shader at once, here in fragment-first order.
    shaders = blob(vertex, b'precision mediump float;\n'
                   b'void main(){gl_FragColor=vec4(.5,.25,.75,1.);}')
    send(7, u(20, 0x8B30))
    send(7, u(21, 0x8B31))
    send(110, u(2, 0x8740, len(shaders), 20, 21) + shaders)
    send(10, u(8))
    send(11, u(8, 20))
    send(11, u(8, 21))
    send(12, u(8))
    send(13, u(8))
    send(31, u(4, 0, 3))
    send(120, u(3, 3, 1, 1, 0x1908, 0x1401))
    pixel = process.stdout.read(4)
    assert len(pixel) == 4 and all(abs(a - b) <= 1 for a, b in
                                  zip(pixel, (128, 64, 191, 255))), pixel
    process.stdin.close()
    assert process.wait(timeout=10) == 0
print('Program binary source decoding, link and rejection checks passed')
