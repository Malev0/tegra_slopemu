/*
 * Hosted file support for semihosting syscalls.
 *
 * Copyright (c) 2005, 2007 CodeSourcery.
 * Copyright (c) 2019 Linaro
 * Copyright © 2020 by Keith Packard <keithp@keithp.com>
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include "gdbstub/syscalls.h"
#include "semihosting/semihost.h"
#include "semihosting/guestfd.h"
#ifndef CONFIG_USER_ONLY
#include CONFIG_DEVICES
#include "migration/vmstate.h"
#include "semihosting/open-hook.h"
#include "semihosting/game-card.h"
#include "semihosting/host-dir.h"
#include "qemu/error-report.h"
#endif

static GArray *guestfd_array;
#ifndef CONFIG_USER_ONLY
static void guestfd_register_vmstate(void);
#endif

#ifdef CONFIG_ARM_COMPATIBLE_SEMIHOSTING
GuestFD console_in_gf;
GuestFD console_out_gf;
#endif

void qemu_semihosting_guestfd_init(void)
{
    /* New entries zero-initialized, i.e. type GuestFDUnused */
    guestfd_array = g_array_new(FALSE, TRUE, sizeof(GuestFD));
#ifndef CONFIG_USER_ONLY
    guestfd_register_vmstate();
#endif

#ifdef CONFIG_ARM_COMPATIBLE_SEMIHOSTING
    /* For ARM-compat, the console is in a separate namespace. */
    if (use_gdb_syscalls()) {
        console_in_gf.type = GuestFDGDB;
        console_in_gf.hostfd = 0;
        console_out_gf.type = GuestFDGDB;
        console_out_gf.hostfd = 2;
    } else {
        console_in_gf.type = GuestFDConsole;
        console_out_gf.type = GuestFDConsole;
    }
#else
    /* Otherwise, the stdio file descriptors apply. */
    guestfd_array = g_array_set_size(guestfd_array, 3);
#ifndef CONFIG_USER_ONLY
    if (!use_gdb_syscalls()) {
        GuestFD *gf = &g_array_index(guestfd_array, GuestFD, 0);
        gf[0].type = GuestFDConsole;
        gf[1].type = GuestFDConsole;
        gf[2].type = GuestFDConsole;
        return;
    }
#endif
    associate_guestfd(0, 0);
    associate_guestfd(1, 1);
    associate_guestfd(2, 2);
#endif
}

/*
 * Allocate a new guest file descriptor and return it; if we
 * couldn't allocate a new fd then return -1.
 * This is a fairly simplistic implementation because we don't
 * expect that most semihosting guest programs will make very
 * heavy use of opening and closing fds.
 */
int alloc_guestfd(void)
{
    guint i;

    /* SYS_OPEN should return nonzero handle on success. Start guestfd from 1 */
    for (i = 1; i < guestfd_array->len; i++) {
        GuestFD *gf = &g_array_index(guestfd_array, GuestFD, i);

        if (gf->type == GuestFDUnused) {
            return i;
        }
    }

    /* All elements already in use: expand the array */
    g_array_set_size(guestfd_array, i + 1);
    return i;
}

static void do_dealloc_guestfd(GuestFD *gf)
{
    gf->type = GuestFDUnused;
    g_free(gf->path);
    gf->path = NULL;
    gf->open_flags = 0;
}

/*
 * Look up the guestfd in the data structure; return NULL
 * for out of bounds, but don't check whether the slot is unused.
 * This is used internally by the other guestfd functions.
 */
static GuestFD *do_get_guestfd(int guestfd)
{
    if (guestfd < 0 || guestfd >= guestfd_array->len) {
        return NULL;
    }

    return &g_array_index(guestfd_array, GuestFD, guestfd);
}

/*
 * Given a guest file descriptor, get the associated struct.
 * If the fd is not valid, return NULL. This is the function
 * used by the various semihosting calls to validate a handle
 * from the guest.
 * Note: calling alloc_guestfd() or dealloc_guestfd() will
 * invalidate any GuestFD* obtained by calling this function.
 */
GuestFD *get_guestfd(int guestfd)
{
    GuestFD *gf = do_get_guestfd(guestfd);

    if (!gf || gf->type == GuestFDUnused) {
        return NULL;
    }
    return gf;
}

/*
 * Associate the specified guest fd (which must have been
 * allocated via alloc_fd() and not previously used) with
 * the specified host/gdb fd.
 */
