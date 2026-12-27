#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (c) 2026 seidnerj
"""Checks for ar20_glsl.py on synthetic programs and interfaces.
Run: python3 -m pytest tools/au491"""
import shutil
import subprocess
import sys
import tempfile
from pathlib import Path

import pytest

sys.path.insert(0, str(Path(__file__).resolve().parent))
import ar20_glsl  # noqa: E402
import test_ar20_fp  # noqa: E402
import test_ar20_vp  # noqa: E402


def test_repeated_varying_declared_once():
    vary = [('vTexCoord', 'vec2'), ('vTexCoord', 'vec2')]
    frag = ar20_glsl.fragment(vary, [('Texture', 'sampler2D')])
    assert frag.count('varying highp vec2 vTexCoord;') == 1, frag
    vert = ar20_glsl.vertex([('kzPosition', 'vec3')], vary, [])
    assert vert.count('varying highp vec2 vTexCoord;') == 1, vert
    assert vert.count('vTexCoord=') == 1, vert


def test_unused_uniforms_stay_active():
    uniforms = [('digit_count', 'float'), ('geartalas', 'vec2'),
                ('kzProjectionCameraWorldMatrix', 'mat4'), ('Texture', 'sampler2D')]
    vert = ar20_glsl.vertex([('kzPosition', 'vec3')], [], uniforms)
    assert 'if(digit_count<-1e30)gl_Position.x=0.0;' in vert, vert
    assert 'if(geartalas.x<-1e30)gl_Position.x=0.0;' in vert, vert
    assert 'kzProjectionCameraWorldMatrix[0][0]' not in vert, vert
    frag = ar20_glsl.fragment([], [('activeAngle', 'float'), ('BlendIntensity', 'float')])
    assert 'if(activeAngle<-1e30)c.r=0.0;' in frag, frag
    assert 'if(BlendIntensity' not in frag, frag


def test_digit_field_selects_one_cell():
    vary = [('vTexCoord', 'vec2')]
    attrs = [('kzPosition', 'vec3'), ('kzTextureCoordinate0', 'vec2')]
    speed = ar20_glsl.vertex(attrs, vary, [('digit_count', 'float')])
    assert 'vec2 g=vec2(10.0,1.0);' in speed, speed
    assert 'vTexCoord=(cell+vTexCoord)/g;' in speed, speed
    assert speed.index('vTexCoord=kzTextureCoordinate0;') < speed.index('cell+vTexCoord'), speed
    gear = ar20_glsl.vertex(attrs, vary, [('digit_count', 'float'), ('geartalas', 'vec2')])
    assert 'vec2 g=geartalas;' in gear, gear
    assert 'cell=vec2(mod(d,g.x),g.y-1.0-floor(d/g.x));' in gear, gear
    plain = ar20_glsl.vertex(attrs, vary, [])
    assert 'cell' not in plain, plain


def test_needle_uses_one_cell_and_channel_mask():
    vary = [('vTexCoord0', 'vec2')]
    vert = ar20_glsl.vertex([('kzMorphTarget0Position', 'vec3'),
                             ('kzMorphTarget0TextureCoordinate0', 'vec2')], vary,
                            [('t_needle_motionBlurLevel', 'float')])
    assert 'vTexCoord0.x=(clamp(floor(t_needle_motionBlurLevel+0.5)' in vert, vert
    assert '/8.0;' in vert, vert
    frag = ar20_glsl.fragment(vary, [('BlendIntensity', 'float'), ('Needle_Shadow', 'float'),
                                     ('Texture', 'sampler2D'), ('Whiteness', 'float')])
    assert 'if(Needle_Shadow>0.5)c=vec4(0.0,0.0,0.0,m.b*0.6);' in frag, frag
    assert 'c.a*=BlendIntensity;' in frag, frag
    assert frag.count('gl_FragColor=c;') == 1, frag


def test_needle_cell_applies_to_both_uv_sets():
    vary = [('distanceToNextLevel', 'float'), ('vTexCoord0', 'vec2'), ('vTexCoord1', 'vec2')]
    vert = ar20_glsl.vertex([('kzMorphTarget0Position', 'vec3'),
                             ('kzMorphTarget0TextureCoordinate0', 'vec2')], vary,
                            [('t_needle_motionBlurLevel', 'float')])
    assert vert.index('vTexCoord1=vTexCoord0;') > vert.index('vTexCoord0.x=(clamp('), vert
    assert 'distanceToNextLevel=1.0;' in vert, vert


