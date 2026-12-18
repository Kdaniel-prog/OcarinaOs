/* kernel/block/block.c — block device registry, bounce-buffered sector I/O and the boot disk self-test. */
#include "block.h"
#include "partition.h"
#include "lib/memory.h"
#include "lib/locks/sleep_lock.h"
#include "mm/physical/dma.h"
#include "mm/heap/heap.h"
#include "hal/platform/serial.h"
#include "hal/platform/time/system_timer.h"
#include <stddef.h>

#define BLOCK_BOUNCE_PAGES          16
#define BLOCK_BOUNCE_BYTES          (BLOCK_BOUNCE_PAGES * 4096u)
#define BLOCK_SIGNATURE_MAXIMUM     40
#define BLOCK_TEST_SIGNATURE        "OCARINA-TEST-DISK-"
#define BLOCK_TEST_SECTOR           1
#define BLOCK_TEST_PATTERN_SEED     0x5Au
#define BLOCK_DISCARD_TEST_BYTES    65536u    /* written, discarded and read back zero, from byte 64 KiB on */
#define BLOCK_SECTOR_SIZE_MINIMUM   512
#define BLOCK_SECTOR_SIZE_MAXIMUM   4096
#define BLOCK_INTERRUPT_RECHECK_TICKS (SYSTEM_TIMER_TICKS_PER_SECOND / 10)

/* Live devices only: a removed device leaves its slot at once, and its memory goes with the last reference. */
static block_device_t *block_devices[BLOCK_DEVICE_MAXIMUM];
static int block_devices_registered = 0;   /* slots used so far, free ones included */
static dma_buffer_t block_bounce_buffer;
static sleep_lock_t block_bounce_lock = SLEEP_LOCK_INITIALIZER;   /* drivers sleep mid-transfer */

static int block_names_equal(const char *first, const char *second) {
    while (*first && *first == *second) { first++; second++; }
    return *first == *second;
}

static int block_starts_with(const char *text, const char *prefix) {
    while (*prefix) if (*text++ != *prefix++) return 0;
    return 1;
}

int block_device_count(void) { return block_devices_registered; }

block_device_t *block_device_at(int index) {
    return index >= 0 && index < block_devices_registered ? block_devices[index] : NULL;
}

block_device_t *block_device_find(const char *name) {
    for (int device_index = 0; device_index < block_devices_registered; device_index++)
        if (block_devices[device_index] && block_names_equal(block_devices[device_index]->name, name))
            return block_devices[device_index];
    return NULL;
}

block_device_t *block_device_find_by_partition_guid(const uint8_t guid[BLOCK_GUID_SIZE]) {
    for (int device_index = 0; device_index < block_devices_registered; device_index++) {
        block_device_t *device = block_devices[device_index];
        if (device && device->parent && memory_equal(device->partition_guid, guid, BLOCK_GUID_SIZE)) return device;
    }
    return NULL;
}

void block_device_retain(block_device_t *device) { device_retain(&device->device); }

void block_device_release(block_device_t *device) { device_release(&device->device); }

