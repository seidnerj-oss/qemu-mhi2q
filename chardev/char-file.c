/*
 * QEMU System Emulator
 *
 * Copyright (c) 2003-2008 Fabrice Bellard
 *
 * Permission is hereby granted, free of charge, to any person obtaining a copy
 * of this software and associated documentation files (the "Software"), to deal
 * in the Software without restriction, including without limitation the rights
 * to use, copy, modify, merge, publish, distribute, sublicense, and/or sell
 * copies of the Software, and to permit persons to whom the Software is
 * furnished to do so, subject to the following conditions:
 *
 * The above copyright notice and this permission notice shall be included in
 * all copies or substantial portions of the Software.
 *
 * THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
 * IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
 * FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL
 * THE AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
 * LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM,
 * OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN
 * THE SOFTWARE.
 */

#include "qemu/osdep.h"
#include "qapi/error.h"
#include "qemu/module.h"
#include "qemu/option.h"
#include "chardev/char.h"

#ifdef _WIN32
#include "chardev/char-win.h"
#else
#include "chardev/char-fd.h"
#include "chardev/char-io.h"
#include "qemu/timer.h"

/*
 * MHI2_CHR_FILE_LINEBUF=1: buffer file output and write it a line
 * at a time instead of one write() per byte, which a byte-at-a-time UART
 * otherwise costs under the BQL. A partial line is
 * written after FLUSH_MS, and everything left at close.
 */
#define FLUSH_MS 50
#define FLUSH_AT 4096

typedef struct {
    FDChardev parent;
    GByteArray *pend;
    QEMUTimer *flush;
} FileChardev;

DECLARE_INSTANCE_CHECKER(FileChardev, FILE_CHARDEV, TYPE_CHARDEV_FILE)

/* Called with chr_write_lock held. */
static void file_chr_flush_locked(FileChardev *f)
{
    FDChardev *fd = &f->parent;

    if (f->pend->len && fd->ioc_out) {
        io_channel_send(fd->ioc_out, f->pend->data, f->pend->len);
    }
    g_byte_array_set_size(f->pend, 0);
}

static void file_chr_flush_timer(void *opaque)
{
    FileChardev *f = opaque;
    Chardev *chr = CHARDEV(f);

    qemu_mutex_lock(&chr->chr_write_lock);
    file_chr_flush_locked(f);
    qemu_mutex_unlock(&chr->chr_write_lock);
}

static int file_chr_write(Chardev *chr, const uint8_t *buf, int len)
{
    FileChardev *f = FILE_CHARDEV(chr);

    if (!f->pend) {
        FDChardev *fd = &f->parent;

        return fd->ioc_out ? io_channel_send(fd->ioc_out, buf, len) : -1;
    }
    g_byte_array_append(f->pend, buf, len);
    if (memchr(buf, '\n', len) || f->pend->len >= FLUSH_AT) {
        timer_del(f->flush);
        file_chr_flush_locked(f);
    } else if (!timer_pending(f->flush)) {
        timer_mod(f->flush, qemu_clock_get_ms(QEMU_CLOCK_REALTIME) + FLUSH_MS);
    }
    return len;
}

static void file_chr_finalize(Object *obj)
{
    FileChardev *f = FILE_CHARDEV(obj);

    if (f->pend) {
        file_chr_flush_locked(f);
        timer_free(f->flush);
        g_byte_array_free(f->pend, true);
    }
}
#endif

static bool file_chr_open(Chardev *chr, ChardevBackend *backend, Error **errp)
{
    ChardevFile *file = backend->u.file.data;
#ifdef _WIN32
    HANDLE out;
    DWORD accessmode;
    DWORD flags;

    if (file->in) {
        error_setg(errp, "input file not supported");
        return false;
    }

    if (file->has_append && file->append) {
        /* Append to file if it already exists. */
        accessmode = FILE_GENERIC_WRITE & ~FILE_WRITE_DATA;
        flags = OPEN_ALWAYS;
    } else {
        /* Truncate file if it already exists. */
        accessmode = GENERIC_WRITE;
        flags = CREATE_ALWAYS;
    }

    out = CreateFile(file->out, accessmode, FILE_SHARE_READ, NULL, flags,
                     FILE_ATTRIBUTE_NORMAL, NULL);
    if (out == INVALID_HANDLE_VALUE) {
        error_setg(errp, "open %s failed", file->out);
        return false;
    }

    win_chr_set_file(chr, out, false);
#else
    int flags, in = -1, out;

    flags = O_WRONLY | O_CREAT | O_BINARY;
    if (file->has_append && file->append) {
        flags |= O_APPEND;
    } else {
        flags |= O_TRUNC;
    }

    out = qmp_chardev_open_file_source(file->out, flags, errp);
    if (out < 0) {
        return false;
    }

    if (file->in) {
        flags = O_RDONLY;
        in = qmp_chardev_open_file_source(file->in, flags, errp);
        if (in < 0) {
            qemu_close(out);
            return false;
        }
    }

    if (!qemu_chr_open_fd(chr, in, out, errp)) {
        qemu_close(out);
        if (in >= 0) {
            qemu_close(in);
        }
        return false;
    }

    if (g_strcmp0(getenv("MHI2_CHR_FILE_LINEBUF"), "1") == 0) {
        FileChardev *f = FILE_CHARDEV(chr);

        f->pend = g_byte_array_new();
        f->flush = timer_new_ms(QEMU_CLOCK_REALTIME, file_chr_flush_timer, f);
    }
#endif

    qemu_chr_be_event(chr, CHR_EVENT_OPENED);
    return true;
}

static void file_chr_parse(QemuOpts *opts, ChardevBackend *backend,
                           Error **errp)
{
    const char *path = qemu_opt_get(opts, "path");
    const char *inpath = qemu_opt_get(opts, "input-path");
    ChardevFile *file;

    backend->type = CHARDEV_BACKEND_KIND_FILE;
    if (path == NULL) {
        error_setg(errp, "chardev: file: no filename given");
        return;
    }
#ifdef _WIN32
    if (inpath) {
        error_setg(errp, "chardev: file: input-path not supported on Windows");
        return;
    }
#endif
    file = backend->u.file.data = g_new0(ChardevFile, 1);
    qemu_chr_parse_common(opts, qapi_ChardevFile_base(file));
    file->out = g_strdup(path);
    file->in = g_strdup(inpath);

    file->has_append = true;
    file->append = qemu_opt_get_bool(opts, "append", false);
}

static void char_file_class_init(ObjectClass *oc, const void *data)
{
    ChardevClass *cc = CHARDEV_CLASS(oc);

    cc->chr_parse = file_chr_parse;
    cc->chr_open = file_chr_open;
#ifndef _WIN32
    cc->chr_write = file_chr_write;
#endif
}

static const TypeInfo char_file_type_info = {
    .name = TYPE_CHARDEV_FILE,
#ifdef _WIN32
    .parent = TYPE_CHARDEV_WIN,
#else
    .parent = TYPE_CHARDEV_FD,
#endif
    .class_init = char_file_class_init,
#ifndef _WIN32
    .instance_size = sizeof(FileChardev),
    .instance_finalize = file_chr_finalize,
#endif
};

static void register_types(void)
{
    type_register_static(&char_file_type_info);
}

type_init(register_types);
