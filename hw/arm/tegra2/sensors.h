/*
 * Register contents of the board's sensor chips, shared by the Switch 1 and T239 machines.
 *
 *  This program is free software; you can redistribute it and/or modify it
 *  under the terms of the GNU General Public License as published by the
 *  Free Software Foundation; either version 2 of the License, or
 *  (at your option) any later version.
 */

#ifndef TEGRA_SENSORS_H
#define TEGRA_SENSORS_H

/* Load a "dummyi2c" device with the register file of a TMP451 temperature sensor. */
void tegra_sensors_init_tmp451(void *dev);

/* Load a "dummyi2c" device with the register file of a MAX17050 fuel gauge. */
void tegra_sensors_init_max17050(void *dev);

/* Load the MAX77986 charger registers for an unplugged board. */
void tegra_sensors_init_max77986(void *dev);

#endif /* TEGRA_SENSORS_H */
