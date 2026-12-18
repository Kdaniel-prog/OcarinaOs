/* kernel/mm/reclaim/swap/swap_disk.h — swap partitions in the Linux SWAPSPACE2 format (see docs/kernel/memory.md, "Swap"). */
#pragma once
#include <stdint.h>
#include "block/block.h"

/* Reads the swap header of device and adds it as swap area name: area number or a negative errno. */
int swap_disk_open(block_device_t *device, const char *name, int32_t priority);
