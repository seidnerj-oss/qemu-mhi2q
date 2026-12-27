#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (c) 2026 seidnerj
"""GLSL for NVIDIA Tegra (AR20) shader binaries that come without source.

The cockpit's applications load precompiled shaders (glShaderBinary format
0x890b). This writes one GLSL shader per binary into a directory that
mhi2-glhost reads through MHI2_SHADER_CACHE: <fnv1a64>-<size>.glsl, and
.blend with the blend mode and 'decoded' or 'stand-in' (glhost prefers a
decoded entry to its built-in table).

Programs whose hash is listed in TRANSLATE (fragment) or VTRANSLATE (vertex)
are decoded by ar20_fp.py and ar20_vp.py. Every other program gets a stand-in
with the same interface, built from the binary's reflection table (names, GL
types, roles) and Kanzi naming conventions, not from its instructions: the
position goes through the first mat4 named like a projection, and a fragment
shader samples its first sampler with its first vec2 varying, scaled by color
and opacity uniforms. Stand-ins show layout and textures; their colors,
lighting and effects are guesses.

Reflection layout, as far as it is known: word 1 ends in 0x1f for a vertex
and 0x2f for a fragment shader; the name table follows the "_BU " tag; after
it come records led by a name offset:
  attribute  name, type, location, -1                 (4 words)
  varying    name, len, len, type, count, reg [,0]    (6 words, 7 in FS)
  uniform    name, type, count, reg, ?, ?, -1, 0      (8 words)
Usage: ar20_glsl.py <out dir> <binary>...
"""
import struct
import sys
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
import ar20_fp  # noqa: E402
import ar20_vp  # noqa: E402

GL = {0x1406: 'float', 0x8b50: 'vec2', 0x8b51: 'vec3', 0x8b52: 'vec4',
      0x8b5a: 'mat2', 0x8b5b: 'mat3', 0x8b5c: 'mat4', 0x8b5e: 'sampler2D',
      0x8b60: 'samplerCube', 0x1404: 'int', 0x8b53: 'ivec2', 0x8b54: 'ivec3',
      0x8b55: 'ivec4', 0x8b56: 'bool'}


def fnv1a64(data):
    h = 14695981039346656037
    for b in data:
        h = ((h ^ b) * 1099511628211) & 0xffffffffffffffff
    return h


def parse(data):
    """Return (stage, attributes, varyings, uniforms) as lists of (name, type)."""
    kind = struct.unpack_from('<I', data, 4)[0] & 0xff
    stage = {0x1f: 'vertex', 0x2f: 'fragment'}.get(kind)
    tag = data.find(b'_BU ')
    if stage is None or tag < 0:
        return None
    start = tag + 8
    while data[start] == 0:
        start += 1
    end = data.index(b'\0\0', start)
    names = {}
    pos = start
    while pos < end:
        stop = data.index(b'\0', pos)
        name = data[pos:stop].decode('latin-1')
        if not name.isidentifier():
            break
        names[pos - start] = name
        pos = stop + 1
    words = struct.unpack_from(f'<{(len(data) - end) // 4 - 1}I', data,
                               (end + 4) & ~3)
    attributes, varyings, uniforms = [], [], []
    i = 0
    while i + 4 <= len(words):
        w = words[i:i + 8]
        if w[0] not in names:
            i += 1
            if len(attributes) + len(varyings) + len(uniforms) and i > 64:
                break
            continue
        name = names.pop(w[0])
        if w[1] in GL and w[3] == 0xffffffff:
            attributes.append((name, GL[w[1]]))
            i += 4
        elif len(w) > 5 and w[1] == w[2] == len(name) and w[3] in GL:
            varyings.append((name, GL[w[3]]))
            i += 6
        elif len(w) > 7 and w[1] in GL and w[6] == 0xffffffff:
            uniforms.append((name, GL[w[1]]))
            i += 8
        else:
            names[w[0]] = name
            i += 1
    return stage, attributes, varyings, uniforms


def unique(entries):
    """Drop repeated names: some binaries list a varying twice."""
    seen = set()
    return [(n, t) for n, t in entries if not (n in seen or seen.add(n))]


def precision(ty):
    return '' if ty.startswith(('sampler', 'bool', 'int', 'ivec')) else 'highp '


SIZE = {'float': 1, 'vec2': 2, 'vec3': 3, 'vec4': 4}


