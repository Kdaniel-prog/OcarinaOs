/* kernel/block/block.c — block device registry, bounce-buffered sector I/O and the boot disk self-test. */
#include "block.h"
#include "partition.h"
#include "lib/sleep_lock.h"
#include "mm/dma.h"
#include "mm/heap.h"
#include "platform/serial.h"
#include <stddef.h>

#define BLOCK_DEVICE_MAXIMUM        64
#define BLOCK_BOUNCE_PAGES          16
#define BLOCK_BOUNCE_BYTES          (BLOCK_BOUNCE_PAGES * 4096u)
#define BLOCK_SIGNATURE_MAXIMUM     40
#define BLOCK_TEST_SIGNATURE        "OCARINA-TEST-DISK-"
#define BLOCK_TEST_SECTOR           1
#define BLOCK_TEST_PATTERN_SEED     0x5Au

/* Slots never move, so filesystems may keep device pointers; a rescan frees partition slots for reuse. */
static block_device_t block_devices[BLOCK_DEVICE_MAXIMUM];
static int block_device_slot_used[BLOCK_DEVICE_MAXIMUM];
static int block_device_slots_touched = 0;
static dma_buffer_t block_bounce_buffer;
static sleep_lock_t block_bounce_lock = SLEEP_LOCK_INITIALIZER;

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

int block_device_count(void) { return block_device_slots_touched; }

block_device_t *block_device_at(int index) {
    if (index < 0 || index >= block_device_slots_touched || !block_device_slot_used[index]) return NULL;
    return &block_devices[index];
}

block_device_t *block_device_find(const char *name) {
    for (int device_index = 0; device_index < block_device_slots_touched; device_index++)
        if (block_device_slot_used[device_index] && block_names_equal(block_devices[device_index].name, name))
            return &block_devices[device_index];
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

/* Callers hold block_bounce_lock: the bounce buffer is shared by every device. */
static int block_transfer_locked(block_device_t *device, uint64_t first_sector, uint32_t sector_count,
                                 void *buffer, int is_write) {
    block_transfer_function_t transfer = is_write ? device->write : device->read;
    if (!transfer) return -1;
    if (!block_bounce_buffer.virtual_address && !dma_allocate(BLOCK_BOUNCE_PAGES, &block_bounce_buffer)) return -1;

    uint32_t chunk_limit = BLOCK_BOUNCE_BYTES / device->sector_size;
    if (device->maximum_sectors_per_transfer && device->maximum_sectors_per_transfer < chunk_limit)
        chunk_limit = device->maximum_sectors_per_transfer;
    uint8_t *position = (uint8_t *)buffer;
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
    if (!device || first_sector > device->sector_count || sector_count > device->sector_count - first_sector) return -1;
    sleep_lock_acquire(&block_bounce_lock);
    int result = block_transfer_locked(device, first_sector, sector_count, buffer, is_write);
    sleep_lock_release(&block_bounce_lock);
    return result;
}

int block_read(block_device_t *device, uint64_t first_sector, uint32_t sector_count, void *buffer) {
    return block_transfer(device, first_sector, sector_count, buffer, 0);
}

int block_write(block_device_t *device, uint64_t first_sector, uint32_t sector_count, const void *buffer) {
    return block_transfer(device, first_sector, sector_count, (void *)buffer, 1);
}

int block_flush(block_device_t *device) {
    while (device && device->parent) device = device->parent;
    if (!device || !device->flush) return 0;
    sleep_lock_acquire(&block_bounce_lock);
    int result = device->flush(device);
    sleep_lock_release(&block_bounce_lock);
    return result;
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

static block_device_t *block_device_insert(const block_device_t *description) {
    if (!description->sector_size || block_device_find(description->name)) return NULL;
    for (int slot = 0; slot < BLOCK_DEVICE_MAXIMUM; slot++) {
        if (block_device_slot_used[slot]) continue;
        block_devices[slot] = *description;
        block_device_slot_used[slot] = 1;
        if (slot >= block_device_slots_touched) block_device_slots_touched = slot + 1;
        return &block_devices[slot];
    }
    return NULL;
}

/* Partitions reach the parent's driver with the partition offset added. */
static int block_partition_read(block_device_t *device, uint64_t first_sector, uint32_t sector_count, uint64_t buffer_physical_address) {
    return device->parent->read(device->parent, device->parent_first_sector + first_sector, sector_count, buffer_physical_address);
}

static int block_partition_write(block_device_t *device, uint64_t first_sector, uint32_t sector_count, uint64_t buffer_physical_address) {
    return device->parent->write(device->parent, device->parent_first_sector + first_sector, sector_count, buffer_physical_address);
}

/* Linux naming: "sda" + "1", but "nvme0n1" + "p1" because the disk name ends in a digit. */
static void block_partition_name(char name[BLOCK_DEVICE_NAME_LENGTH], const char *disk_name, uint32_t number) {
    int length = 0;
    while (disk_name[length] && length < BLOCK_DEVICE_NAME_LENGTH - 1) { name[length] = disk_name[length]; length++; }
    if (length && disk_name[length - 1] >= '0' && disk_name[length - 1] <= '9' && length < BLOCK_DEVICE_NAME_LENGTH - 1)
        name[length++] = 'p';
    char digits[10];
    int digit_count = 0;
    do { digits[digit_count++] = (char)('0' + number % 10); number /= 10; } while (number);
    while (digit_count && length < BLOCK_DEVICE_NAME_LENGTH - 1) name[length++] = digits[--digit_count];
    name[length] = '\0';
}

block_device_t *block_partition_register(block_device_t *disk, uint32_t number, uint64_t first_sector, uint64_t sector_count) {
    if (first_sector >= disk->sector_count || sector_count > disk->sector_count - first_sector || !sector_count) return NULL;
    block_device_t description = {
        .driver_name = disk->driver_name,
        .sector_size = disk->sector_size,
        .sector_count = sector_count,
        .maximum_sectors_per_transfer = disk->maximum_sectors_per_transfer,
        .read = block_partition_read,
        .write = disk->write ? block_partition_write : NULL,
        .parent = disk,
        .parent_first_sector = first_sector,
        .partition_number = number,
    };
    block_partition_name(description.name, disk->name, number);
    block_device_t *partition = block_device_insert(&description);
    if (!partition) return NULL;
    disk->partition_count++;
    block_log_prefix(partition);
    serial_puts(partition->name);
    serial_puts(": partition at sector ");
    serial_put_decimal(first_sector);
    serial_puts(", ");
    serial_put_decimal(sector_count);
    serial_puts(" sectors\n");
    return partition;
}

int block_partitions_rescan(block_device_t *disk) {
    for (int slot = 0; slot < block_device_slots_touched; slot++)
        if (block_device_slot_used[slot] && block_devices[slot].parent == disk && block_devices[slot].mounted) return -1;
    for (int slot = 0; slot < block_device_slots_touched; slot++)
        if (block_device_slot_used[slot] && block_devices[slot].parent == disk) block_device_slot_used[slot] = 0;
    disk->partition_count = 0;
    return block_partitions_scan(disk);
}

block_device_t *block_device_register(const block_device_t *description) {
    block_device_t *device = block_device_insert(description);
    if (!device) return NULL;
    block_log_prefix(device);
    serial_puts(device->name);
    serial_puts(": ");
    serial_put_decimal(device->sector_count);
    serial_puts(" sectors of ");
    serial_put_decimal(device->sector_size);
    serial_puts(" bytes\n");
    block_self_test(device);
    block_partitions_scan(device);
    return device;
}