def test_decoded_vertex_program_replaces_stand_in():
    data = test_ar20_vp.morph_program()
    saved = ar20_glsl.VTRANSLATE
    ar20_glsl.VTRANSLATE = saved | {f'{ar20_glsl.fnv1a64(data):016x}'}
    try:
        src, mode = ar20_glsl.cache_entry(data)
    finally:
        ar20_glsl.VTRANSLATE = saved
    assert mode == 0
    assert 'attribute highp vec3 kzMorphTarget1Position;' in src, src
    assert 'varying highp float level;' in src, src
    assert 'level=o2.x;' in src, src
    assert 'kzMorphTarget1Position.z;' not in src, src


def test_cache_records_decoded_or_stand_in():
    data = test_ar20_vp.morph_program()
    key = f'{ar20_glsl.fnv1a64(data):016x}'
    assert ar20_glsl.cache_entry_with_origin(data)[1:] == (0, 'stand-in')
    saved = ar20_glsl.VTRANSLATE
    ar20_glsl.VTRANSLATE = saved | {key}
    try:
        assert ar20_glsl.cache_entry_with_origin(data)[1:] == (0, 'decoded')
        assert ar20_glsl.cache_entry(data) == ar20_glsl.cache_entry_with_origin(data)[:2]
    finally:
        ar20_glsl.VTRANSLATE = saved
    with tempfile.TemporaryDirectory() as tmp:
        binary = Path(tmp) / 'morph.bin'
        binary.write_bytes(data)
        subprocess.run([sys.executable, Path(__file__).with_name('ar20_glsl.py'), tmp + '/out', binary],
                       check=True, capture_output=True)
        assert (Path(tmp) / 'out' / f'{key}-{len(data)}.blend').read_text() == '0 stand-in\n'


def test_glhost_prefers_decoded_cache_entry():
    libs = ['egl', 'glesv2', 'libavcodec', 'libavutil', 'libswscale']
    if not shutil.which('pkg-config') or subprocess.run(['pkg-config', '--exists', *libs]).returncode:
        pytest.skip('needs Mesa EGL/GLES and libavcodec via pkg-config')
    flags = subprocess.run(['pkg-config', '--cflags', '--libs', *libs], capture_output=True,
                           text=True, check=True).stdout.split()
    source = Path(__file__).resolve().parents[1] / 'mhi2/glforward/host/check_shader_cache_order.c'
    with tempfile.TemporaryDirectory() as tmp:
        exe = Path(tmp) / 'check_shader_cache_order'
        subprocess.run(['cc', '-O1', str(source), '-o', str(exe), *flags, '-pthread'],
                       check=True, capture_output=True)
        run = subprocess.run([str(exe)], capture_output=True, text=True)
    assert run.returncode == 0 and 'PASS' in run.stdout, run.stdout + run.stderr


def test_morph_stand_in_blends_targets_by_morph():
    attrs = [('kzMorphTarget0Position', 'vec3'), ('kzMorphTarget1Position', 'vec3'),
             ('kzMorphTarget0TextureCoordinate0', 'vec2')]
    unis = [('kzProjectionCameraWorldMatrix', 'mat4'), ('Morph', 'float')]
    src = ar20_glsl.vertex(attrs, [('vTexCoord0', 'vec2')], unis)
    assert ('gl_Position=kzProjectionCameraWorldMatrix*'
            'vec4(mix(kzMorphTarget0Position,kzMorphTarget1Position,Morph),1.0);') in src, src
    no_morph = ar20_glsl.vertex(attrs, [('vTexCoord0', 'vec2')], unis[:1])
    assert 'mix(' not in no_morph, no_morph


def test_vec3_texcoord_packs_opacity_and_uv():
    vert = ar20_glsl.vertex([('kzPosition', 'vec3'), ('kzTextureCoordinate0', 'vec2')],
                            [('vTexCoord', 'vec3')],
                            [('LayerRenderOpacity', 'float'),
                             ('kzProjectionCameraWorldMatrix', 'mat4')])
    assert 'vTexCoord=vec3(LayerRenderOpacity,kzTextureCoordinate0);' in vert, vert


def test_untinted_texture_draws_gray():
    vary = [('vTexCoord', 'vec2')]
    plain = ar20_glsl.fragment(vary, [('BlendIntensity', 'float'), ('Texture', 'sampler2D')])
    assert 'c.rgb=vec3(max(c.r,c.b));' in plain, plain
    tinted = ar20_glsl.fragment(vary, [('Color', 'vec4'), ('Texture', 'sampler2D')])
    assert 'max(c.r,c.b)' not in tinted and 'c*=Color;' in tinted, tinted


def test_vec3_texcoord_is_sampled():
    frag = ar20_glsl.fragment([('vTexCoord', 'vec3')], [('Color', 'vec4'), ('LayerRenderTexture', 'sampler2D')])
    assert 'c=texture2D(LayerRenderTexture,vTexCoord.xy);' in frag, frag


