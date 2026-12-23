/*
 * SPDX-License-Identifier: MIT
 */

#pragma once

#include <stdbool.h>
#include <stdint.h>

/* Last voltage measured on battery power, in mV; 0 = none yet. */
uint16_t codekeeb_battery_mv(void);

/* There is power on the USB cable. */
bool codekeeb_battery_charging(void);