void associate_guestfd(int guestfd, int hostfd)
{
    GuestFD *gf = do_get_guestfd(guestfd);

    assert(gf);
    g_free(gf->path);
    gf->path = NULL;
    gf->open_flags = 0;
    gf->type = use_gdb_syscalls() ? GuestFDGDB : GuestFDHost;
    gf->hostfd = hostfd;
}

void guestfd_set_host_path(int guestfd, const char *path, int flags)
{
    GuestFD *gf = do_get_guestfd(guestfd);

    assert(gf);
    g_free(gf->path);
    gf->path = g_strdup(path);
    gf->open_flags = flags;
#ifndef CONFIG_USER_ONLY
    if (flags & (O_WRONLY | O_RDWR)) {
        semihost_note_open(path);
    }
#endif
}

static const uint8_t *static_source_data;
static size_t static_source_len;

void guestfd_set_static_source(const uint8_t *data, size_t len)
{
    static_source_data = data;
    static_source_len = len;
}

void staticfile_guestfd(int guestfd, const uint8_t *data, size_t len)
{
    GuestFD *gf = do_get_guestfd(guestfd);

    assert(gf);
    g_free(gf->path);
    gf->path = NULL;
    gf->type = GuestFDStatic;
    gf->staticfile.data = data;
    gf->staticfile.len = len;
    gf->staticfile.off = 0;
}

/*
 * Deallocate the specified guest file descriptor. This doesn't
 * close the host fd, it merely undoes the work of alloc_fd().
 */
void dealloc_guestfd(int guestfd)
{
    GuestFD *gf = do_get_guestfd(guestfd);

    assert(gf);
    do_dealloc_guestfd(gf);
}

#ifndef CONFIG_USER_ONLY
/*
 * Snapshot support: the table lives in the host process, so a restored
 * process rebuilds it by reopening each file by path at its saved offset.
 * GDB-backed entries cannot be restored and are not saved.
 */
typedef struct GuestFDSnapEntry {
    uint32_t index;
    uint32_t type;
    int32_t hostfd;     /* only meaningful when path_len == 0 (stdio) */
    int32_t flags;
    uint64_t offset;    /* host file offset, or static file offset */
    uint32_t path_len;
    uint8_t *path;
} GuestFDSnapEntry;

typedef struct GuestFDSnap {
    int32_t count;
    GuestFDSnapEntry *entries;
} GuestFDSnap;

static GuestFDSnap guestfd_snap;

static void guestfd_snap_free(void)
{
    for (int i = 0; i < guestfd_snap.count; i++) {
        g_free(guestfd_snap.entries[i].path);
    }
    g_free(guestfd_snap.entries);
    guestfd_snap.entries = NULL;
    guestfd_snap.count = 0;
}

static int guestfd_pre_save(void *opaque)
{
    guint i;
    int n = 0;

    guestfd_snap_free();
    guestfd_snap.entries = g_new0(GuestFDSnapEntry, guestfd_array->len);

    for (i = 0; i < guestfd_array->len; i++) {
        GuestFD *gf = &g_array_index(guestfd_array, GuestFD, i);
        GuestFDSnapEntry *e = &guestfd_snap.entries[n];

        switch (gf->type) {
        case GuestFDHost:
            e->hostfd = gf->hostfd;
            e->flags = gf->open_flags;
            if (gf->path) {
                off_t pos = lseek(gf->hostfd, 0, SEEK_CUR);
                e->offset = pos < 0 ? 0 : pos;
                e->path_len = strlen(gf->path);
                e->path = (uint8_t *)g_strdup(gf->path);
            } else if (gf->hostfd > STDERR_FILENO) {
                error_report("semihosting: guestfd %u has no recorded path, "
                             "it will not survive restore", (unsigned)i);
                continue;
            }
            break;
        case GuestFDStatic:
            e->offset = gf->staticfile.off;
            break;
        case GuestFDConsole:
            break;
        default:
            continue;
        }
        e->index = i;
        e->type = gf->type;
        n++;
    }
    guestfd_snap.count = n;
    return 0;
}

