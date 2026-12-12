/* kernel/block/block.c — block device registry, bounce-buffered sector I/O and the boot disk self-test. */
#include "block.h"
#include "mm/dma.h"
#include "mm/heap.h"
#include "platform/serial.h"
#include "sched/sched.h"
#include <stddef.h>

#define BLOCK_DEVICE_MAXIMUM        16
#define BLOCK_BOUNCE_PAGES          16
#define BLOCK_BOUNCE_BYTES          (BLOCK_BOUNCE_PAGES * 4096u)
#define BLOCK_SIGNATURE_MAXIMUM     40
#define BLOCK_TEST_SIGNATURE        "OCARINA-TEST-DISK-"
#define BLOCK_TEST_SECTOR           1
#define BLOCK_TEST_PATTERN_SEED     0x5Au

static block_device_t block_devices[BLOCK_DEVICE_MAXIMUM];
static int block_devices_registered = 0;
static dma_buffer_t block_bounce_buffer;
static wait_queue_t block_bounce_wait_queue = WAIT_QUEUE_INITIALIZER;   // drivers sleep mid-transfer, so the bounce buffer needs a sleeping lock
static volatile uint32_t block_bounce_busy;

static void block_copy_bytes(void *destination, const void *source, uint64_t length) {
    uint8_t *destination_bytes = (uint8_t *)destination;
    const uint8_t *source_bytes = (const uint8_t *)source;
    for (uint64_t byte_index = 0; byte_index < length; byte_index++) destination_bytes[byte_index] = source_bytes[byte_index];
}

static int block_names_equal(const char *first, const char *second) {
    while (*first && *first == *second) { first++; second++; }
    return *first == *second;
}

static int block_starts_with(const char *text, const char *prefix) {
    while (*prefix) if (*text++ != *prefix++) return 0;
    return 1;
}

block_device_t *block_device_find(const char *name) {
    for (int device_index = 0; device_index < block_devices_registered; device_index++)
        if (block_names_equal(block_devices[device_index].name, name)) return &block_devices[device_index];
    return NULL;
}

void block_device_name_with_letter(char name[BLOCK_DEVICE_NAME_LENGTH], const char *prefix) {
    int length = 0;
    while (prefix[length] && length < BLOCK_DEVICE_NAME_LENGTH - 2) { name[length] = prefix[length]; length++; }
    name[length + 1] = '\0';
    for (char letter = 'a'; letter <= 'z'; letter++) {
        name[length] = letter;
        if (!block_device_find(name)) return;
    }
}

static int block_bounce_try_acquire(void *context) {
    (void)context;
    return __atomic_exchange_n(&block_bounce_busy, 1, __ATOMIC_ACQUIRE) == 0;
}

static int block_transfer_locked(block_device_t *device, block_transfer_function_t transfer, uint64_t first_sector,
                                 uint32_t sector_count, uint8_t *position, int is_write) {
    if (!block_bounce_buffer.virtual_address && !dma_allocate(BLOCK_BOUNCE_PAGES, &block_bounce_buffer)) return -1;
    uint32_t chunk_limit = BLOCK_BOUNCE_BYTES / device->sector_size;
    if (device->maximum_sectors_per_transfer && device->maximum_sectors_per_transfer < chunk_limit)
        chunk_limit = device->maximum_sectors_per_transfer;
    while (sector_count) {
        uint32_t chunk = sector_count < chunk_limit ? sector_count : chunk_limit;
        uint64_t chunk_bytes = (uint64_t)chunk * device->sector_size;
        if (is_write) block_copy_bytes(block_bounce_buffer.virtual_address, position, chunk_bytes);
        if (transfer(device, first_sector, chunk, block_bounce_buffer.physical_address) != 0) return -1;
        if (!is_write) block_copy_bytes(position, block_bounce_buffer.virtual_address, chunk_bytes);
        position += chunk_bytes;
        first_sector += chunk;
        sector_count -= chunk;
    }
    return 0;
}

