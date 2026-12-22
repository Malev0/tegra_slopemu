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

/*
 * The retail parts, from https://switchbrew.org/wiki/Switch_2:_Hardware
 *
 * The consoles report one of three top clocks, 3200, 3750 or 4266 MHz, depending
 * on their DRAM (https://github.com/Horizon-OC/Sky-OC, board_freq_table.cpp). Which
 * part has which is only certain for Samsung.
 */
static const T239DramModule t239_dram_modules[] = {
    /* Samsung's product page: 7500 Mbps. */
    { "K3KL2L20DM-JGCT", "Samsung", 12, 3750, true },
    /* Distributors list rev. B at 3200 MHz, though the -026 grade reads as 7500 Mbps. */
    { "MT62F768M64D4EK-026", "Micron", 12, 3200, false },
    /* The remaining step; other SK hynix LPDDR5X parts are 8533 Mbps. */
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