def test_banner_composites_content_layer():
    rects = [(n, 'vec2') for n in ('r_backgroundOffset', 'r_backgroundSize',
                                   'r_contentOffset', 'r_contentSize')]
    vary = [('vTexCoord', 'vec2'), ('vTexCoord_screenSpace', 'vec4')]
    vert = ar20_glsl.vertex([('kzPosition', 'vec3'), ('kzTextureCoordinate0', 'vec2')], vary,
                            [('kzProjectionCameraWorldMatrix', 'mat4')] + rects)
    assert 'highp vec4 q=vec4((px-r_backgroundOffset)/r_backgroundSize,' in vert, vert
    assert 'vTexCoord_screenSpace=vec4(q.x,1.0-q.y,q.z,1.0-q.w);' in vert, vert
    assert 'if(r_contentSize.x<-1e30)' not in vert, vert
    assert 'banner' not in ar20_glsl.vertex([('kzPosition', 'vec3')], vary, rects[:2])
    frag = ar20_glsl.fragment(vary, [('Color', 'vec4'), ('LayerRenderOpacity', 'float'),
                                     ('LayerRenderTexture', 'sampler2D'), ('Mask', 'sampler2D'),
                                     ('contentTexture', 'sampler2D')])
    assert 'texture2D(contentTexture,s.zw)' in frag, frag
    assert '1.0-s.' not in frag, frag
    assert 'c.rgb=mix(c.rgb,Color.rgb,m.b);' in frag, frag
    assert 'c.a*=LayerRenderOpacity;' in frag, frag
    assert frag.count('gl_FragColor=c;') == 1, frag


def test_uv_transform_is_applied():
    vert = ar20_glsl.vertex([('kzPosition', 'vec3'), ('kzTextureCoordinate0', 'vec2')],
                            [('vTexCoord', 'vec2')],
                            [('kzProjectionCameraWorldMatrix', 'mat4'),
                             ('uvOffset', 'vec2'), ('uvScale', 'vec2')])
    assert 'vTexCoord=kzTextureCoordinate0*uvScale+uvOffset;' in vert, vert
    assert 'uvScale.x<-1e30' not in vert, vert


def test_tick_red_zone_from_vertex_position():
    vert = ar20_glsl.vertex([('kzColor0', 'vec3'), ('kzMorphTarget0Position', 'vec3'),
                             ('kzMorphTarget0TextureCoordinate0', 'vec2')],
                            [('RedActive', 'float'), ('redAreaThreshold', 'float'),
                             ('vTexCoord0', 'vec2')],
                            [('kzProjectionCameraWorldMatrix', 'mat4'),
                             ('t_redAreaStart', 'float')])
    assert 'redAreaThreshold=step(t_redAreaStart,kzColor0.y);' in vert, vert
    assert 'RedActive=1.0;' in vert, vert
    assert 'RedActive=kzMorphTarget0TextureCoordinate0.x;' not in vert, vert


def test_ticks_active_and_visible():
    vary = [('ActiveThreshold', 'float'), ('Vanish', 'float'), ('vTexCoord0', 'vec2'),
            ('vTexCoord1', 'vec2'), ('vertexProperties', 'vec4')]
    vert = ar20_glsl.vertex([('kzColor0', 'vec4'), ('kzMorphTarget0Position', 'vec3'),
                             ('kzMorphTarget0TextureCoordinate0', 'vec2')], vary,
                            [('activeAngle', 'float'), ('kzProjectionCameraWorldMatrix', 'mat4')])
    assert 'Vanish=0.0;' in vert and 'ActiveThreshold=1.0;' in vert, vert
    assert 'Vanish=kzMorphTarget0TextureCoordinate0.x;' not in vert, vert
    assert 'ActiveThreshold=kzMorphTarget0TextureCoordinate0.x;' not in vert, vert


def test_atlas_thresholds_held():
    vary = [('ActiveThreshold', 'float'), ('LIM_inactiveThreshold', 'float'),
            ('vTexCoord0', 'vec2'), ('vTexCoord1', 'vec2'), ('vertexProperties', 'vec3')]
    vert = ar20_glsl.vertex([('kzColor0', 'vec3'), ('kzMorphTarget0Position', 'vec3'),
                             ('kzMorphTarget0TextureCoordinate0', 'vec2')], vary,
                            [('activeAngle', 'float'), ('kzProjectionCameraWorldMatrix', 'mat4'),
                             ('t_LIM_DeactiveAreaStart', 'float')])
    assert 'ActiveThreshold=1.0;' in vert and 'LIM_inactiveThreshold=1.0;' in vert, vert
    assert 'ActiveThreshold=kzMorphTarget0TextureCoordinate0.x;' not in vert, vert