def convert(expr, src, dst):
    """expr of float/vecN type src as type dst (pad with 0, alpha 1)."""
    if src == dst:
        return expr
    if src == 'float':
        return f'{dst}({expr})'
    n, m = SIZE[src], SIZE[dst]
    if m < n:
        return f'{expr}.{"xyzw"[:m]}'
    pad = ['0.0'] * (m - n)
    if m == 4:
        pad[-1] = '1.0'
    return f'{dst}({expr},{",".join(pad)})'


def keep_alive(uniforms, body, target):
    """Read every numeric uniform the body does not use, in a branch that
    never runs. An unread uniform is optimized out, so its location is -1,
    the client's values are dropped and MHI2_GL_TRACE_DRAWS cannot see it."""
    text = '\n'.join(body)
    first = {'float': '', 'vec2': '.x', 'vec3': '.x', 'vec4': '.x',
             'mat2': '[0][0]', 'mat3': '[0][0]', 'mat4': '[0][0]'}
    return [f'if({n}{first[t]}<-1e30){target}=0.0;' for n, t in uniforms
            if t in first and n not in text]


def digit_cell(uniforms, varyings):
    """Digit fields draw one quad per glyph from a strip texture and pick the
    glyph with the float uniform digit_count, a cell index. geartalas, when
    present, gives the grid as (columns, rows); without it the strip is one
    row of 10. Cells count from the image's top row and texture V runs
    bottom-up, so the row is flipped."""
    names = dict(uniforms)
    coord = next((n for n, t in varyings if t == 'vec2'), None)
    if names.get('digit_count') != 'float' or not coord:
        return []
    grid = 'geartalas' if names.get('geartalas') == 'vec2' else 'vec2(10.0,1.0)'
    return [f'{{highp vec2 g={grid};highp float d=floor(digit_count+0.5);',
            f'highp vec2 cell=vec2(mod(d,g.x),g.y-1.0-floor(d/g.x));',
            f'{coord}=(cell+{coord})/g;}}']


NEEDLE_CELLS = 8


def needle_cell(uniforms, varyings):
    """The needle texture is a strip of NEEDLE_CELLS motion-blur variants
    side by side; t_needle_motionBlurLevel picks one. Sampling the whole
    strip would draw eight thin needles."""
    names = dict(uniforms)
    coords = [n for n, t in varyings if t == 'vec2']
    if names.get('t_needle_motionBlurLevel') != 'float' or not coords:
        return []
    c = coords[0]
    out = [f'{c}.x=(clamp(floor(t_needle_motionBlurLevel+0.5),0.0,'
           f'{NEEDLE_CELLS - 1}.0)+{c}.x)/{NEEDLE_CELLS}.0;']
    # Both UV sets take the chosen cell, so a mix of two cells is that cell.
    out += [f'{n}={c};' for n in coords[1:]]
    if dict(varyings).get('distanceToNextLevel') == 'float':
        out.append('distanceToNextLevel=1.0;')
    return out


SCREEN = (1440, 540)
BANNER_RECTS = ('r_backgroundOffset', 'r_backgroundSize', 'r_contentOffset', 'r_contentSize')


def banner_space(uniforms, varyings):
    """A banner places its content layer by pixel rectangles:
    r_backgroundOffset/Size is the banner, r_contentOffset/Size the content
    layer inside it. Pack the fragment's position in each rectangle, 0..1
    from its bottom-left, into the vec4 screenSpace varying (xy banner, zw
    content). Pixels count from the top of the panel, so V is 1 minus the
    top-down fraction."""
    names = dict(uniforms)
    space = next((n for n, t in varyings if t == 'vec4' and 'screenSpace' in n), None)
    if not space or any(names.get(r) != 'vec2' for r in BANNER_RECTS):
        return []
    w, h = SCREEN
    return [f'{{highp vec2 px=vec2(gl_Position.x/gl_Position.w*0.5+0.5,'
            f'0.5-0.5*gl_Position.y/gl_Position.w)*vec2({w}.0,{h}.0);',
            f'highp vec4 q=vec4((px-r_backgroundOffset)/r_backgroundSize,'
            f'(px-r_contentOffset)/r_contentSize);',
            f'{space}=vec4(q.x,1.0-q.y,q.z,1.0-q.w);}}']


