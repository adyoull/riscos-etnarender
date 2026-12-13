/* imx6_sensors.h (0.07): the chip's temperature and the ARM's clock.
   SPDX-License-Identifier: GPL-2.0-only
   Copyright (c) 2026 Andrew Youll */
#ifndef IMX6_SENSORS_H
#define IMX6_SENSORS_H
#include <stdint.h>
int imx6_temperature_mc (int32_t *mc);	/* 1 and millidegrees C, or 0: none (yet) */
uint32_t imx6_arm_mhz (void);		/* 0 if it can't be told */
#endif
