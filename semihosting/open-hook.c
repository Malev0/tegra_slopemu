/*
 * Which host files the guest writes to through semihosting, and a hook that
 * runs before it opens one. Kept apart from guestfd.c so that code which is
 * not built per target can use it.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include "semihosting/open-hook.h"

static GMutex lock;
static GPtrArray *paths;
static SemihostOpenHook open_hook;
static bool restored;

void semihost_set_open_hook(SemihostOpenHook hook)
{
    open_hook = hook;
}

void semihost_before_open(const char *path)
{
    /* A restored guest has its files cached: they must not change under it. */
    if (open_hook && !restored) {
        open_hook(path);
    }
}

void semihost_note_open(const char *path)
{
    g_mutex_lock(&lock);
    if (!paths) {
        paths = g_ptr_array_new();
    }
    if (!g_ptr_array_find_with_equal_func(paths, path, g_str_equal, NULL)) {
        g_ptr_array_add(paths, g_strdup(path));
    }
    g_mutex_unlock(&lock);
}

void semihost_note_restore(void)
{
    restored = true;
}

char *semihost_find_path(bool (*match)(const char *path))
{
    char *found = NULL;
    guint i;

    g_mutex_lock(&lock);
    for (i = 0; paths && i < paths->len && !found; i++) {
        const char *path = g_ptr_array_index(paths, i);

        if (match(path)) {
            found = g_strdup(path);
        }
    }
    g_mutex_unlock(&lock);
    return found;
}
