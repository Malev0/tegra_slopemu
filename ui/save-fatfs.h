/*
 * The FatFs of ounce/tools/mknand, built a second time under its own symbol
 * names for the save manager. Include this instead of ff.h and diskio.h.
 *
 * This work is licensed under the terms of the GNU GPL, version 2 or later.
 * See the COPYING file in the top-level directory.
 */

#ifndef UI_SAVE_FATFS_H
#define UI_SAVE_FATFS_H

#define f_open sm_f_open
#define f_close sm_f_close
#define f_read sm_f_read
#define f_write sm_f_write
#define f_lseek sm_f_lseek
#define f_truncate sm_f_truncate
#define f_sync sm_f_sync
#define f_opendir sm_f_opendir
#define f_closedir sm_f_closedir
#define f_readdir sm_f_readdir
#define f_mkdir sm_f_mkdir
#define f_unlink sm_f_unlink
#define f_rename sm_f_rename
#define f_stat sm_f_stat
#define f_chmod sm_f_chmod
#define f_utime sm_f_utime
#define f_getfree sm_f_getfree
#define f_mount sm_f_mount
#define f_mkfs sm_f_mkfs
#define ff_oem2uni sm_ff_oem2uni
#define ff_uni2oem sm_ff_uni2oem
#define ff_wtoupper sm_ff_wtoupper
#define disk_initialize sm_disk_initialize
#define disk_status sm_disk_status
#define disk_read sm_disk_read
#define disk_write sm_disk_write
#define disk_ioctl sm_disk_ioctl
#define get_fattime sm_get_fattime

#include "../ounce/tools/mknand/fatfs/ff.h"
#include "../ounce/tools/mknand/fatfs/diskio.h"

#endif
