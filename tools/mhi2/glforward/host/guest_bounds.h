/*
 * SPDX-License-Identifier: GPL-2.0-or-later
 * Copyright (c) 2026 seidnerj
 *
 * Guest-supplied sizes checked against what the guest actually sent.
 * A record whose sizes would make GL read past its payload is dropped, and
 * each call site logs its first drop. */
#ifndef GUEST_BOUNDS_H
#define GUEST_BOUNDS_H

#define GUEST_DROP(...) do { static bool logged_; if (!logged_) { logged_ = true; \
    fprintf(stderr, "glhost: dropped " __VA_ARGS__); } } while (0)

/* Payload bytes [offset, offset + n) lie inside a record of len bytes. */
static bool payload_holds(uint32_t len, uint32_t offset, uint32_t n)
{
    return (uint64_t)offset + n <= len;
}

/* GL_UNPACK_ROW_LENGTH and the skips exist from GLES 3; querying them on a
 * GLES 2 context would leave an error the guest reads with glGetError. */
static bool gles3_context(void)
{
    static int gles3 = -1;
    if (gles3 < 0) {
        const char *version = (const char *)glGetString(GL_VERSION);
        gles3 = version && !strncmp(version, "OpenGL ES 3", 11);
    }
    return gles3;
}

/* Bytes glTex(Sub)Image2D reads for a w x h image under the current
 * GL_UNPACK_* state; UINT64_MAX for a format or type it cannot size. */
static uint64_t texture_upload_bytes(int32_t w, int32_t h, uint32_t format, uint32_t type)
{
    unsigned components, group;
    if (w <= 0 || h <= 0) return 0;   /* nothing read (GL rejects negatives) */
    switch (format) {
    case GL_ALPHA: case GL_LUMINANCE: case GL_DEPTH_COMPONENT:
    case 0x1903: case 0x8D94:                         /* RED, RED_INTEGER */
        components = 1; break;
    case GL_LUMINANCE_ALPHA: case 0x84F9:             /* DEPTH_STENCIL */
    case 0x8227: case 0x8228:                         /* RG, RG_INTEGER */
        components = 2; break;
    case GL_RGB: case 0x8D98:                         /* RGB_INTEGER */
        components = 3; break;
    case GL_RGBA: case 0x80E1: case 0x8D99:           /* BGRA_EXT, RGBA_INTEGER */
        components = 4; break;
    default: return UINT64_MAX;
    }
    switch (type) {
    case GL_UNSIGNED_BYTE: case GL_BYTE: group = components; break;
    case GL_UNSIGNED_SHORT: case GL_SHORT:
    case 0x140B: case 0x8D61:                         /* HALF_FLOAT, HALF_FLOAT_OES */
        group = components * 2; break;
    case GL_UNSIGNED_INT: case GL_INT: case GL_FLOAT: group = components * 4; break;
    case GL_UNSIGNED_SHORT_5_6_5: case GL_UNSIGNED_SHORT_4_4_4_4: case GL_UNSIGNED_SHORT_5_5_5_1:
        group = 2; break;
    case 0x8368: case 0x8C3B: case 0x8C3E: case 0x84FA:   /* 2_10_10_10_REV, 10F_11F_11F_REV, 5_9_9_9_REV, 24_8 */
        group = 4; break;
    case 0x8DAD: group = 8; break;                    /* FLOAT_32_UNSIGNED_INT_24_8_REV */
    default: return UINT64_MAX;
    }
    GLint alignment = 4, row_length = 0, skip_rows = 0, skip_pixels = 0;
    glGetIntegerv(GL_UNPACK_ALIGNMENT, &alignment);
    if (gles3_context()) {
        glGetIntegerv(0x0CF2, &row_length);           /* GL_UNPACK_ROW_LENGTH */
        glGetIntegerv(0x0CF3, &skip_rows);            /* GL_UNPACK_SKIP_ROWS */
        glGetIntegerv(0x0CF4, &skip_pixels);          /* GL_UNPACK_SKIP_PIXELS */
    }
    uint64_t row = (uint64_t)(row_length > 0 ? row_length : w) * group;
    uint64_t stride = (row + alignment - 1) / alignment * alignment, bytes;
    if (__builtin_mul_overflow((uint64_t)skip_rows + h - 1, stride, &bytes) ||
        __builtin_add_overflow(bytes, ((uint64_t)skip_pixels + w) * group, &bytes)) return UINT64_MAX;
    return bytes;
}

static unsigned index_bytes(uint32_t type)
{
    return type == GL_UNSIGNED_BYTE ? 1 : type == GL_UNSIGNED_SHORT ? 2 : type == GL_UNSIGNED_INT ? 4 : 0;
}

/* Largest of count indices of type in the bound element array buffer from
 * byte offset; UINT32_MAX when they cannot be read. */