def tick_state(attr, uniforms, varyings):
    """Dial tick meshes: hold the fade off and the ticks active."""
    names, vary = dict(uniforms), dict(varyings)
    if (attr.get('kzColor0') not in ('vec3', 'vec4') or names.get('activeAngle') != 'float'
            or vary.get('Vanish') != 'float' or vary.get('ActiveThreshold') != 'float'):
        return []
    return ['Vanish=0.0;', 'ActiveThreshold=1.0;']


def atlas_state(attr, uniforms, varyings):
    """Dial atlas meshes: hold both thresholds at 1, fully drawn."""
    names, vary = dict(uniforms), dict(varyings)
    if (names.get('activeAngle') != 'float' or vary.get('ActiveThreshold') != 'float'
            or vary.get('LIM_inactiveThreshold') != 'float'):
        return []
    return ['ActiveThreshold=1.0;', 'LIM_inactiveThreshold=1.0;']


def red_zone(attr, uniforms, varyings):
    """Dial tick meshes with a red zone: kzColor0.y is a tick's position
    along the dial and t_redAreaStart the start of the zone."""
    names, vary = dict(uniforms), dict(varyings)
    if (attr.get('kzColor0') not in ('vec3', 'vec4') or names.get('t_redAreaStart') != 'float'
            or vary.get('redAreaThreshold') != 'float'):
        return []
    out = ['redAreaThreshold=step(t_redAreaStart,kzColor0.y);']
    if vary.get('RedActive') == 'float':
        out.append('RedActive=1.0;')
    return out


def morph_position(attr, uniforms):
    """vec4 position blended between morph targets 0 and 1 by the Morph
    uniform, or None when the program has no such pair."""
    a, b = 'kzMorphTarget0Position', 'kzMorphTarget1Position'
    if dict(uniforms).get('Morph') != 'float' or attr.get(a) != 'vec3' or attr.get(b) != 'vec3':
        return None
    return f'vec4(mix({a},{b},Morph),1.0)'


def vertex(attributes, varyings, uniforms):
    attributes, varyings, uniforms = map(unique, (attributes, varyings, uniforms))
    out = []
    out += [f'attribute {precision(t)}{t} {n};' for n, t in attributes]
    out += [f'uniform {precision(t)}{t} {n};' for n, t in uniforms]
    out += [f'varying {precision(t)}{t} {n};' for n, t in varyings]
    attr = dict(attributes)
    pos = next((n for n in attr if 'Position' in n), None)
    mats = [n for n, t in uniforms if t == 'mat4']
    mvp = next((n for n in mats if 'ProjectionCameraWorld' in n), None)
    if not mvp:
        chain = [next((n for n in mats if n.endswith(k + 'Matrix')), None)
                 for k in ('Projection', 'Camera', 'World')]
        mvp = '*'.join(n for n in chain if n) or None
    body = []
    morph = morph_position(attr, uniforms)
    if morph:
        # Morph-target meshes blend the two target positions by Morph, 0
        # (large dial) to 1 (the small dial beside an open menu).
        body.append(f'gl_Position={mvp}*{morph};' if mvp else f'gl_Position={morph};')
    elif pos:
        p = {'vec2': f'vec4({pos},0.0,1.0)', 'vec3': f'vec4({pos},1.0)',
             'vec4': pos}.get(attr[pos], f'vec4({pos})')
        body.append(f'gl_Position={mvp}*{p};' if mvp else f'gl_Position={p};')
    else:
        body.append('gl_Position=vec4(0.0);')
    texcoords = [n for n in attr if 'TextureCoordinate' in n]
    colors = [n for n in attr if 'Color' in n]
    names = dict(uniforms)
    uv_transform = names.get('uvScale') == names.get('uvOffset') == 'vec2'
    zone = (red_zone(attr, uniforms, varyings) + tick_state(attr, uniforms, varyings)
            + atlas_state(attr, uniforms, varyings))
    for n, t in varyings:
        size = {'float': 1, 'vec2': 2, 'vec3': 3, 'vec4': 4}.get(t)
        if not size or any(z.startswith(n + '=') for z in zone):
            continue
        lower = n.lower()
        src = None
        if 'color' in lower and colors:
            src = colors[0]
        elif (size == 4 and len(texcoords) == 2 and 'texcoord' in lower
              and sum(t2 == 'vec4' and 'texcoord' in n2.lower() for n2, t2 in varyings) == 1):
            # Two morph-target UV sets packed into one vec4.
            body.append(f'{n}=vec4({texcoords[0]},{texcoords[1]});')
            continue
        elif (size == 3 and 'texcoord' in lower and len(texcoords) == 1
              and names.get('LayerRenderOpacity') == 'float'
              and attr[texcoords[0]] == 'vec2'):
            # A vec3 "texcoord" beside a layer opacity: opacity, then the UV.
            body.append(f'{n}=vec3(LayerRenderOpacity,{texcoords[0]});')
            continue
        elif n == 'vertexProperties' and size == 1 and attr.get('kzMorphTarget1Position') == 'vec3':
            # The dial position rides in the second morph target's z.
            body.append(f'{n}=kzMorphTarget1Position.z;')
            continue
        elif texcoords and size <= 2:
            src = texcoords[min(len(texcoords) - 1, int(n[-1]) if n[-1].isdigit() else 0)]
        if src and t == 'vec2' and src in texcoords and uv_transform:
            # Kanzi's texture transform.
            body.append(f'{n}={convert(src, attr[src], t)}*uvScale+uvOffset;')
        elif src:
            body.append(f'{n}={convert(src, attr[src], t)};')
        else:
            body.append(f'{n}={t}(1.0);')
    body += zone
    body += digit_cell(uniforms, varyings)
    body += needle_cell(uniforms, varyings)
    body += banner_space(uniforms, varyings)
    body += keep_alive(uniforms, body, 'gl_Position.x')
    return '\n'.join(out + ['void main(){'] + body + ['}']) + '\n'


