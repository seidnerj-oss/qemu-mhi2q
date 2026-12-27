/*
 * QNX boot image (startup header + imagefs) helpers
 *
 * The boot file system is loaded into RAM as part of the boot image, so a
 * machine can add files to it while loading, the way other boards take an
 * initrd.  Nothing is written back to the image the user supplied.
 *
 * Layouts follow the public QNX headers sys/startup.h and sys/image.h.
 *
 * Copyright (c) 2026 seidnerj
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include "qemu/bswap.h"
#include "qemu/cutils.h"
#include "qapi/error.h"
#include "hw/arm/qnx_ifs.h"

/* struct startup_header */
#define STARTUP_IMAGE_PADDR     0x14
#define STARTUP_RAM_SIZE        0x1c
#define STARTUP_STARTUP_SIZE    0x20
#define STARTUP_STORED_SIZE     0x24
#define STARTUP_IMAGEFS_SIZE    0x2c
#define STARTUP_HEADER_SIZE     0x100

/* struct image_header */
#define IMAGE_SIGNATURE         "imagefs"
#define IMAGE_SIZE              0x08
#define IMAGE_HDR_DIR_SIZE      0x0c
#define IMAGE_DIR_OFFSET        0x10
#define IMAGE_SCRIPT_INO        0x24
#define IMAGE_HEADER_SIZE       0x58
#define IMAGE_TRAILER_SIZE      4       /* checksum: all words sum to zero */

/* union image_dirent, regular file */
#define DIRENT_SIZE             0x00    /* 16 bits */
#define DIRENT_INO              0x04
#define DIRENT_MODE             0x08
#define DIRENT_FILE_OFFSET      0x18
#define DIRENT_FILE_SIZE        0x1c
#define DIRENT_FILE_PATH        0x20
#define DIRENT_INO_MASK         0x00ffffff

#define QNX_S_IFMT              0170000
#define QNX_S_IFREG             0100000

/* struct script_cmd: 16-bit size, type, spare, then two C strings */
#define SCRIPT_SYMLINK          4

#define GUEST_PAGE              0x1000
#define GUEST_DIR               "emu"

/* Collect the paths of all regular files below root/rel, sorted by name. */
static bool collect_files(const char *root, const char *rel, GPtrArray *files,
                          Error **errp)
{
    g_autofree char *path = g_build_filename(root, rel, NULL);
    g_autoptr(GError) err = NULL;
    g_autoptr(GPtrArray) names = g_ptr_array_new_with_free_func(g_free);
    GDir *dir = g_dir_open(path, 0, &err);
    const char *name;

    if (!dir) {
        error_setg(errp, "cannot read %s: %s", path, err->message);
        return false;
    }
    while ((name = g_dir_read_name(dir))) {
        g_ptr_array_add(names, g_strdup(name));
    }
    g_dir_close(dir);
    g_ptr_array_sort(names, (GCompareFunc)qemu_pstrcmp0);

    for (guint i = 0; i < names->len; i++) {
        const char *entry = g_ptr_array_index(names, i);
        g_autofree char *sub = *rel ? g_strdup_printf("%s/%s", rel, entry)
                                    : g_strdup(entry);
        g_autofree char *full = g_build_filename(root, sub, NULL);

        if (g_file_test(full, G_FILE_TEST_IS_DIR)) {
            if (!collect_files(root, sub, files, errp)) {
                return false;
            }
        } else if (g_file_test(full, G_FILE_TEST_IS_REGULAR)) {
            g_ptr_array_add(files, g_steal_pointer(&sub));
        }
    }
    return true;
}

static void append_zero(GByteArray *a, size_t n)
{
    size_t old = a->len;

    g_byte_array_set_size(a, old + n);
    memset(a->data + old, 0, n);
}

/* Guest page alignment is by physical address, not by file offset. */
static void align_to_page(GByteArray *a, uint32_t base)
{
    append_zero(a, -(base + a->len) & (GUEST_PAGE - 1));
}

static void append_symlink(GByteArray *script, const char *rel)
{
    g_autofree char *target = g_strdup_printf("/" GUEST_DIR "/%s", rel);
    g_autofree char *link = g_strdup_printf("/%s", rel);
    size_t body = strlen(target) + 1 + strlen(link) + 1;
    uint8_t head[4] = { 0, 0, SCRIPT_SYMLINK, 0 };

    stw_le_p(head, ROUND_UP(sizeof(head) + body, 4));
    g_byte_array_append(script, head, sizeof(head));
    g_byte_array_append(script, (uint8_t *)target, strlen(target) + 1);
    g_byte_array_append(script, (uint8_t *)link, strlen(link) + 1);
    append_zero(script, ROUND_UP(body, 4) - body);
}

