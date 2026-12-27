/*
 * SPDX-License-Identifier: GPL-2.0-or-later
 * Copyright (c) 2026 seidnerj
 */
/* Qualcomm Adreno program binaries (GL_Z400_BINARY_AMD) from glProgramBinaryOES.
 *
 * The blob is a list of sections separated by the word 0xba5eba11. Its last
 * non-empty section holds the program's original GLSL, every byte XORed with
 * 0xff: the vertex source, a NUL, the fragment source, a NUL. Checked against
 * every application blob in MHI2Q firmware P5092 (200 programs); the driver's
 * own internal programs carry no source and are never submitted by clients.
 * The host compiles that source instead of the Adreno machine code.
 */
#include <ctype.h>

#define PROGRAM_BINARY_Z400 0x8740u

/* Returns malloc'd vertex and fragment sources, or false. */
static bool program_binary_sources(const uint8_t *blob, size_t size,
                                   char **vertex, char **fragment)
{
    static const uint8_t marker[4] = {0x11, 0xba, 0x5e, 0xba};
    size_t start = 0, end = size, last = SIZE_MAX, previous = SIZE_MAX;

    *vertex = *fragment = NULL;
    for (size_t i = 0; i + 4 <= size; i++) {
        if (!memcmp(blob + i, marker, 4)) {
            previous = last;
            last = i;
        }
    }
    if (last == SIZE_MAX) return false;
    start = last + 4;
    if (start == size) {                     /* trailing empty section */
        if (previous == SIZE_MAX) return false;
        start = previous + 4;
        end = last;
    }
    size_t n = end - start;
    char *text = malloc(n + 1);
    if (!text) return false;
    for (size_t i = 0; i < n; i++) text[i] = (char)(blob[start + i] ^ 0xff);
    text[n] = 0;
    size_t vlen = strnlen(text, n);
    if (vlen >= n || !strstr(text, "gl_Position")) { free(text); return false; }
    const char *fs = text + vlen + 1;
    if (!strstr(fs, "gl_Frag")) { free(text); return false; }
    *vertex = strdup(text);
    *fragment = strdup(fs);
    free(text);
    if (!*vertex || !*fragment) {
        free(*vertex); free(*fragment); *vertex = *fragment = NULL;
        return false;
    }
    return true;
}

/*
 * GLSL ES requires a uniform used by both stages to have the same precision.
 * The Adreno compiler does not check this, and some firmware programs rely
 * on it (USERHINT.kzb: "uniform mediump float Morph" in the vertex shader,
 * a lowp default in the fragment shader); Mesa rejects them at link time.
 * Returns a malloc'd copy of src with every float or int uniform declared
 * highp, which Mesa computes the same way on this host.
 */
static char *relax_uniform_precision(const char *src)
{
    static const char *const types[] = {
        "float", "vec2", "vec3", "vec4", "mat2", "mat3", "mat4",
        "int", "ivec2", "ivec3", "ivec4",
    };
    size_t n = strlen(src);
    char *out = malloc(n * 2 + 1), *o = out;
    const char *p = src;

    if (!out) return NULL;
    while (*p) {
        bool word_start = p == src || !(isalnum((unsigned char)p[-1]) || p[-1] == '_');
        if (word_start && !strncmp(p, "uniform", 7) && isspace((unsigned char)p[7])) {
            const char *q = p + 7;
            while (isspace((unsigned char)*q)) q++;
            const char *type = q;
            for (const char *pr = "lowp\0mediump\0highp\0"; *pr; pr += strlen(pr) + 1) {
                size_t l = strlen(pr);
                if (!strncmp(q, pr, l) && isspace((unsigned char)q[l])) {
                    type = q + l;
                    while (isspace((unsigned char)*type)) type++;
                    break;
                }
            }
            for (size_t i = 0; i < sizeof(types) / sizeof(types[0]); i++) {
                size_t l = strlen(types[i]);
                if (!strncmp(type, types[i], l) && !(isalnum((unsigned char)type[l]) || type[l] == '_')) {
                    o += sprintf(o, "uniform highp ");
                    p = type;
                    break;
                }
            }
            if (p != type) *o++ = *p++;
            continue;
        }
        *o++ = *p++;
    }
    *o = 0;
    return out;
}

static GLint program_binary_compile_link(GLuint program, const char *vs, const char *fs,
                                         bool report);

/* Compile the blob's source into the existing host program object. */
/* Whether the last program_binary_link rewrote an external sampler. */
static bool program_binary_external;

static bool program_binary_link(GLuint program, const uint8_t *blob, size_t size)
{
    char *vs, *fs;
    program_binary_external = false;
    if (!program_binary_sources(blob, size, &vs, &fs)) return false;
    for (char **stage = &vs; stage; stage = stage == &vs ? &fs : NULL) {
        char *plain = external_to_2d(*stage, -1);
        if (plain) { free(*stage); *stage = plain; program_binary_external = true; }
    }
    GLint linked = program_binary_compile_link(program, vs, fs, false);
    if (!linked) {
        char *rvs = relax_uniform_precision(vs), *rfs = relax_uniform_precision(fs);
        if (rvs && rfs) linked = program_binary_compile_link(program, rvs, rfs, true);
        free(rvs); free(rfs);
    }
    free(vs); free(fs);
    return linked;
}

static GLint program_binary_compile_link(GLuint program, const char *vs, const char *fs,
                                         bool report)
{
    const char *src[2] = {vs, fs};
    const GLenum type[2] = {GL_VERTEX_SHADER, GL_FRAGMENT_SHADER};
    GLuint shader[2];
    GLint ok = 1;
    for (int i = 0; i < 2; i++) {
        shader[i] = glCreateShader(type[i]);
        glShaderSource(shader[i], 1, &src[i], NULL);
        glCompileShader(shader[i]);
        GLint compiled = 0;
        glGetShaderiv(shader[i], GL_COMPILE_STATUS, &compiled);
        if (!compiled && report) {
            char log[1024] = "";
            glGetShaderInfoLog(shader[i], sizeof(log), NULL, log);
            fprintf(stderr, "program binary %s shader: %s\n", i ? "fragment" : "vertex", log);
        }
        ok &= compiled != 0;
        glAttachShader(program, shader[i]);
    }
    glLinkProgram(program);
    GLint linked = 0;
    glGetProgramiv(program, GL_LINK_STATUS, &linked);
    if (!linked && report) {
        char log[1024] = "";
        glGetProgramInfoLog(program, sizeof(log), NULL, log);
        fprintf(stderr, "program binary link: %s\n", log);
    }
    for (int i = 0; i < 2; i++) { glDetachShader(program, shader[i]); glDeleteShader(shader[i]); }
    return ok && linked;
}
