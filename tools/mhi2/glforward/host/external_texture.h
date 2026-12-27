/*
 * SPDX-License-Identifier: GPL-2.0-or-later
 * Copyright (c) 2026 seidnerj
 */
/* GL_OES_EGL_image_external on the host.
 *
 * Qualcomm clients (libipte, the display manager) bind EGLImages made from
 * Screen pixmaps to GL_TEXTURE_EXTERNAL_OES and sample them with
 * samplerExternalOES. The guest shim uploads those images' CPU pixels, so on
 * the host they are ordinary 2D textures: the target is mapped to
 * GL_TEXTURE_2D and shaders are rewritten to use sampler2D.
 */
#define TEXTURE_EXTERNAL_OES 0x8D65u

static GLenum tex_target(GLenum target)
{
    return target == TEXTURE_EXTERNAL_OES ? GL_TEXTURE_2D : target;
}

/* External textures start with LINEAR filtering and CLAMP_TO_EDGE wrapping
 * and cannot have mipmap filters or REPEAT. A 2D texture starts with
 * NEAREST_MIPMAP_LINEAR and REPEAT, which leave a texture without mipmaps
 * (or with a non-power-of-two size) incomplete, and an incomplete texture
 * samples as opaque black. Clients that rely on the external defaults (the
 * display manager sets no parameters) therefore get those defaults on
 * every bind to the external target; values a client set stay, because
 * they are always valid external values. */
static void external_texture_defaults(void)
{
    GLint value = 0;
    glGetTexParameteriv(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, &value);
    if (value != GL_NEAREST && value != GL_LINEAR)
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
    for (GLenum wrap = GL_TEXTURE_WRAP_S; wrap <= GL_TEXTURE_WRAP_T; wrap++) {
        glGetTexParameteriv(GL_TEXTURE_2D, wrap, &value);
        if (value != GL_CLAMP_TO_EDGE) glTexParameteri(GL_TEXTURE_2D, wrap, GL_CLAMP_TO_EDGE);
    }
}

/* Returns a malloc'd copy of src (len bytes, or NUL-terminated if len < 0)
 * without the external-image extension directive and with samplerExternalOES
 * replaced by sampler2D, or NULL when src does not use external images. */
static char *external_to_2d(const char *src, long len)
{
    static const char sampler[] = "samplerExternalOES";
    size_t n = len < 0 ? strlen(src) : (size_t)len;
    char *copy = malloc(n + 1);
    if (!copy) return NULL;
    memcpy(copy, src, n);
    copy[n] = 0;
    if (!strstr(copy, sampler) && !strstr(copy, "GL_OES_EGL_image_external")) {
        free(copy);
        return NULL;
    }
    char *out = malloc(n + 1), *o = out;
    if (!out) { free(copy); return NULL; }
    for (char *line = copy; *line;) {
        char *end = strchr(line, '\n');
        size_t l = end ? (size_t)(end - line + 1) : strlen(line);
        if (!(memmem(line, l, "#extension", 10) && memmem(line, l, "GL_OES_EGL_image_external", 25))) {
            for (size_t i = 0; i < l;) {
                if (i + sizeof(sampler) - 1 <= l && !memcmp(line + i, sampler, sizeof(sampler) - 1)) {
                    memcpy(o, "sampler2D", 9); o += 9; i += sizeof(sampler) - 1;
                } else {
                    *o++ = line[i++];
                }
            }
        }
        line += l;
    }
    *o = 0;
    free(copy);
    return out;
}
