/*
 * SPDX-License-Identifier: GPL-2.0-or-later
 * Copyright (c) 2026 seidnerj
 */
/* Bytes glTex(Sub)Image2D reads from client memory, shared by the guest shim
 * (which sends that many) and glhost (which drops a record carrying fewer),
 * so the two always agree. Freestanding: the guest has no libc
 * headers and links no libgcc, so no 64-bit division either. */
#ifndef PIXEL_UNPACK_H
#define PIXEL_UNPACK_H

#define PIXEL_UNPACK_UNSIZED (~0ULL)

/* Bytes one pixel of format/type takes; 0 for a pair this cannot size. */
static unsigned pixel_unpack_group(unsigned format, unsigned type)
{
    unsigned components;
    switch (format) {
    case 0x1906: case 0x1909: case 0x1902:            /* ALPHA, LUMINANCE, DEPTH_COMPONENT */
    case 0x1903: case 0x8D94:                         /* RED, RED_INTEGER */
        components = 1; break;
    case 0x190A: case 0x84F9:                         /* LUMINANCE_ALPHA, DEPTH_STENCIL */
    case 0x8227: case 0x8228:                         /* RG, RG_INTEGER */
        components = 2; break;
    case 0x1907: case 0x8D98:                         /* RGB, RGB_INTEGER */
        components = 3; break;
    case 0x1908: case 0x80E1: case 0x8D99:            /* RGBA, BGRA_EXT, RGBA_INTEGER */
        components = 4; break;
    default: return 0;
    }
    switch (type) {
    case 0x1401: case 0x1400: return components;      /* UNSIGNED_BYTE, BYTE */
    case 0x1403: case 0x1402:                         /* UNSIGNED_SHORT, SHORT */
    case 0x140B: case 0x8D61:                         /* HALF_FLOAT, HALF_FLOAT_OES */
        return components * 2;
    case 0x1405: case 0x1404: case 0x1406:            /* UNSIGNED_INT, INT, FLOAT */
        return components * 4;
    case 0x8363: case 0x8033: case 0x8034:            /* UNSIGNED_SHORT_5_6_5, 4_4_4_4, 5_5_5_1 */
        return 2;
    case 0x8368: case 0x8C3B: case 0x8C3E: case 0x84FA:   /* 2_10_10_10_REV, 10F_11F_11F_REV, 5_9_9_9_REV, 24_8 */
        return 4;
    case 0x8DAD: return 8;                            /* FLOAT_32_UNSIGNED_INT_24_8_REV */
    default: return 0;
    }
}

/* Bytes read for a w x h image under GL_UNPACK_ALIGNMENT alignment (1, 2,
 * 4 or 8, the only values GL accepts), GL_UNPACK_ROW_LENGTH row_length (0:
 * w) and the GL_UNPACK_SKIP_ROWS/PIXELS skips: every row but the last is
 * padded to the alignment. PIXEL_UNPACK_UNSIZED for a format, type or stride
 * this cannot size; 0 when nothing is read (GL rejects negative sizes). */
static unsigned long long pixel_unpack_bytes(int w, int h, unsigned format, unsigned type,
                                             int alignment, int row_length, int skip_rows, int skip_pixels)
{
    unsigned group = pixel_unpack_group(format, type);
    if (w <= 0 || h <= 0) return 0;
    if (!group) return PIXEL_UNPACK_UNSIZED;
    unsigned long long a = (unsigned long long)alignment;
    unsigned long long row = (unsigned long long)(row_length > 0 ? row_length : w) * group;
    unsigned long long stride = (row + a - 1) & ~(a - 1);
    unsigned long long rows = (unsigned long long)skip_rows + (unsigned)h - 1;
    if (rows >> 31 || stride >> 32) return PIXEL_UNPACK_UNSIZED;   /* the product could wrap */
    return rows * stride + ((unsigned long long)skip_pixels + (unsigned)w) * group;
}

#endif
