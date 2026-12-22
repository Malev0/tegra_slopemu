/*
 * DRAM choices for the Switch 2 (T239) machine, shared with the display's menu.
 * The emulator stores the choice for the next cold boot in
 * <user config dir>/slopemu/memory.ini, which ounce/run-mesosphere-virt.ps1 reads.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#ifndef HW_ARM_T239_DRAM_H
#define HW_ARM_T239_DRAM_H

#include <stdbool.h>

/* Clocks are in MHz as for Switch 1 memory: half the data rate per pin. */
typedef struct T239DramModule {
    const char *part;
    const char *vendor;
    unsigned size_gib;      /* both packages */
    unsigned max_mhz;       /* rated, not an overclocking limit */
    bool confirmed;         /* max_mhz comes from the vendor */
} T239DramModule;

/* The retail parts, from https://switchbrew.org/wiki/Switch_2:_Hardware */
static const T239DramModule t239_dram_modules[] = {
    /* Samsung's product page: 7500 Mbps. */
    { "K3KL2L20DM-JGCT", "Samsung", 12, 3750, true },
    /* Micron speed grade -026: 7500 Mbps. A distributor lists rev. B at 3200 MHz. */
    { "MT62F768M64D4EK-026", "Micron", 12, 3750, true },
    /* Inferred: 8533 Mbps as for other SK hynix LPDDR5X parts, no source for this one. */
    { "H58GE6AK8BX107", "SK hynix", 12, 4266, false },
};

#define T239_DRAM_CUSTOM            "custom"
#define T239_DRAM_MIN_GIB           4
#define T239_DRAM_MAX_GIB           24
/* A custom cap stays above the console's docked clock, and fits a u32 in Hz. */
#define T239_DRAM_MIN_MHZ           3200
#define T239_DRAM_DEFAULT_MHZ       3750
#define T239_DRAM_MAX_MHZ           4294

#endif