uint8_t *qnx_ifs_add_files(const uint8_t *image, size_t *size, size_t startup,
                           const char *dir, Error **errp)
{
    g_autoptr(GPtrArray) files = g_ptr_array_new_with_free_func(g_free);
    g_autoptr(GByteArray) script = g_byte_array_new();
    g_autoptr(GByteArray) out = NULL;
    uint32_t base, ifs, ifs_size, dir_end, pos, first_data, ino = 0;
    uint32_t script_ino, script_ent = 0, script_off, script_size, sum = 0;

    if (startup > *size || *size - startup < STARTUP_HEADER_SIZE) {
        error_setg(errp, "boot image is too small for a startup header");
        return NULL;
    }
    base = ldl_le_p(image + startup + STARTUP_IMAGE_PADDR) - startup;
    ifs = startup + ldl_le_p(image + startup + STARTUP_STARTUP_SIZE);
    if (ifs < startup || ifs > *size || *size - ifs < IMAGE_HEADER_SIZE ||
        memcmp(image + ifs, IMAGE_SIGNATURE, strlen(IMAGE_SIGNATURE))) {
        error_setg(errp, "boot image has no uncompressed imagefs");
        return NULL;
    }
    ifs_size = ldl_le_p(image + ifs + IMAGE_SIZE);
    dir_end = ldl_le_p(image + ifs + IMAGE_HDR_DIR_SIZE);
    pos = ldl_le_p(image + ifs + IMAGE_DIR_OFFSET);
    script_ino = ldl_le_p(image + ifs + IMAGE_SCRIPT_INO) & DIRENT_INO_MASK;
    if (ifs_size != *size - ifs || ifs_size % 4 || dir_end > ifs_size ||
        pos > dir_end) {
        error_setg(errp, "boot image has an inconsistent imagefs header");
        return NULL;
    }

    /* Walk the directory: its end, the first file data and the script. */
    first_data = ifs_size - IMAGE_TRAILER_SIZE;
    while (pos + 2 <= dir_end) {
        const uint8_t *ent = image + ifs + pos;
        uint32_t len = lduw_le_p(ent + DIRENT_SIZE);

        if (!len) {
            break;
        }
        if (len < DIRENT_FILE_OFFSET || len > dir_end - pos) {
            error_setg(errp, "boot image has a bad imagefs directory entry");
            return NULL;
        }
        ino = MAX(ino, ldl_le_p(ent + DIRENT_INO) & DIRENT_INO_MASK);
        if ((ldl_le_p(ent + DIRENT_MODE) & QNX_S_IFMT) == QNX_S_IFREG &&
            len >= DIRENT_FILE_PATH) {
            first_data = MIN(first_data, ldl_le_p(ent + DIRENT_FILE_OFFSET));
            if ((ldl_le_p(ent + DIRENT_INO) & DIRENT_INO_MASK) == script_ino) {
                script_ent = pos;
            }
        }
        pos += len;
    }
    if (!script_ent) {
        error_setg(errp, "boot image has no boot script");
        return NULL;
    }
    script_off = ldl_le_p(image + ifs + script_ent + DIRENT_FILE_OFFSET);
    script_size = ldl_le_p(image + ifs + script_ent + DIRENT_FILE_SIZE);
    if (script_off > ifs_size || script_size > ifs_size - script_off) {
        error_setg(errp, "boot script lies outside the imagefs");
        return NULL;
    }

    if (!collect_files(dir, "", files, errp)) {
        return NULL;
    }
    if (!files->len) {
        error_setg(errp, "%s contains no files", dir);
        return NULL;
    }

    out = g_byte_array_new();
    g_byte_array_append(out, image, *size - IMAGE_TRAILER_SIZE);
    for (guint i = 0; i < files->len; i++) {
        const char *rel = g_ptr_array_index(files, i);
        g_autofree char *host = g_build_filename(dir, rel, NULL);
        g_autofree char *guest = g_strdup_printf(GUEST_DIR "/%s", rel);
        g_autofree char *data = NULL;
        g_autoptr(GError) err = NULL;
        uint32_t len = ROUND_UP(DIRENT_FILE_PATH + strlen(guest) + 1, 4);
        uint8_t *ent;
        gsize data_size;

        if (!g_file_get_contents(host, &data, &data_size, &err)) {
            error_setg(errp, "cannot read %s: %s", host, err->message);
            return NULL;
        }
        /* New entries use the padding before the first file's data. */
        if (pos + len + 4 > first_data) {
            error_setg(errp, "no room for %s in the imagefs directory", guest);
            return NULL;
        }
        align_to_page(out, base);
        ent = out->data + ifs + pos;
        memset(ent, 0, len + 4);
        stw_le_p(ent + DIRENT_SIZE, len);
        stl_le_p(ent + DIRENT_INO, ++ino);
        stl_le_p(ent + DIRENT_MODE, QNX_S_IFREG | 0755);
        stl_le_p(ent + DIRENT_FILE_OFFSET, out->len - ifs);
        stl_le_p(ent + DIRENT_FILE_SIZE, data_size);
        memcpy(ent + DIRENT_FILE_PATH, guest, strlen(guest));
        pos += len;
        g_byte_array_append(out, (uint8_t *)data, data_size);
        append_symlink(script, rel);
    }

    /* The links run first, then the image's own boot script. */
    g_byte_array_append(script, image + ifs + script_off, script_size);
    align_to_page(out, base);
    stl_le_p(out->data + ifs + script_ent + DIRENT_FILE_OFFSET,
             out->len - ifs);
    stl_le_p(out->data + ifs + script_ent + DIRENT_FILE_SIZE, script->len);
    g_byte_array_append(out, script->data, script->len);
    append_zero(out, (-(out->len - ifs) & 3) + IMAGE_TRAILER_SIZE);

    ifs_size = out->len - ifs;
    stl_le_p(out->data + ifs + IMAGE_SIZE, ifs_size);
    stl_le_p(out->data + ifs + IMAGE_HDR_DIR_SIZE, MAX(dir_end, pos + 4));
    stl_le_p(out->data + startup + STARTUP_RAM_SIZE, out->len - startup);
    stl_le_p(out->data + startup + STARTUP_STORED_SIZE, out->len - startup);
    stl_le_p(out->data + startup + STARTUP_IMAGEFS_SIZE, ifs_size);
    for (uint32_t i = 0; i < ifs_size; i += 4) {
        sum += ldl_le_p(out->data + ifs + i);
    }
    stl_le_p(out->data + out->len - IMAGE_TRAILER_SIZE, -sum);

    *size = out->len;
    return g_byte_array_free(g_steal_pointer(&out), FALSE);
}