/* The device model calls this after the last reference; a partition then lets go of its disk. */
static void block_device_free(device_t *model) {
    block_device_t *device = (block_device_t *)((char *)model - offsetof(block_device_t, device));
    block_device_t *disk = device->parent;
    kfree(device);
    if (disk) block_device_release(disk);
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

int block_command_wait(wait_queue_t *queue, int (*condition)(void *context), void *context, int polled) {
    /* Match wait_queue_wait_timeout's monotonic clock even when the last timer interrupt was delayed. */
    uint64_t now = system_timer_nanoseconds() / SYSTEM_TIMER_NANOSECONDS_PER_TICK;
    uint64_t deadline = now + BLOCK_COMMAND_TIMEOUT_TICKS;
    uint64_t interval = polled ? 1 : BLOCK_INTERRUPT_RECHECK_TICKS;
    while (!condition(context)) {
        now = system_timer_nanoseconds() / SYSTEM_TIMER_NANOSECONDS_PER_TICK;
        if (now >= deadline) return condition(context);
        uint64_t wake = now + interval;
        wait_queue_wait_timeout(queue, condition, context, wake < deadline ? wake : deadline);
    }
    return 1;
}

static int block_transfer_locked(block_device_t *device, block_transfer_function_t transfer, uint64_t first_sector,
                                 uint32_t sector_count, uint8_t *position, int is_write) {
    /* One buffer serves every disk driver, and some controllers (AHCI without S64A) reach only 32 bits. */
    if (!block_bounce_buffer.virtual_address && !dma_allocate(BLOCK_BOUNCE_PAGES, DMA_LIMIT_32_BIT, &block_bounce_buffer)) return -1;
    uint32_t chunk_limit = BLOCK_BOUNCE_BYTES / device->sector_size;
    if (device->maximum_sectors_per_transfer && device->maximum_sectors_per_transfer < chunk_limit)
        chunk_limit = device->maximum_sectors_per_transfer;
    while (sector_count) {
        uint32_t chunk = sector_count < chunk_limit ? sector_count : chunk_limit;
        uint64_t chunk_bytes = (uint64_t)chunk * device->sector_size;
        if (is_write) memory_copy(block_bounce_buffer.virtual_address, position, chunk_bytes);
        int result = transfer(device, first_sector, chunk, block_bounce_buffer.physical_address);
        // A stuck device may still write the bounce buffer, so it is abandoned (never reused) and the next transfer gets a new one.
        if (result == BLOCK_TRANSFER_DEVICE_STUCK) block_bounce_buffer = (dma_buffer_t){ 0 };
        if (result != 0) return -1;
        if (!is_write) memory_copy(position, block_bounce_buffer.virtual_address, chunk_bytes);
        position += chunk_bytes;
        first_sector += chunk;
        sector_count -= chunk;
    }
    return 0;
}

static block_accounting_hooks_t accounting_hooks;

void block_set_accounting_hooks(const block_accounting_hooks_t *hooks) { accounting_hooks = *hooks; }

static int block_transfer(block_device_t *device, uint64_t first_sector, uint32_t sector_count,
                          void *buffer, int is_write) {
    if (!device || device->removed) return -1;
    block_device_retain(device);   /* the throttle and the driver sleep */
    const block_device_t *disk = device->parent ? device->parent : device;
    uint32_t disk_number = disk->device.device_number;
    uint64_t bytes = (uint64_t)sector_count * device->sector_size;
    int holds_disk = accounting_hooks.throttle && accounting_hooks.throttle(disk_number, is_write, bytes);
    sleep_lock_acquire(&block_bounce_lock);
    /* Checked under the lock: removal clears the callbacks, so I/O through an old pointer fails here. */
    block_transfer_function_t transfer = is_write ? device->write : device->read;
    int result = -1;
    if (transfer && first_sector <= device->sector_count && sector_count <= device->sector_count - first_sector)
        result = block_transfer_locked(device, transfer, first_sector, sector_count, (uint8_t *)buffer, is_write);
    sleep_lock_release(&block_bounce_lock);
    if (result == 0 && accounting_hooks.charge) accounting_hooks.charge(disk_number, is_write, bytes);
    if (holds_disk) accounting_hooks.finish(disk_number);
    block_device_release(device);
    return result;
}

int block_read(block_device_t *device, uint64_t first_sector, uint32_t sector_count, void *buffer) {
    return block_transfer(device, first_sector, sector_count, buffer, 0);
}

int block_write(block_device_t *device, uint64_t first_sector, uint32_t sector_count, const void *buffer) {
    return block_transfer(device, first_sector, sector_count, (void *)buffer, 1);
}

int block_flush(block_device_t *device) {
    if (!device || device->removed) return -1;
    block_device_retain(device);
    sleep_lock_acquire(&block_bounce_lock);
    block_device_t *disk = device->parent ? device->parent : device;
    int result = device->removed ? -1 : disk->flush ? disk->flush(disk) : 0;
    sleep_lock_release(&block_bounce_lock);
    block_device_release(device);
    return result;
}

int block_discard(block_device_t *device, uint64_t first_sector, uint64_t sector_count) {
    if (!device || device->removed) return -1;
    block_device_retain(device);
    sleep_lock_acquire(&block_bounce_lock);
    block_device_t *disk = device->parent ? device->parent : device;
    int result = device->removed ? -1 : disk->discard ? -1 : BLOCK_DISCARD_UNSUPPORTED;
    if (disk->discard && first_sector <= device->sector_count && sector_count <= device->sector_count - first_sector) {
        uint64_t limit = disk->maximum_discard_sectors ? disk->maximum_discard_sectors : sector_count;
        uint64_t start = first_sector + (device->parent ? device->parent_first_sector : 0);
        result = 0;
        while (sector_count && result == 0) {
            uint64_t chunk = sector_count < limit ? sector_count : limit;
            result = disk->discard(disk, start, chunk);
            start += chunk;
            sector_count -= chunk;
        }
    }
    sleep_lock_release(&block_bounce_lock);
    block_device_release(device);
    return result;
}

/* Holds the I/O lock until block_io_resume, so no transfer reaches a disk while its device is suspended; the disks' caches are flushed first. */
void block_io_suspend(void) {
    sleep_lock_acquire(&block_bounce_lock);
    for (int index = 0; index < block_devices_registered; index++) {
        block_device_t *device = block_devices[index];
        if (device && !device->parent && device->flush) device->flush(device);
    }
}

void block_io_resume(void) { sleep_lock_release(&block_bounce_lock); }

/* Takes the I/O lock for good, so no transfer can reach a disk after its shutdown (Linux device_shutdown). */
void block_shutdown_all(void) {
    sleep_lock_acquire(&block_bounce_lock);
    for (int index = 0; index < block_devices_registered; index++) {
        block_device_t *device = block_devices[index];
        if (!device || device->parent) continue;
        if (device->flush) device->flush(device);
        if (device->shutdown) device->shutdown(device);
    }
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

/* Fills a range with a pattern, discards it and expects zeros: QEMU unmaps the range of a drive with discard=unmap. */
static void block_verify_discard(block_device_t *device) {
    uint32_t sector_count = BLOCK_DISCARD_TEST_BYTES / device->sector_size;
    uint64_t first_sector = BLOCK_DISCARD_TEST_BYTES / device->sector_size;
    uint8_t *range = kmalloc(BLOCK_DISCARD_TEST_BYTES);
    block_log_prefix(device);
    if (!device->discard || !range) { serial_puts(range ? "discard not supported\n" : "discard check out of memory\n"); kfree(range); return; }
    memory_set(range, BLOCK_TEST_PATTERN_SEED, BLOCK_DISCARD_TEST_BYTES);
    int verified = block_write(device, first_sector, sector_count, range) == 0 && block_discard(device, first_sector, sector_count) == 0 &&
                   block_read(device, first_sector, sector_count, range) == 0;
    for (uint32_t byte_index = 0; verified && byte_index < BLOCK_DISCARD_TEST_BYTES; byte_index++) verified = range[byte_index] == 0;
    serial_puts(verified ? "discard verified\n" : "discard check FAILED\n");
    kfree(range);
}

/* Reads sector 0 and prints its leading printable text, which proves a real DMA read. */
static void block_self_test(block_device_t *device) {
    uint8_t *sector = (uint8_t *)kmalloc(device->sector_size);
    if (!sector) return;
    int read_result = block_read(device, 0, 1, sector);
    block_log_prefix(device);   // after the read: driver recovery messages come first
    if (read_result != 0) {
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
    if (block_starts_with(signature, BLOCK_TEST_SIGNATURE)) { block_verify_write(device, sector); block_verify_discard(device); }
    kfree(sector);
}

/* Free slots are reused before the table grows; -1 when it is full. */
static int block_device_slot_allocate(void) {
    for (int device_index = 0; device_index < block_devices_registered; device_index++)
        if (!block_devices[device_index]) return device_index;
    return block_devices_registered < BLOCK_DEVICE_MAXIMUM ? block_devices_registered++ : -1;
}

/* A new device with the registry's reference, so an old pointer never names a later device. */
static block_device_t *block_device_insert(const block_device_t *description) {
    if (!description->sector_size || !description->name[0] || block_device_find(description->name)) return NULL;
    int slot = block_device_slot_allocate();
    block_device_t *device = slot < 0 ? NULL : kmalloc(sizeof(*device));
    if (!device) return NULL;
    *device = *description;
    device->device = (device_t){ .release = block_device_free };
    device_retain(&device->device);
    block_devices[slot] = device;
    return device;
}

/* Ends the device's I/O and frees its slot; the caller holds the I/O lock, so no transfer is in flight. */
static void block_device_detach_locked(block_device_t *device) {
    for (int device_index = 0; device_index < block_devices_registered; device_index++)
        if (block_devices[device_index] == device) block_devices[device_index] = NULL;
    device->removed = 1;
    device->read = NULL;
    device->write = NULL;
    device->flush = NULL;
    device->discard = NULL;
    device->shutdown = NULL;
    device->driver_data = NULL;
}

/* Partitions reach the parent's driver with the partition offset added (the caller holds the bounce lock). */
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
    block_device_retain(disk);   /* dropped by block_device_free: a removed partition still names its disk */
    partition->next_partition = disk->first_partition;
    disk->first_partition = partition;
    block_device_model_add(partition);
    block_log_prefix(partition);
    serial_puts(partition->name);
    serial_puts(": partition at sector ");
    serial_put_decimal(first_sector);
    serial_puts(", ");
    serial_put_decimal(sector_count);
    serial_puts(" sectors\n");
    return partition;
}

/* Removes the partitions from the driver model before the bounce lock: probes take the hot-plug lock first, then this one. */
static void block_partition_devices_remove(block_device_t *disk) {
    for (block_device_t *partition = disk->first_partition; partition; partition = partition->next_partition)
        block_device_model_remove(partition);
}

/* Detaches the disk's partitions under the I/O lock and returns them; the caller drops their registry references after the lock. */
static block_device_t *block_partitions_detach_locked(block_device_t *disk) {
    block_device_t *partitions = disk->first_partition;
    for (block_device_t *partition = partitions; partition; partition = partition->next_partition) block_device_detach_locked(partition);
    disk->first_partition = NULL;
    return partitions;
}

static void block_partitions_release(block_device_t *partition) {
    while (partition) {
        block_device_t *next = partition->next_partition;
        partition->next_partition = NULL;
        block_device_release(partition);
        partition = next;
    }
}

int block_partitions_rescan(block_device_t *disk) {
    for (block_device_t *partition = disk->first_partition; partition; partition = partition->next_partition)
        if (partition->mounted) return -1;
    block_partition_devices_remove(disk);
    sleep_lock_acquire(&block_bounce_lock);
    block_device_t *partitions = block_partitions_detach_locked(disk);
    sleep_lock_release(&block_bounce_lock);
    block_partitions_release(partitions);
    return block_partitions_scan(disk);
}

/* Like Linux blk_validate_block_size: anything else would divide by zero or make the bounce-buffer loop never progress. */
static int block_sector_size_valid(uint32_t sector_size) {
    return sector_size >= BLOCK_SECTOR_SIZE_MINIMUM && sector_size <= BLOCK_SECTOR_SIZE_MAXIMUM && !(sector_size & (sector_size - 1));
}

void block_model_append(char model[BLOCK_MODEL_LENGTH], const char *text, uint32_t length) {
    uint32_t used = 0;
    while (model[used]) used++;
    while (length && (text[length - 1] == ' ' || !text[length - 1])) length--;
    if (!length) return;
    if (used && used < BLOCK_MODEL_LENGTH - 1) model[used++] = ' ';
    for (uint32_t index = 0; index < length && text[index] && used < BLOCK_MODEL_LENGTH - 1; index++) model[used++] = text[index];
    model[used] = '\0';
}

block_device_t *block_device_register(const block_device_t *description) {
    if (!block_sector_size_valid(description->sector_size)) {
        serial_puts("[block] ");
        serial_puts(description->name);
        serial_puts(": sector size ");
        serial_put_decimal(description->sector_size);
        serial_puts(" not supported, rejected\n");
        return NULL;
    }
    block_device_t *device = block_device_insert(description);
    if (!device) return NULL;
    block_log_prefix(device);
    serial_puts(device->name);
    serial_puts(": ");
    serial_put_decimal(device->sector_count);
    serial_puts(" sectors of ");
    serial_put_decimal(device->sector_size);
    serial_puts(" bytes");
    if (device->model[0]) serial_puts(", ");
    serial_puts(device->model);
    serial_puts(device->removable ? ", removable\n" : "\n");
    block_device_model_add(device);
    block_self_test(device);
    block_partitions_scan(device);
    return device;
}

void block_device_unregister(block_device_t *device) {
    block_partition_devices_remove(device);
    block_device_model_remove(device);
    sleep_lock_acquire(&block_bounce_lock);
    block_log_prefix(device);
    serial_puts(device->name);
    serial_puts(" removed\n");
    block_device_t *partitions = block_partitions_detach_locked(device);
    block_device_detach_locked(device);
    sleep_lock_release(&block_bounce_lock);
    block_partitions_release(partitions);
    block_device_release(device);
}
