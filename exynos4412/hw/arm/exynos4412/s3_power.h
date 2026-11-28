/*
 * Galaxy S3 power-management chip models (see s3_power.c).
 *
 * This program is free software; you can redistribute it and/or modify it
 * under the terms of the GNU General Public License version 2 or later.
 */

#ifndef HW_ARM_S3_POWER_H
#define HW_ARM_S3_POWER_H

#include "hw/i2c/i2c.h"

#define TYPE_S3_REGCHIP     "s3-i2c-regchip"
#define TYPE_S3_FUELGAUGE   "s3-max17047"
#define TYPE_S3_TOUCHKEY    "s3-cypress-touchkey"

void s3_power_attach(I2CBus *pmic_bus, I2CBus *mfd_bus, I2CBus *fg_bus,
                     I2CBus *touchkey_bus, Object *machine);

#endif