static int block_transfer(block_device_t *device, uint64_t first_sector, uint32_t sector_count,
                          void *buffer, int is_write) {
    if (!device) return -1;
    wait_queue_wait(&block_bounce_wait_queue, block_bounce_try_acquire, NULL);
    // Checked under the lock: an unplugged device's slot is zeroed, so its I/O fails here.
    block_transfer_function_t transfer = is_write ? device->write : device->read;
    int result = -1;
    if (transfer && first_sector <= device->sector_count && sector_count <= device->sector_count - first_sector)
        result = block_transfer_locked(device, transfer, first_sector, sector_count, (uint8_t *)buffer, is_write);
    __atomic_store_n(&block_bounce_busy, 0, __ATOMIC_RELEASE);
    wait_queue_wake_all(&block_bounce_wait_queue);
    return result;
}

int block_read(block_device_t *device, uint64_t first_sector, uint32_t sector_count, void *buffer) {
    return block_transfer(device, first_sector, sector_count, buffer, 0);
}

int block_write(block_device_t *device, uint64_t first_sector, uint32_t sector_count, const void *buffer) {
    return block_transfer(device, first_sector, sector_count, (void *)buffer, 1);
}

static void block_log_prefix(const block_device_t *device) {
    serial_puts("[");
    serial_puts(device->driver_name);
    serial_puts("] ");
}

/* Writes and reads back a pattern sector; only called on disks that carry the test signature. */
static void block_verify_write(block_device_t *device, uint8_t *sector) {
    for (uint32_t byte_index = 0; byte_index < device->sector_size; byte_index++)
        sector[byte_index] = (uint8_t)(byte_index ^ BLOCK_TEST_PATTERN_SEED);
    int verified = block_write(device, BLOCK_TEST_SECTOR, 1, sector) == 0;
    for (uint32_t byte_index = 0; byte_index < device->sector_size; byte_index++) sector[byte_index] = 0;
    verified = verified && block_read(device, BLOCK_TEST_SECTOR, 1, sector) == 0;
    for (uint32_t byte_index = 0; verified && byte_index < device->sector_size; byte_index++)
        verified = sector[byte_index] == (uint8_t)(byte_index ^ BLOCK_TEST_PATTERN_SEED);
    block_log_prefix(device);
    serial_puts(verified ? "sector 1 write verified\n" : "sector 1 write check FAILED\n");
}

/* Reads sector 0 and prints its leading printable text, which proves a real DMA read. */
static void block_self_test(block_device_t *device) {
    uint8_t *sector = (uint8_t *)kmalloc(device->sector_size);
    if (!sector) return;
    block_log_prefix(device);
    if (block_read(device, 0, 1, sector) != 0) {
        serial_puts("sector 0 read FAILED\n");
        kfree(sector);
        return;
    }
    char signature[BLOCK_SIGNATURE_MAXIMUM + 1];
    int length = 0;
    while (length < BLOCK_SIGNATURE_MAXIMUM && sector[length] >= ' ' && sector[length] <= '~') {
        signature[length] = (char)sector[length];
        length++;
    }
    signature[length] = '\0';
    serial_puts("sector 0: ");
    serial_puts(signature);
    serial_puts("\n");
    if (block_starts_with(signature, BLOCK_TEST_SIGNATURE)) block_verify_write(device, sector);
    kfree(sector);
}

/* Slots of unplugged devices (empty name) are reused before the table grows. */
static block_device_t *block_device_slot_allocate(void) {
    for (int device_index = 0; device_index < block_devices_registered; device_index++)
        if (!block_devices[device_index].name[0]) return &block_devices[device_index];
    return block_devices_registered < BLOCK_DEVICE_MAXIMUM ? &block_devices[block_devices_registered++] : NULL;
}

block_device_t *block_device_register(const block_device_t *description) {
    if (!description->sector_size || !description->name[0] || block_device_find(description->name)) return NULL;
    block_device_t *device = block_device_slot_allocate();
    if (!device) return NULL;
    *device = *description;
    block_log_prefix(device);
    serial_puts(device->name);
    serial_puts(": ");
    serial_put_decimal(device->sector_count);
    serial_puts(" sectors of ");
    serial_put_decimal(device->sector_size);
    serial_puts(" bytes\n");
    block_self_test(device);
    return device;
}

void block_device_unregister(block_device_t *device) {
    wait_queue_wait(&block_bounce_wait_queue, block_bounce_try_acquire, NULL);
    block_log_prefix(device);
    serial_puts(device->name);
    serial_puts(" removed\n");
    *device = (block_device_t){ 0 };
    __atomic_store_n(&block_bounce_busy, 0, __ATOMIC_RELEASE);
    wait_queue_wake_all(&block_bounce_wait_queue);
}