OPACITY = ('Opacity', 'BlendIntensity', 'visibility', 'Visibility', 'fade')


def fragment(varyings, uniforms):
    varyings, uniforms = unique(varyings), unique(uniforms)
    out = ['precision mediump float;']
    out += [f'uniform {precision(t)}{t} {n};' for n, t in uniforms]
    out += [f'varying {precision(t)}{t} {n};' for n, t in varyings]
    samplers = [n for n, t in uniforms if t == 'sampler2D']
    # A texture coordinate passed as vec3/vec4 is sampled with its .xy.
    coords = ([n for n, t in varyings if t == 'vec2'] or
              [f'{n}.xy' for n, t in varyings if t in ('vec3', 'vec4') and 'TexCoord' in n])
    body = ['vec4 c=vec4(1.0);']
    names = dict(uniforms)
    if names.get('Needle_Shadow') == 'float' and samplers and coords:
        # The needle texture is a channel mask: green is the body, red the
        # highlight edge, blue the soft shadow. The shadow pass
        # (Needle_Shadow=1) draws black, the body pass a red needle.
        body += [f'highp vec4 m=texture2D({samplers[0]},{coords[0]});',
                 'if(Needle_Shadow>0.5)c=vec4(0.0,0.0,0.0,m.b*0.6);',
                 'else c=vec4(mix(vec3(0.85,0.05,0.05),vec3(1.0),m.r),m.g);']
        for n, t in uniforms:
            if t == 'float' and any(k in n for k in OPACITY):
                body.append(f'c.a*={n};')
        body += keep_alive(uniforms, body, 'c.r')
        body.append('gl_FragColor=c;')
        return '\n'.join(out + ['void main(){'] + body + ['}']) + '\n'
    if not samplers and any('refract' in n.lower() for n, _ in varyings):
        # A refraction effect whose background sampler is not declared:
        # draw it transparent, which leaves the scene underneath.
        body.append('c=vec4(0.0);')
        body += keep_alive(uniforms, body, 'c.r')
        body.append('gl_FragColor=c;')
        return '\n'.join(out + ['void main(){'] + body + ['}']) + '\n'
    space = next((n for n, t in varyings if t == 'vec4' and 'screenSpace' in n), None)
    if space and {'Mask', 'contentTexture'} <= set(samplers) and names.get('Color') == 'vec4':
        # Banner: Mask is channel-packed (green the shape, blue its
        # outline), contentTexture the layer shown inside it.
        body += [f'highp vec4 s={space};',
                 'vec4 m=texture2D(Mask,s.xy);',
                 'vec4 t=texture2D(contentTexture,s.zw);',
                 'if(s.z<0.0||s.z>1.0||s.w<0.0||s.w>1.0)t=vec4(0.0);',
                 'c=vec4(vec3(0.03)*(1.0-t.a)+t.rgb,max(m.g*0.85,t.a)*m.g);',
                 'c.rgb=mix(c.rgb,Color.rgb,m.b);',
                 'c.a=max(c.a,m.b);']
        for n, t in uniforms:
            if t == 'float' and any(k in n for k in OPACITY):
                body.append(f'c.a*={n};')
        body += keep_alive(uniforms, body, 'c.r')
        body.append(f'if(c.a<-1.0)c+=texture2D({samplers[0]},{coords[0]});' if coords else '')
        body.append('gl_FragColor=c;')
        return '\n'.join(out + ['void main(){'] + [b for b in body if b] + ['}']) + '\n'
    if samplers and coords:
        body.append(f'c=texture2D({samplers[0]},{coords[0]});')
    tint = next((n for n, t in uniforms
                 if t == 'vec4' and ('Color' in n or n in ('Ambient', 'Emissive'))), None)
    tint_v = next((n for n, t in varyings if t == 'vec4' and 'olor' in n), None)
    if tint:
        body.append(f'c*={tint};')
    if tint_v:
        body.append(f'c*={tint_v};')
    if samplers and coords and not tint and not tint_v:
        # Atlases are channel-packed grayscale images, so sampled as
        # color they draw saturated green and blue. Draw red and blue as
        # gray and drop green, which holds masks.
        body.append('c.rgb=vec3(max(c.r,c.b));')
    for n, t in uniforms:
        if t == 'float' and any(k in n for k in OPACITY):
            body.append(f'c.a*={n};')
    body += keep_alive(uniforms, body, 'c.r')
    body.append('gl_FragColor=c;')
    return '\n'.join(out + ['void main(){'] + body + ['}']) + '\n'