def test_vec4_texcoord_packs_two_morph_uv_sets():
    vert = ar20_glsl.vertex([('kzMorphTarget0Position', 'vec3'),
                             ('kzMorphTarget0TextureCoordinate0', 'vec2'),
                             ('kzMorphTarget1Position', 'vec3'),
                             ('kzMorphTarget1TextureCoordinate1', 'vec2')],
                            [('vTexCoord', 'vec4'), ('vertexProperties', 'float')],
                            [('Morph', 'float'), ('kzProjectionCameraWorldMatrix', 'mat4')])
    assert ('vTexCoord=vec4(kzMorphTarget0TextureCoordinate0,'
            'kzMorphTarget1TextureCoordinate1);') in vert, vert
    vert3 = ar20_glsl.vertex([('kzMorphTarget0Position', 'vec3'),
                              ('kzMorphTarget0TextureCoordinate0', 'vec2'),
                              ('kzMorphTarget1TextureCoordinate1', 'vec2'),
                              ('kzMorphTarget2TextureCoordinate2', 'vec2')],
                             [('vTexCoord', 'vec4'), ('vTexCoord1', 'vec4')],
                             [('kzProjectionCameraWorldMatrix', 'mat4')])
    assert 'vTexCoord=vec4(1.0);' in vert3 and 'vTexCoord1=vec4(1.0);' in vert3, vert3


def test_dial_position_from_morph_target1_z():
    vert = ar20_glsl.vertex([('kzMorphTarget0Position', 'vec3'),
                             ('kzMorphTarget0TextureCoordinate0', 'vec2'),
                             ('kzMorphTarget1Position', 'vec3'),
                             ('kzMorphTarget1TextureCoordinate1', 'vec2')],
                            [('vTexCoord', 'vec4'), ('vertexProperties', 'float')],
                            [('Morph', 'float'), ('kzProjectionCameraWorldMatrix', 'mat4')])
    assert 'vertexProperties=kzMorphTarget1Position.z;' in vert, vert


def test_refraction_without_sampler_is_transparent():
    frag = ar20_glsl.fragment([('refractCoord', 'vec4'), ('texCoord', 'vec2')], [])
    assert 'c=vec4(0.0);' in frag, frag
    plain = ar20_glsl.fragment([('texCoord', 'vec2')], [])
    assert 'c=vec4(0.0);' not in plain, plain


def test_translatable_fragment_uses_real_program():
    data = test_ar20_fp.binary(test_ar20_fp.premultiply(), test_ar20_fp.blend())
    src, mode = ar20_glsl.translated(data, [('vTexCoord', 'vec2')],
                                     [('BlendIntensity', 'float'), ('Texture', 'sampler2D')])
    assert mode == 1, mode
    assert 'uniform highp float BlendIntensity;' in src and 'varying highp vec2 vTexCoord;' in src, src
    assert 'texture2D(Texture,' in src and 'gl_FragColor=vec4(' in src, src
    bad = test_ar20_fp.binary(test_ar20_fp.premultiply(),
                              test_ar20_fp.blend(red_factor=test_ar20_fp.opnd(test_ar20_fp.ONE_REG, 1)))
    assert ar20_glsl.translated(bad, [('vTexCoord', 'vec2')], []) is None


def test_only_listed_programs_are_translated():
    data = test_ar20_fp.binary(test_ar20_fp.premultiply(), test_ar20_fp.blend())
    assert ar20_glsl.cache_entry(data)[1] == 3
    saved = ar20_glsl.TRANSLATE
    ar20_glsl.TRANSLATE = saved | {f'{ar20_glsl.fnv1a64(data):016x}'}
    try:
        assert ar20_glsl.cache_entry(data)[1] == 1
    finally:
        ar20_glsl.TRANSLATE = saved


@test_ar20_vp.needs_corpus
def test_listed_programs_decode():
    for key, data in sorted(test_ar20_vp.CORPUS.items()):
        if key in ar20_glsl.TRANSLATE | ar20_glsl.VTRANSLATE:
            assert ar20_glsl.cache_entry_with_origin(data)[2] == 'decoded', key


def test_speedometer_ticks_use_their_own_program():
    # The program turns marked ticks red; the stand-in draws every tick white.
    key = '77b35414897bdcbf'
    assert key in ar20_glsl.VTRANSLATE
    if key not in test_ar20_vp.CORPUS:
        pytest.skip('tick program not in the shader dump (SHADER_DUMP_DIR)')
    data = test_ar20_vp.CORPUS[key]
    src, mode, origin = ar20_glsl.cache_entry_with_origin(data)
    assert (mode, origin) == (0, 'decoded')
    body = src[src.index('void main(){'):]
    for name in ('kzColor0', 'activeAngle', 'RedDots',
                 'ActiveThreshold=', 'Vanish=', 'vertexProperties='):
        assert name in body, (name, src)
    assert 'vertexProperties=vec4(1.0)' not in body, src