static uint32_t buffered_max_index(uint32_t count, uint32_t type, uint32_t offset)
{
    uint32_t maximum = UINT32_MAX;
    unsigned width = index_bytes(type);
    GLint size = 0;
    glGetBufferParameteriv(GL_ELEMENT_ARRAY_BUFFER, GL_BUFFER_SIZE, &size);
    void *(*map)(GLenum, GLintptr, GLsizeiptr, GLbitfield) = (void *)eglGetProcAddress("glMapBufferRange");
    GLboolean (*unmap)(GLenum) = (void *)eglGetProcAddress("glUnmapBuffer");
    if (width && count && map && unmap && (uint64_t)offset+(uint64_t)count*width <= (uint32_t)size) {
        const uint8_t *indices = map(GL_ELEMENT_ARRAY_BUFFER, offset, (size_t)count*width, 1 /* GL_MAP_READ_BIT */);
        if (indices) {
            maximum = 0;
            for (uint32_t i = 0; i < count; i++) {
                uint32_t value = 0;
                memcpy(&value, indices+(size_t)i*width, width);
                if (value > maximum) maximum = value;
            }
            unmap(GL_ELEMENT_ARRAY_BUFFER);
        }
    }
    return maximum;
}

/* Bytes one element of a vertex attribute takes; 0 for a type GL cannot fetch. */
static unsigned attribute_bytes(GLint size, GLint type)
{
    switch (type) {
    case GL_BYTE: case GL_UNSIGNED_BYTE: return size;
    case GL_SHORT: case GL_UNSIGNED_SHORT: case 0x140B: case 0x8D61: return size * 2;   /* + HALF_FLOAT(_OES) */
    case GL_INT: case GL_UNSIGNED_INT: case GL_FLOAT: case GL_FIXED: return size * 4;
    case 0x8368: case 0x8D9F: return 4;               /* (UNSIGNED_)INT_2_10_10_10_REV */
    default: return 0;
    }
}

/* Last vertex every enabled client array (an attribute with no buffer)
 * holds: INT64_MAX with no client array, -1 when one holds none or is not
 * glhost's copy of the guest's array (record 128). */
static int64_t client_arrays_last_vertex(void)
{
    static GLint attributes;
    if (!attributes) glGetIntegerv(GL_MAX_VERTEX_ATTRIBS, &attributes);
    int64_t last = INT64_MAX;
    for (GLint i = 0; i < attributes; i++) {
        GLint enabled = 0, buffer = 0, size = 0, type = 0, stride = 0;
        void *pointer = NULL;
        glGetVertexAttribiv(i, GL_VERTEX_ATTRIB_ARRAY_ENABLED, &enabled);
        if (!enabled) continue;
        glGetVertexAttribiv(i, GL_VERTEX_ATTRIB_ARRAY_BUFFER_BINDING, &buffer);
        if (buffer) continue;
        glGetVertexAttribPointerv(i, GL_VERTEX_ATTRIB_ARRAY_POINTER, &pointer);
        if (i >= 16 || !pointer || pointer != blend->client_arrays[i]) return -1;
        glGetVertexAttribiv(i, GL_VERTEX_ATTRIB_ARRAY_SIZE, &size);
        glGetVertexAttribiv(i, GL_VERTEX_ATTRIB_ARRAY_TYPE, &type);
        glGetVertexAttribiv(i, GL_VERTEX_ATTRIB_ARRAY_STRIDE, &stride);
        unsigned element = attribute_bytes(size, type), bytes = blend->client_array_bytes[i];
        if (!element || bytes < element) return -1;
        int64_t held = (bytes - element) / (stride ? (unsigned)stride : element);
        if (held < last) last = held;
    }
    return last;
}

/* Whether draw record op (31 glDrawArrays {mode, first, count}; 32
 * glDrawElements {mode, count, type, offset} from the bound index buffer;
 * 129 the same with inline indices) fetches only vertices that its client
 * arrays hold. */
static bool draw_in_bounds(uint32_t op, const uint8_t *p)
{
    int32_t count = i32(p, op == 31 ? 8 : 4);
    if (count <= 0) return true;                      /* nothing fetched (GL rejects < 0) */
    if (op == 32) {
        GLint ebo = 0;
        glGetIntegerv(GL_ELEMENT_ARRAY_BUFFER_BINDING, &ebo);
        if (!ebo) {
            GUEST_DROP("glDrawElements without an index buffer (indices at host address %#x)\n", u32(p,12));
            return false;
        }
    }
    int64_t last = client_arrays_last_vertex();
    if (last == INT64_MAX) return true;
    uint64_t needed = 0;
    if (op == 31) {
        if (i32(p,4) < 0) return true;                /* GL rejects it */
        needed = (uint64_t)i32(p,4) + count - 1;
    } else if (!index_bytes(u32(p,8))) {
        return true;                                  /* GL rejects the type */
    } else if (op == 32) {
        needed = buffered_max_index(count, u32(p,8), u32(p,12));
    } else {
        for (int32_t i = 0; i < count; i++) {         /* record 129 carries count indices */
            uint32_t value = 0;
            memcpy(&value, p + 16 + (size_t)i * index_bytes(u32(p,8)), index_bytes(u32(p,8)));
            if (value > needed) needed = value;
        }
    }
    if ((int64_t)needed <= last) return true;
    if (op == 31) GUEST_DROP("glDrawArrays to vertex %llu of client arrays holding %lld\n",
                             (unsigned long long)needed, (long long)last + 1);
    else if (op == 32) GUEST_DROP("glDrawElements to vertex %llu of client arrays holding %lld\n",
                                  (unsigned long long)needed, (long long)last + 1);
    else GUEST_DROP("glDrawElements (inline indices) to vertex %llu of client arrays holding %lld\n",
                    (unsigned long long)needed, (long long)last + 1);
    return false;
}

#endif
