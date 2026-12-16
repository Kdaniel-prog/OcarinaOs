#pragma once
#include "device/device.h"

/* Registration order is stable while the caller owns the hotplug lock. */
int device_power_cycle(device_t *first, device_t *last);