def translated(data, varyings, uniforms):
    """The fragment program's own logic, if ar20_fp can translate it. It
    emits premultiplied color, so the host blends ONE, ONE_MINUS_SRC_ALPHA
    (blend mode 1). Returns (source, mode) or None."""
    varyings, uniforms = unique(varyings), unique(uniforms)
    body = ar20_fp.translate(data, varyings)
    if body is None:
        return None
    out = ['precision mediump float;']
    out += [f'uniform {precision(t)}{t} {n};' for n, t in uniforms]
    out += [f'varying {precision(t)}{t} {n};' for n, t in varyings]
    return '\n'.join(out + ['void main(){'] + body + ['}']) + '\n', 1


# Fragment programs drawn from their own logic, by fnv1a64 of the binary. Each
# was checked on rendered frames before it was listed;
# ar20_fp can translate more programs than these.
TRANSLATE = frozenset({'8b46e38787aeb54b', 'c61d9795864991c4', '01fb9b6778e56b24',
                       'b56843aec8fd6bc4', 'b79acdc97fcd2da7', 'b3f74991b2a8137b',
                       '5d3178d1eb42054f', '745c427192923024',
                       '2110bafb53d08a0e', 'c3bbdf0f08b6b422',
                       '5fb9ddbf66e1c742', 'f800f7a691a62833',
                       'ef08b6fe367eb79b', '7869c8e0e44f608d',
                       '2ddfdcf8ed49025f', 'ea9f103b30c42901',
                       '6995efafc753b348', 'daa1151bf964c0fd',
                       'c273738b811c7b7c', 'a868e2d2a523d0ce',
                       '00aec8a2f070a0de', 'ce7e8601997e219d',
                       '2fe18401267c5aa8', 'bef680c532f0649b',
                       '8c6d344d0edaa6bb', '542245f7f5daac34',
                       '38b953ee32bda3d1', 'd00f589707e23ab6',
                       '6d69eec5eb9bcc01'})


def vertex_translated(data, attributes, varyings, uniforms):
    """The vertex program's own logic, if ar20_vp can decode it, declared
    like the stand-in. Returns the source or None."""
    body = ar20_vp.translate(data)
    if body is None:
        return None
    attributes, varyings, uniforms = map(unique, (attributes, varyings, uniforms))
    out = [f'attribute {precision(t)}{t} {n};' for n, t in attributes]
    out += [f'uniform {precision(t)}{t} {n};' for n, t in uniforms]
    out += [f'varying {precision(t)}{t} {n};' for n, t in varyings]
    body = body + keep_alive(uniforms, body, 'gl_Position.x')
    return '\n'.join(out + ['void main(){'] + body + ['}']) + '\n'


