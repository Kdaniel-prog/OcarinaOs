#pragma once
#include "device/device.h"

/* Caller holds the hotplug lock: suspends children first, runs platform (may be NULL), resumes in order; first error. */
int device_power_cycle(device_t *first, device_t *last, int (*platform)(void));
