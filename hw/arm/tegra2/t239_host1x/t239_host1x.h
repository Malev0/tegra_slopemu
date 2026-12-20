/*
 * T239 host1x syncpoints, as seen through the per-VM apertures
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#ifndef HW_ARM_TEGRA2_T239_HOST1X_H
#define HW_ARM_TEGRA2_T239_HOST1X_H

#define TYPE_T239_HOST1X_SYNC "t239-host1x-sync"

/* VM apertures at 0x13e40000 + n * 0x10000, one interrupt line each. */
#define T239_HOST1X_SYNC_BASE      0x13e40000
#define T239_HOST1X_SYNC_STRIDE    0x10000
#define T239_HOST1X_NUM_VMS        6
/* VM n interrupts on SPI 320 + 8 * n. */
#define T239_HOST1X_SYNC_SPI(n)    (320 + 8 * (n))

/* Syncpoint shim (MMIO index T239_HOST1X_NUM_VMS): 64 KiB per syncpoint. */
#define T239_HOST1X_NUM_SYNCPTS    512
#define T239_HOST1X_SHIM_BASE      0x60000000
#define T239_HOST1X_SHIM_STRIDE    0x10000
#define T239_HOST1X_SHIM_SIZE      0x4000000

#endif
