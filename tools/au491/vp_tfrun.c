/*
 * SPDX-License-Identifier: GPL-2.0-or-later
 * Copyright (c) 2026 seidnerj
 */
/* Run one GLSL ES vertex shader on Mesa (surfaceless EGL, GLES 3) and print
 * its outputs via transform feedback (test_ar20_vp.py builds and drives it).
 *   SRC <bytes>\n<source>
 *   ATTR <name> v0 v1 v2 v3
 *   UNIF <name> <n> v...        (n = 1..4 or 16 for mat4)
 *   OUT <name> <n>
 *   RUN
 * prints "OUT <name> v..." per output, or "ERR <log>". */
#include <EGL/egl.h>
#include <EGL/eglext.h>
#include <GLES3/gl3.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static char names[64][128];
static int sizes[64], nout;

int main(void)
{
    EGLDisplay d = eglGetPlatformDisplay(EGL_PLATFORM_SURFACELESS_MESA, NULL, NULL);
    if (!eglInitialize(d, NULL, NULL)) { puts("ERR egl"); return 1; }
    eglBindAPI(EGL_OPENGL_ES_API);
    const EGLint ca[] = {EGL_RENDERABLE_TYPE, EGL_OPENGL_ES3_BIT, EGL_SURFACE_TYPE, EGL_PBUFFER_BIT, EGL_NONE};
    EGLConfig cfg; EGLint n;
    if (!eglChooseConfig(d, ca, &cfg, 1, &n) || !n) { puts("ERR config"); return 1; }
    const EGLint xa[] = {EGL_CONTEXT_CLIENT_VERSION, 3, EGL_NONE};
    EGLContext c = eglCreateContext(d, cfg, EGL_NO_CONTEXT, xa);
    const EGLint pa[] = {EGL_WIDTH, 4, EGL_HEIGHT, 4, EGL_NONE};
    EGLSurface s = eglCreatePbufferSurface(d, cfg, pa);
    eglMakeCurrent(d, s, s, c);

    char line[8192], *src = NULL;
    GLuint prog = 0;
    struct { char name[128]; float v[4]; } attrs[16]; int nattr = 0;
    struct { char name[128]; int n; float v[16]; } unifs[32]; int nunif = 0;
    while (fgets(line, sizeof line, stdin)) {
        if (!strncmp(line, "SRC ", 4)) {
            long len = atol(line + 4);
            src = malloc(len + 1);
            if (fread(src, 1, len, stdin) != (size_t)len) { puts("ERR short"); return 1; }
            src[len] = 0;
        } else if (!strncmp(line, "ATTR ", 5)) {
            sscanf(line + 5, "%127s %f %f %f %f", attrs[nattr].name, &attrs[nattr].v[0], &attrs[nattr].v[1],
                   &attrs[nattr].v[2], &attrs[nattr].v[3]);
            nattr++;
        } else if (!strncmp(line, "UNIF ", 5)) {
            char *p = line + 5; int used;
            sscanf(p, "%127s %d%n", unifs[nunif].name, &unifs[nunif].n, &used); p += used;
            for (int i = 0; i < unifs[nunif].n; i++) { unifs[nunif].v[i] = strtof(p, &p); }
            nunif++;
        } else if (!strncmp(line, "OUT ", 4)) {
            sscanf(line + 4, "%127s %d", names[nout], &sizes[nout]);
            nout++;
        } else if (!strncmp(line, "RUN", 3)) {
            break;
        }
    }
    const char *fs = "precision mediump float;void main(){gl_FragColor=vec4(0.0);}";
    GLuint vs = glCreateShader(GL_VERTEX_SHADER), f = glCreateShader(GL_FRAGMENT_SHADER);
    glShaderSource(vs, 1, (const char **)&src, NULL); glCompileShader(vs);
    GLint ok; char log[4096];
    glGetShaderiv(vs, GL_COMPILE_STATUS, &ok);
    if (!ok) { glGetShaderInfoLog(vs, sizeof log, NULL, log); printf("ERR compile %s\n", log); return 0; }
    glShaderSource(f, 1, &fs, NULL); glCompileShader(f);
    prog = glCreateProgram(); glAttachShader(prog, vs); glAttachShader(prog, f);
    for (int i = 0; i < nattr; i++) glBindAttribLocation(prog, i, attrs[i].name);
    const char *tf[64];
    for (int i = 0; i < nout; i++) tf[i] = names[i];
    glTransformFeedbackVaryings(prog, nout, tf, GL_INTERLEAVED_ATTRIBS);
    glLinkProgram(prog);
    glGetProgramiv(prog, GL_LINK_STATUS, &ok);
    if (!ok) { glGetProgramInfoLog(prog, sizeof log, NULL, log); printf("ERR link %s\n", log); return 0; }
    glUseProgram(prog);
    for (int i = 0; i < nattr; i++) glVertexAttrib4fv(i, attrs[i].v);
    for (int i = 0; i < nunif; i++) {
        GLint loc = glGetUniformLocation(prog, unifs[i].name);
        if (loc < 0) continue;
        switch (unifs[i].n) {
        case 1: glUniform1fv(loc, 1, unifs[i].v); break;
        case 2: glUniform2fv(loc, 1, unifs[i].v); break;
        case 3: glUniform3fv(loc, 1, unifs[i].v); break;
        case 4: glUniform4fv(loc, 1, unifs[i].v); break;
        case 16: glUniformMatrix4fv(loc, 1, GL_FALSE, unifs[i].v); break;
        }
    }
    int total = 0;
    for (int i = 0; i < nout; i++) total += sizes[i];
    GLuint buf; glGenBuffers(1, &buf);
    glBindBuffer(GL_TRANSFORM_FEEDBACK_BUFFER, buf);
    glBufferData(GL_TRANSFORM_FEEDBACK_BUFFER, total * 4, NULL, GL_STATIC_READ);
    glBindBufferBase(GL_TRANSFORM_FEEDBACK_BUFFER, 0, buf);
    glEnable(GL_RASTERIZER_DISCARD);
    glBeginTransformFeedback(GL_POINTS);
    glDrawArrays(GL_POINTS, 0, 1);
    glEndTransformFeedback();
    float *out = glMapBufferRange(GL_TRANSFORM_FEEDBACK_BUFFER, 0, total * 4, GL_MAP_READ_BIT);
    if (!out) { printf("ERR map %x\n", glGetError()); return 0; }
    for (int i = 0, k = 0; i < nout; i++) {
        printf("OUT %s", names[i]);
        for (int j = 0; j < sizes[i]; j++) printf(" %.9g", out[k++]);
        printf("\n");
    }
    return 0;
}
