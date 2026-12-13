/* tools/fuzz/fuzz_partition.c — libFuzzer target: the input is a whole disk; the MBR/GPT scanner finds partitions and each one is read. */
#include "host_kernel.h"
#include "memory_disk.h"
#include <stdlib.h>

int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size) {
    block_device_t *disk = memory_disk_register(data, size, 0);
    if (!disk) return 0;
    uint8_t sector[MEMORY_DISK_SECTOR_SIZE];
    for (int index = 0; index < block_device_count(); index++) {
        block_device_t *device = block_device_at(index);
        if (device && device->parent) {
            block_read(device, 0, 1, sector);
            block_read(device, device->sector_count - 1, 1, sector);
        }
    }
    memory_disk_unregister(disk);
    host_heap_release_all();
    return 0;
}