# Vertex programs drawn from their own logic, by fnv1a64 of the binary, checked
# the same way.
VTRANSLATE = frozenset({'0b5c4f4bed77e5bf', '5978ec5a6fff317d', '94f2fb556eda2a4a',
                        '54c8f526b83b3b8b',
                        '62a40bba7d906f3d', '4dfa39cbd10d7b80',
                        'c594a82e1679c9df',
                        'be9a59fd807338cb', 'e8ccd80af8d3fc3f',
                        '223fe1d808050136',
                        '7329100d6378c078', 'f58a097e6b9d925c', '16bb8c1ef719dc03',
                        'ab335bfef97e55f1', 'ab37eac7cee90cd1',
                        '74d4458b49cd7903', 'b2d66a7ef7e92483', 'fc00d42c114a9d09',
                        '7a6c88353cad2c04', '874a8fbb3c21d105', '32ed61e467c01ffb',
                        'af65b39152d540da', '498b568049961e88', '61cd6b744cb9c43b',
                        'eddc32a3af87db48', '4ca69c90bd8b119e', 'ee8ac2a4290dce27',
                        '7fe7e49c7a9ee45c', 'af64c5cf0cd8b95f', '83c24eecc71fe5c4',
                        '0f960feac142a477',
                        '0870f8335768ceb9', '77b35414897bdcbf'})


# Fragment programs that show an offscreen layer (ContentTex) on a plate:
# {hash: (texture coordinate, alpha scale)}. The layer holds straight alpha, so
# the stand-in premultiplies. The plate's reflection and soft borders are left
# out.
PLATE_FRAGMENTS = {'26bc918d0bae3e53': ('contentCoord.xy', 'BlendIntensity')}


def plate_fragment(varyings, uniforms, coord, scale):
    varyings, uniforms = unique(varyings), unique(uniforms)
    out = ['precision mediump float;']
    out += [f'uniform {precision(t)}{t} {n};' for n, t in uniforms]
    out += [f'varying {precision(t)}{t} {n};' for n, t in varyings]
    body = [f'vec4 c=texture2D(ContentTex,{coord});',
            f'float a=c.a*{scale};']
    body += keep_alive(uniforms, body, 'a')
    body.append('gl_FragColor=vec4(c.rgb*a,a);')
    return '\n'.join(out + ['void main(){'] + body + ['}']) + '\n'


def cache_entry_with_origin(data):
    """(source, blend mode, origin) for one binary, or None if it is not a
    shader. origin is 'decoded' for the program's own logic (ar20_fp or
    ar20_vp) and 'stand-in' otherwise; glhost uses a decoded entry before
    its built-in table and a stand-in only for hashes the table lacks."""
    info = parse(data)
    if not info:
        return None
    stage, attributes, varyings, uniforms = info
    if stage == 'fragment' and f'{fnv1a64(data):016x}' in PLATE_FRAGMENTS:
        return (plate_fragment(varyings, uniforms, *PLATE_FRAGMENTS[f'{fnv1a64(data):016x}']), 1,
                'stand-in')
    if stage == 'fragment' and f'{fnv1a64(data):016x}' in TRANSLATE:
        real = translated(data, varyings, uniforms)
        if real:
            return (*real, 'decoded')
    if stage == 'vertex':
        if f'{fnv1a64(data):016x}' in VTRANSLATE:
            real = vertex_translated(data, attributes, varyings, uniforms)
            if real:
                return real, 0, 'decoded'
        return vertex(attributes, varyings, uniforms), 0, 'stand-in'
    # Kanzi blends with straight alpha: blend mode 3 (SRC_ALPHA,
    # ONE_MINUS_SRC_ALPHA) for stand-in fragment shaders.
    return fragment(varyings, uniforms), 3, 'stand-in'


def cache_entry(data):
    """(source, blend mode) for one binary, or None if it is not a shader."""
    entry = cache_entry_with_origin(data)
    return entry and entry[:2]


def main():
    if len(sys.argv) < 3:
        sys.exit(__doc__)
    out = Path(sys.argv[1])
    out.mkdir(parents=True, exist_ok=True)
    made = skipped = exact = 0
    for path in sys.argv[2:]:
        data = Path(path).read_bytes()
        entry = cache_entry_with_origin(data)
        if not entry:
            skipped += 1
            continue
        source, mode, origin = entry
        exact += mode == 1
        key = f'{fnv1a64(data):016x}-{len(data)}'
        (out / f'{key}.glsl').write_text(source)
        (out / f'{key}.blend').write_text(f'{mode} {origin}\n')
        made += 1
    print(f'{made} shaders written ({exact} fragment programs translated), {skipped} not recognized')


if __name__ == '__main__':
    main()
