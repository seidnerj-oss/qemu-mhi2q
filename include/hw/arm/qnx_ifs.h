/*
 * QNX boot image (startup header + imagefs) helpers
 *
 * Copyright (c) 2026 seidnerj
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#ifndef HW_ARM_QNX_IFS_H
#define HW_ARM_QNX_IFS_H

/*
 * Add every regular file below the host directory @dir to the boot file
 * system of a decompressed QNX boot image held in memory.
 *
 * A host file DIR/lib/foo.so becomes /emu/lib/foo.so in the guest, and the
 * boot script gets a first command that links /lib/foo.so to it.  The link
 * names the whole path, so it is found before a file of the same name in any
 * file system mounted higher up, whatever the mount order.
 *
 * @image: image whose startup header is at @startup
 * @size: size of @image; updated to the size of the result
 *
 * Returns a new buffer (free with g_free()), or NULL with @errp set.
 */
uint8_t *qnx_ifs_add_files(const uint8_t *image, size_t *size, size_t startup,
                           const char *dir, Error **errp);

#endif
