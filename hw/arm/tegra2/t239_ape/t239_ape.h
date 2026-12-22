/*
 * T239 research emulator: audio processing engine (APE) with its ADSP
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#ifndef HW_ARM_TEGRA2_T239_APE_H
#define HW_ARM_TEGRA2_T239_APE_H

#include "hw/sysbus.h"
#include "hw/cpu/cluster.h"
#include "hw/intc/arm_gic.h"
#include "hw/misc/a9scu.h"
#include "hw/timer/a9gtimer.h"
#include "hw/timer/arm_mptimer.h"
#include "target/arm/cpu.h"
#include "t239_ape_audio.h"

#define TYPE_T239_APE "t239-ape"
OBJECT_DECLARE_SIMPLE_TYPE(T239ApeState, T239_APE)

#define T239_APE_MAX_CORES 4

/* Host-side addresses (the audio sysmodule maps 0x0a000000-0x0ad40000). */
#define T239_APE_EVP_BASE      0x0a740000   /* ADSP exception vectors at +0x700 */
#define T239_APE_AGIC_BASE     0x0abb0000   /* GIC-400: distributor +0x1000, CPU interface +0x2000 */
#define T239_APE_AMISC_BASE    0x0a700000   /* APE miscellaneous registers */
/* Paravirtual reset and clock port, written by bpmpmr's clkrst (as the BPMP drives CAR). */
#define T239_APE_RESET_PORT    0x12010000
#define T239_APE_ARAM_BASE     0x70000000   /* ADSP-local RAM */
/*
 * APE HSP (hardware synchronization primitives): common registers at the
 * base, shared mailbox n at +0x10000 + n * 0x8000. Mailbox n's full and
 * empty interrupts are AGIC interrupts 64 + n and 72 + n (audio's named
 * interrupt table "MailboxN-Full" / "MailboxN-Empty").
 */
#define T239_APE_HSP_BASE      0x0a7b0000
#define T239_APE_HSP_SIZE      0x00050000
#define T239_APE_HSP_NUM_SM    8
#define T239_APE_ARAM_SIZE     0x18000

struct T239ApeState {
    SysBusDevice parent_obj;

    /* properties */
    DeviceState *smmu;          /* t239-smmu */
    uint32_t device_name;       /* the ADSP's SMMU stream */
    MemoryRegion *sysmem;       /* system memory, for the audio block's registers */
    uint32_t num_cores;
    uint64_t cbar;              /* A9 private peripheral base, as the ADSP sees it */

    CPUClusterState cluster;
    ARMCPU cpu[T239_APE_MAX_CORES];
    GICState agic;              /* APE GIC-400: interface 0 host, 1-4 ADSP cores */
    GICState lgic;              /* the Cortex-A9 MPCore's own GIC, at cbar */
    A9SCUState scu;
    A9GTimerState gtimer;
    ARMMPTimerState mptimer;
    ARMMPTimerState wdt;
    DeviceState *l2c;

    MemoryRegion bus;           /* the ADSP's view of the system */
    MemoryRegion dram;          /* RAM aliases of the stream's mappings */
    MemoryRegion unmapped;      /* everything else: reads zero, logged */
    GPtrArray *mappings;
    IOMMUNotifier smmu_notifier;
    unsigned rebuilds;
    unsigned unmapped_logs;
    MemoryRegion ape_alias;
    MemoryRegion aram;
    MemoryRegion lgic_dist;
    MemoryRegion hda_alias;     /* the A9 GIC's distributor (traced) */
    MemoryRegion private;       /* A9 private peripherals at cbar */
    MemoryRegion evp;           /* ADSP exception vector page (RAM) */
    MemoryRegion evp_alias;     /* ...seen by the ADSP at address 0 */
    MemoryRegion agic_dist_host;
    MemoryRegion agic_cpu_host;
    MemoryRegion reset_port;
    uint32_t dram_max_mhz;      /* "dram-max-mhz", reported through the reset port */
    MemoryRegion hsp;
    MemoryRegion amisc;

    T239ApeAudioState audio;    /* AHUB, ADMAIF and ADMA */

    /* HSP shared mailboxes */
    uint32_t hsp_sm[T239_APE_HSP_NUM_SM];
    uint32_t hsp_full_ie[T239_APE_HSP_NUM_SM];
    uint32_t hsp_empty_ie[T239_APE_HSP_NUM_SM];
    uint32_t hsp_common[0x400 / 4];
    unsigned hsp_logs;

    qemu_irq host_irq;          /* AGIC CPU interface 0 -> host GIC */
    int agic_host_out;          /* the GIC model's own interface 0 output */
    int host_level;             /* what host_irq is driven to */
    uint32_t reset_device;
    bool running;
};

#endif
