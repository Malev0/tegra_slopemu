/*
 * Block-linear addressing shared by the Tegra display engines.
 * Extracted from ahb/host1x/modules/dc/window.c.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#ifndef HW_ARM_TEGRA_BLOCK_LINEAR_H
#define HW_ARM_TEGRA_BLOCK_LINEAR_H

/* A GOB is 64 bytes by 8 rows; see the Tegra X1 TRM, block linear surfaces. */
#define TEGRA_GOB_WIDTH_SHIFT  6
#define TEGRA_GOB_HEIGHT_SHIFT 3
#define TEGRA_GOB_SHIFT        (TEGRA_GOB_WIDTH_SHIFT + TEGRA_GOB_HEIGHT_SHIFT)

/* Scatter the low bits of @value into the set bits of @mask. */
static inline uint32_t tegra_gob_pdep(uint32_t value, uint32_t mask)
{
    uint32_t result = 0;

    for (uint32_t bit = 1; mask; bit <<= 1) {
        uint32_t lowest = mask & -mask;

        if (value & bit) {
            result |= lowest;
        }
        mask &= mask - 1;
    }
    return result;
}

/* Byte offset of byte column @xb, row @y in a block linear surface. */
static inline uint64_t tegra_block_linear_offset(uint32_t xb, uint32_t y, uint32_t gobs_x,
                                    uint32_t block_height_log2, bool turing_color)
{
    uint64_t block_size = (uint64_t)gobs_x << (TEGRA_GOB_SHIFT + block_height_log2);
    uint32_t block_y = y >> (TEGRA_GOB_HEIGHT_SHIFT + block_height_log2);
    uint32_t gob_y = (y >> TEGRA_GOB_HEIGHT_SHIFT) & ((1u << block_height_log2) - 1);

    /* Turing color sectors group four rows before the next 16-byte
     * column. Maxwell groups two rows. See Mesa NIL's GOB sector tables. */
    uint32_t x_mask = turing_color ? 0x14f : 0x12f;
    uint32_t y_mask = turing_color ? 0xb0 : 0xd0;

    return block_y * block_size +
           ((uint64_t)(xb >> TEGRA_GOB_WIDTH_SHIFT) << (TEGRA_GOB_SHIFT + block_height_log2)) +
           ((uint64_t)gob_y << TEGRA_GOB_SHIFT) +
           tegra_gob_pdep(xb, x_mask) + tegra_gob_pdep(y, y_mask);
}

#endif
