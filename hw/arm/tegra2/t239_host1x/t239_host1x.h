/*
 * T239 host1x syncpoints, as seen through the per-VM apertures
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#ifndef HW_ARM_TEGRA2_T239_HOST1X_H
#define HW_ARM_TEGRA2_T239_HOST1X_H

#include "qemu/notify.h"

#define TYPE_T239_HOST1X_SYNC "t239-host1x-sync"

/* VM apertures at 0x13e40000 + n * 0x10000. */
#define T239_HOST1X_SYNC_BASE      0x13e40000
#define T239_HOST1X_SYNC_STRIDE    0x10000
#define T239_HOST1X_NUM_VMS        6
#define T239_HOST1X_IRQS_PER_VM   8
#define T239_HOST1X_SYNC_SPI(vm, line) \
    (320 + T239_HOST1X_IRQS_PER_VM * (vm) + (line))

/* Syncpoint shim (MMIO index T239_HOST1X_NUM_VMS): 64 KiB per syncpoint. */
#define T239_HOST1X_NUM_SYNCPTS    512
#define T239_HOST1X_SHIM_BASE      0x60000000
#define T239_HOST1X_SHIM_STRIDE    0x10000
#define T239_HOST1X_SHIM_SIZE      0x4000000

/* Called with a pointer to the number of a syncpoint that a CPU has set. */
void t239_host1x_add_syncpt_notifier(Notifier *notifier);

#endif