static int guestfd_post_load(void *opaque, int version_id)
{
    guint i;
    int ret = 0;

    semihost_note_restore();
    game_card_restore_begin();

    /* Drop whatever the fresh process had open. */
    for (i = 0; i < guestfd_array->len; i++) {
        GuestFD *gf = &g_array_index(guestfd_array, GuestFD, i);

        if (gf->type == GuestFDHost && gf->path && gf->hostfd > STDERR_FILENO) {
            close(gf->hostfd);
        }
        do_dealloc_guestfd(gf);
    }

    for (int k = 0; k < guestfd_snap.count; k++) {
        GuestFDSnapEntry *e = &guestfd_snap.entries[k];
        GuestFD *gf;

        if (e->index >= guestfd_array->len) {
            g_array_set_size(guestfd_array, e->index + 1);
        }
        gf = &g_array_index(guestfd_array, GuestFD, e->index);

        switch (e->type) {
        case GuestFDHost:
            if (e->path_len) {
                char *path = g_strndup((char *)e->path, e->path_len);
                const char *image = getenv("OUNCE_RESTORE_NAND");
                int fd;

                /* Tests of a snapshot use a copy of the storage it was saved with. */
                if (image && g_str_has_suffix(path, ".img")) {
                    g_free(path);
                    path = g_strdup(image);
                }
                fd = host_dir_open(path, e->flags & ~(O_CREAT | O_TRUNC | O_EXCL), 0);
                if (fd < 0 && !g_str_has_suffix(path, ".img") &&
                    !g_str_has_suffix(path, ".xci")) {
                    /* A file of the SD card may be gone by now: the guest reads nothing. */
                    warn_report("semihosting: '%s' is gone", path);
                    fd = host_dir_open(
#ifdef _WIN32
                                       "NUL",
#else
                                       "/dev/null",
#endif
                                       e->flags & ~(O_CREAT | O_TRUNC | O_EXCL), 0);
                }
                if (fd < 0) {
                    error_report("semihosting: cannot reopen '%s' for "
                                 "guestfd %u: %s", path,
                                 (unsigned)e->index, strerror(errno));
                    g_free(path);
                    ret = -EINVAL;
                    break;
                }
                if (lseek(fd, e->offset, SEEK_SET) < 0) {
                    error_report("semihosting: cannot seek '%s' to %" PRIu64,
                                 path, e->offset);
                }
                gf->type = GuestFDHost;
                gf->hostfd = fd;
                gf->path = path;
                gf->open_flags = e->flags;
                game_card_restore_file(path);
                if (e->flags & (O_WRONLY | O_RDWR)) {
                    semihost_note_open(path);
                }
            } else {
                gf->type = GuestFDHost;
                gf->hostfd = e->hostfd;
            }
            break;
        case GuestFDStatic:
            if (!static_source_data) {
                error_report("semihosting: no static file source for "
                             "guestfd %u", (unsigned)e->index);
                ret = -EINVAL;
                break;
            }
            gf->type = GuestFDStatic;
            gf->staticfile.data = static_source_data;
            gf->staticfile.len = static_source_len;
            gf->staticfile.off = e->offset;
            break;
        case GuestFDConsole:
            gf->type = GuestFDConsole;
            break;
        default:
            ret = -EINVAL;
            break;
        }
    }

    guestfd_snap_free();
    return ret;
}

static const VMStateDescription vmstate_guestfd_entry = {
    .name = "t239-semihost-guestfd-entry",
    .version_id = 1,
    .minimum_version_id = 1,
    .fields = (const VMStateField[]) {
        VMSTATE_UINT32(index, GuestFDSnapEntry),
        VMSTATE_UINT32(type, GuestFDSnapEntry),
        VMSTATE_INT32(hostfd, GuestFDSnapEntry),
        VMSTATE_INT32(flags, GuestFDSnapEntry),
        VMSTATE_UINT64(offset, GuestFDSnapEntry),
        VMSTATE_UINT32(path_len, GuestFDSnapEntry),
        VMSTATE_VBUFFER_ALLOC_UINT32(path, GuestFDSnapEntry, 0, NULL,
                                     path_len),
        VMSTATE_END_OF_LIST()
    }
};

static const VMStateDescription vmstate_guestfd = {
    .name = "t239-semihost-guestfd",
    .version_id = 2,
    .minimum_version_id = 2,
    .pre_save = guestfd_pre_save,
    .post_load = guestfd_post_load,
    .fields = (const VMStateField[]) {
        VMSTATE_INT32(count, GuestFDSnap),
        VMSTATE_STRUCT_VARRAY_ALLOC(entries, GuestFDSnap, count, 2,
                                    vmstate_guestfd_entry, GuestFDSnapEntry),
        VMSTATE_END_OF_LIST()
    }
};

static void guestfd_register_vmstate(void)
{
    vmstate_register(NULL, 0, &vmstate_guestfd, &guestfd_snap);
}
#endif
