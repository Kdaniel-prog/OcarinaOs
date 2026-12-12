/* kernel/block/partition.h — block-layer internal: registering one partition of a disk (see docs/drivers/storage.md). */
#pragma once
#include "block.h"

/* Registers sectors [first_sector, first_sector + sector_count) of disk as partition number; NULL when invalid or full. */
block_device_t *block_partition_register(block_device_t *disk, uint32_t number, uint64_t first_sector, uint64_t sector_count);
