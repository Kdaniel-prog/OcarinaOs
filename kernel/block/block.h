/* kernel/block/block.h — block device registry and sector I/O shared by all disk drivers (see docs/drivers/storage.md). */
#pragma once
#include <stdint.h>

#define BLOCK_DEVICE_NAME_LENGTH 16

typedef struct block_device block_device_t;

/* Drivers transfer sector_count sectors to or from a physically contiguous DMA buffer. */
typedef int (*block_transfer_function_t)(block_device_t *device, uint64_t first_sector,
                                         uint32_t sector_count, uint64_t buffer_physical_address);

struct block_device {
    char                      name[BLOCK_DEVICE_NAME_LENGTH];
    const char               *driver_name;
    uint32_t                  sector_size;
    uint64_t                  sector_count;
    uint32_t                  maximum_sectors_per_transfer;   /* 0 = limited only by the bounce buffer */
    block_transfer_function_t read;
    block_transfer_function_t write;
    void                     *driver_data;
};

/* Copies the description into the registry, then reads sector 0 as a boot self-test. Returns NULL when full. */
block_device_t *block_device_register(const block_device_t *description);
/* Hot-unplug: waits for the transfer in flight, then frees the slot; later I/O through old pointers fails. */
void block_device_unregister(block_device_t *device);
block_device_t *block_device_find(const char *name);

/* Writes prefix plus the first free letter ("sda", "sdb", ...) into name. */
void block_device_name_with_letter(char name[BLOCK_DEVICE_NAME_LENGTH], const char *prefix);

/* Return 0 on success, -1 on a range or device error. */
int block_read(block_device_t *device, uint64_t first_sector, uint32_t sector_count, void *buffer);
int block_write(block_device_t *device, uint64_t first_sector, uint32_t sector_count, const void *buffer);
