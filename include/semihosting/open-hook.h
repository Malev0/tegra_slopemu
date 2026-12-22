/*
 * Which host files the guest writes to through semihosting, and a hook that
 * runs before it opens one.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#ifndef SEMIHOSTING_OPEN_HOOK_H
#define SEMIHOSTING_OPEN_HOOK_H

#ifdef __cplusplus
extern "C" {
#endif

typedef void (*SemihostOpenHook)(const char *path);

/* @hook runs before the guest opens a file for writing, except after restore. */
void semihost_set_open_hook(SemihostOpenHook hook);

/* The first file the guest opened for writing that @match takes; g_free() it. */
char *semihost_find_path(bool (*match)(const char *path));

/* For semihosting itself. */
void semihost_before_open(const char *path);
void semihost_note_open(const char *path);
void semihost_note_restore(void);

#ifdef __cplusplus
}
#endif

#endif
