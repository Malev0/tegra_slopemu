/*
 * Host folders of the Switch 2 machine: the SD card and the firmware's files.
 *
 * Semihosting has no call that lists a directory. The guest opens "<dir>/.dirlist"
 * instead, and gets the directory as it is at that moment, one entry per line:
 * "D <name>" for a directory, "F <size> <name>" for a file. Names are UTF-8.
 *
 * [NOT STOCK] A console has a FAT32 or exFAT card in a slot.
 *
 * This work is licensed under the terms of the GNU GPL, version 2 or later.
 * See the COPYING file in the top-level directory.
 */

#ifndef SEMIHOSTING_HOST_DIR_H
#define SEMIHOSTING_HOST_DIR_H

#include <sys/types.h>

/* open() of a UTF-8 path, or of a directory's list as above. */
int host_dir_open(const char *path, int flags, mode_t mode);
/* The rest return 0, or -1 and errno. */
int host_dir_mkdir(const char *path);
int host_dir_remove(const char *path);  /* a file or an empty directory */
int host_dir_rename(const char *from, const char *to);

#endif
