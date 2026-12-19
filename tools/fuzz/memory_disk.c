/* tools/fuzz/memory_disk.c — see memory_disk.h. */
#include "memory_disk.h"
#include <string.h>
#include <sys/mman.h>

/* Synchronous like a driver without interrupts: the request is complete when this returns. */
static void memory_disk_submit(block_device_t *device, block_request_t *request) {
    uint8_t *sectors = (uint8_t *)device->driver_data + request->first_sector * MEMORY_DISK_SECTOR_SIZE;
    void *buffer = (void *)(uintptr_t)request->buffer_physical_address;
    size_t bytes = (size_t)request->sector_count * MEMORY_DISK_SECTOR_SIZE;
    if (request->first_sector > device->sector_count || request->sector_count > device->sector_count - request->first_sector) {
        block_request_complete(request, -1);
        return;
    }
    if (request->operation == BLOCK_OPERATION_READ) memcpy(buffer, sectors, bytes);
    if (request->operation == BLOCK_OPERATION_WRITE) memcpy(sectors, buffer, bytes);
    block_request_complete(request, 0);
}

block_device_t *memory_disk_register(const uint8_t *image, size_t size, size_t minimum_bytes) {
    size_t sector_count = ((size > minimum_bytes ? size : minimum_bytes) + MEMORY_DISK_SECTOR_SIZE - 1) / MEMORY_DISK_SECTOR_SIZE;
    if (sector_count < 2) return NULL;
    uint8_t *sectors = mmap(NULL, sector_count * MEMORY_DISK_SECTOR_SIZE, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);   /* lazy zero pages: a 32 MiB disk costs only what is touched */
    if (sectors == MAP_FAILED) return NULL;
    memcpy(sectors, image, size);
    block_device_t description = {
        .name = "fuzz0", .driver_name = "fuzz", .sector_size = MEMORY_DISK_SECTOR_SIZE, .sector_count = sector_count,
        .submit = memory_disk_submit, .driver_data = sectors,
    };
    block_device_t *device = block_device_register(&description);
    if (!device) munmap(sectors, sector_count * MEMORY_DISK_SECTOR_SIZE);
    return device;
}

void memory_disk_unregister(block_device_t *device) {
    void *sectors = device->driver_data;
    size_t bytes = device->sector_count * MEMORY_DISK_SECTOR_SIZE;
    block_device_unregister(device);
    munmap(sectors, bytes);
}
