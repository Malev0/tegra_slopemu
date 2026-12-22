/*
 * Host folders of the Switch 2 machine. See host-dir.h.
 *
 * This work is licensed under the terms of the GNU GPL, version 2 or later.
 * See the COPYING file in the top-level directory.
 */

#include "qemu/osdep.h"
#include <glib/gstdio.h>
#include "semihosting/host-dir.h"

#define LIST_NAME "/.dirlist"

static char *list_directory(const char *path)
{
    g_autoptr(GDir) dir = g_dir_open(path, 0, NULL);
    GString *text;
    const char *name;

    if (!dir) {
        return NULL;
    }
    text = g_string_new(NULL);
    while ((name = g_dir_read_name(dir))) {
        g_autofree char *full = g_strdup_printf("%s/%s", path, name);
        GStatBuf st;

        /* Lists that tools/mkdirlist.py left are not part of the folder. */
        if (strchr(name, '\n') || !strcmp(name, LIST_NAME + 1) || g_stat(full, &st)) {
            continue;
        }
        if (S_ISDIR(st.st_mode)) {
            g_string_append_printf(text, "D %s\n", name);
        } else {
            g_string_append_printf(text, "F %" PRId64 " %s\n", (int64_t)st.st_size, name);
        }
    }
    return g_string_free(text, FALSE);
}

/* A file that goes away when it is closed. */
static int open_temporary(const char *text)
{
    static gint serial;
    g_autofree char *path = g_strdup_printf("%s/slopemu-%d-%d", g_get_tmp_dir(), (int)getpid(),
                                            g_atomic_int_add(&serial, 1));
    size_t len = strlen(text);
    int fd;

#ifdef _WIN32
    fd = g_open(path, O_RDWR | O_CREAT | O_EXCL | O_BINARY | _O_TEMPORARY, 0600);
#else
    fd = g_open(path, O_RDWR | O_CREAT | O_EXCL, 0600);
    if (fd >= 0) {
        g_unlink(path);
    }
#endif
    if (fd >= 0 && (qemu_write_full(fd, text, len) != len || lseek(fd, 0, SEEK_SET))) {
        close(fd);
        errno = EIO;
        return -1;
    }
    return fd;
}

int host_dir_open(const char *path, int flags, mode_t mode)
{
    if (g_str_has_suffix(path, LIST_NAME)) {
        g_autofree char *dir = g_strndup(path, strlen(path) - strlen(LIST_NAME));
        g_autofree char *text = list_directory(dir);

        if (!text) {
            errno = ENOENT;
            return -1;
        }
        return open_temporary(text);
    }
    return g_open(path, flags, mode);
}

int host_dir_mkdir(const char *path)
{
    return g_mkdir(path, 0777);
}

int host_dir_remove(const char *path)
{
    if (g_file_test(path, G_FILE_TEST_IS_DIR)) {
        g_autofree char *list = g_strconcat(path, LIST_NAME, NULL);

        /* Not shown to the guest, so it must not keep the directory from going. */
        g_unlink(list);
        return g_rmdir(path);
    }
    return g_unlink(path);
}

int host_dir_rename(const char *from, const char *to)
{
    return g_rename(from, to);
}
