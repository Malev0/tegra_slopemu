/*
 * NVIDIA T239 (Switch 2) GPIO controller.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#ifndef HW_ARM_TEGRA2_T239_GPIO_H
#define HW_ARM_TEGRA2_T239_GPIO_H

#define TYPE_T239_GPIO "t239-gpio"

/* Pad numbers, as in the device tree's nintendo,devicecode tables. */
#define T239_GPIO_PAD(port, pin) ((port) * 8 + (pin))

#endif
