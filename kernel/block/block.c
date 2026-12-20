/* kernel/block/block.c — block device registry, partition-to-disk mapping, power transitions and the boot disk self-test. */
#include "block.h"
#include "partition.h"
#include "block/queue/request_queue.h"
#include "lib/memory.h"
#include "lib/locks/sleep_lock.h"
#include "mm/heap/heap.h"
#include "hal/platform/serial.h"
#include <stddef.h>

#define BLOCK_SIGNATURE_MAXIMUM     40
#define BLOCK_TEST_SIGNATURE        "OCARINA-TEST-DISK-"
#define BLOCK_TEST_SECTOR           1
#define BLOCK_TEST_PATTERN_SEED     0x5Au
#define BLOCK_DISCARD_TEST_BYTES    65536u    /* written, discarded and read back zero, from byte 64 KiB on */
#define BLOCK_SECTOR_SIZE_MINIMUM   512
#define BLOCK_SECTOR_SIZE_MAXIMUM   4096

/* Live devices only: a removed device leaves its slot at once, and its memory goes with the last reference. */
static block_device_t *block_devices[BLOCK_DEVICE_MAXIMUM];
static int block_devices_registered = 0;   /* slots used so far, free ones included */
static sleep_lock_t block_registry_lock = SLEEP_LOCK_INITIALIZER;   /* the slots and their count; nothing sleeps or locks under it */
static block_accounting_hooks_t accounting_hooks;

static int block_names_equal(const char *first, const char *second) {
    while (*first && *first == *second) { first++; second++; }
    return *first == *second;
}

static int block_starts_with(const char *text, const char *prefix) {
    while (*prefix) if (*text++ != *prefix++) return 0;
    return 1;
}

int block_device_count(void) { return __atomic_load_n(&block_devices_registered, __ATOMIC_ACQUIRE); }

block_device_t *block_device_at(int index) {
    sleep_lock_acquire(&block_registry_lock);
    block_device_t *device = index >= 0 && index < block_devices_registered ? block_devices[index] : NULL;
    sleep_lock_release(&block_registry_lock);
    return device;
}

/* The registry lock is held; at most BLOCK_DEVICE_MAXIMUM slots. */
static block_device_t *block_device_find_locked(const char *name) {
    for (int device_index = 0; device_index < block_devices_registered; device_index++)
        if (block_devices[device_index] && block_names_equal(block_devices[device_index]->name, name))
            return block_devices[device_index];
    return NULL;
}

block_device_t *block_device_find(const char *name) {
    sleep_lock_acquire(&block_registry_lock);
    block_device_t *device = block_device_find_locked(name);
    sleep_lock_release(&block_registry_lock);
    return device;
}

block_device_t *block_device_find_by_partition_guid(const uint8_t guid[BLOCK_GUID_SIZE]) {
    block_device_t *found = NULL;
    sleep_lock_acquire(&block_registry_lock);
    for (int device_index = 0; device_index < block_devices_registered && !found; device_index++) {
        block_device_t *device = block_devices[device_index];
        if (device && device->parent && memory_equal(device->partition_guid, guid, BLOCK_GUID_SIZE)) found = device;
    }
    sleep_lock_release(&block_registry_lock);
    return found;
}

void block_device_retain(block_device_t *device) { device_retain(&device->device); }

void block_device_release(block_device_t *device) { device_release(&device->device); }

int block_device_claim(block_device_t *device) { return !__atomic_exchange_n(&device->mounted, 1, __ATOMIC_ACQ_REL); }

void block_device_unclaim(block_device_t *device) { __atomic_store_n(&device->mounted, 0, __ATOMIC_RELEASE); }

/* The device model calls this after the last reference; a partition then lets go of its disk. */
static void block_device_free(device_t *model) {
    block_device_t *device = (block_device_t *)((char *)model - offsetof(block_device_t, device));
    block_device_t *disk = device->parent;
    if (!disk) block_queue_release(device->queue);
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

void block_set_accounting_hooks(const block_accounting_hooks_t *hooks) { accounting_hooks = *hooks; }

static block_device_t *block_disk_of(block_device_t *device) { return device->parent ? device->parent : device; }

/* The command's range is the device's (a partition's own sectors); it reaches the disk's queue with the partition offset added. */
static int block_transfer(block_device_t *device, block_command_t command) {
    if (!device || device->removed) return -1;
    block_device_retain(device);   /* the throttle and the driver sleep */
    block_device_t *disk = block_disk_of(device);
    uint32_t disk_number = disk->device.device_number;
    int is_write = command.operation == BLOCK_OPERATION_WRITE;
    uint64_t bytes = command.sector_count * device->sector_size;
    int holds_disk = accounting_hooks.throttle && accounting_hooks.throttle(disk_number, is_write, bytes);
    int result = -1;
    if (command.first_sector <= device->sector_count && command.sector_count <= device->sector_count - command.first_sector &&
        !(is_write && disk->read_only)) {
        command.first_sector += device->parent_first_sector;
        result = block_queue_transfer(disk, &command);
    }
    if (result == 0 && accounting_hooks.charge) accounting_hooks.charge(disk_number, is_write, bytes);
    if (holds_disk) accounting_hooks.finish(disk_number);
    block_device_release(device);
    return result;
}

int block_read(block_device_t *device, uint64_t first_sector, uint32_t sector_count, void *buffer) {
    return block_transfer(device, (block_command_t){ .operation = BLOCK_OPERATION_READ, .first_sector = first_sector,
                                                     .sector_count = sector_count, .data = buffer });
}

int block_write(block_device_t *device, uint64_t first_sector, uint32_t sector_count, const void *buffer) {
    return block_transfer(device, (block_command_t){ .operation = BLOCK_OPERATION_WRITE, .first_sector = first_sector,
                                                     .sector_count = sector_count, .data = (uint8_t *)buffer });
}

/* Covers every write that completed before it, as Linux REQ_PREFLUSH does: block_write returns only after completion. */
int block_flush(block_device_t *device) {
    if (!device || device->removed) return -1;
    block_device_retain(device);
    block_device_t *disk = block_disk_of(device);
    int result = disk->volatile_write_cache ? block_queue_execute(disk, &(block_command_t){ .operation = BLOCK_OPERATION_FLUSH }) : 0;
    block_device_release(device);
    return result;
}

int block_discard(block_device_t *device, uint64_t first_sector, uint64_t sector_count) {
    if (!device || device->removed) return -1;
    block_device_t *disk = block_disk_of(device);
    if (!disk->discard_supported || disk->read_only) return BLOCK_DISCARD_UNSUPPORTED;
    if (first_sector > device->sector_count || sector_count > device->sector_count - first_sector) return -1;
    block_device_retain(device);
    uint64_t limit = disk->maximum_discard_sectors ? disk->maximum_discard_sectors : sector_count;
    block_command_t command = { .operation = BLOCK_OPERATION_DISCARD, .first_sector = first_sector + device->parent_first_sector };
    int result = 0;
    while (sector_count && result == 0) {
        command.sector_count = sector_count < limit ? sector_count : limit;
        result = block_queue_execute(disk, &command);
        command.first_sector += command.sector_count;
        sector_count -= command.sector_count;
    }
    block_device_release(device);
    return result;
}

/* The registered whole disks, each with a reference, so the caller may sleep on them; returns their count. */
static int block_disks_collect(block_device_t *disks[BLOCK_DEVICE_MAXIMUM]) {
    int count = 0;
    sleep_lock_acquire(&block_registry_lock);
    for (int index = 0; index < block_devices_registered; index++) {
        block_device_t *device = block_devices[index];
        if (!device || device->parent) continue;
        block_device_retain(device);
        disks[count++] = device;
    }
    sleep_lock_release(&block_registry_lock);
    return count;
}

static void block_disks_drop(block_device_t *disks[BLOCK_DEVICE_MAXIMUM], int count) {
    for (int index = 0; index < count; index++) block_device_release(disks[index]);
}

/* Stops every disk's queue, waits until each drains, then flushes through the stopped queue (Linux blk_mq_freeze_queue). */
static void block_disks_quiesce(block_device_t *disks[BLOCK_DEVICE_MAXIMUM], int count) {
    for (int index = 0; index < count; index++) block_queue_stop(disks[index]->queue);
    for (int index = 0; index < count; index++) {
        block_device_t *disk = disks[index];
        block_queue_drain(disk->queue);
        if (disk->volatile_write_cache && !disk->removed)
            block_queue_execute(disk, &(block_command_t){ .operation = BLOCK_OPERATION_FLUSH, .ignore_stop = 1 });
    }
}

/* Linux keeps each queue frozen until resume, so the disks stopped here are the ones block_io_resume starts again. */
static block_device_t *suspended_disks[BLOCK_DEVICE_MAXIMUM];
static int suspended_disk_count;

void block_io_suspend(void) {
    suspended_disk_count = block_disks_collect(suspended_disks);
    block_disks_quiesce(suspended_disks, suspended_disk_count);
}

void block_io_resume(void) {
    for (int index = 0; index < suspended_disk_count; index++) block_queue_start(suspended_disks[index]->queue);
    block_disks_drop(suspended_disks, suspended_disk_count);
    suspended_disk_count = 0;
}

/* The queues stay stopped, so no request can reach a disk after its shutdown (Linux device_shutdown). */
void block_shutdown_all(void) {
    block_device_t *disks[BLOCK_DEVICE_MAXIMUM];
    int count = block_disks_collect(disks);
    block_disks_quiesce(disks, count);
    for (int index = 0; index < count; index++)
        if (disks[index]->shutdown) disks[index]->shutdown(disks[index]);
    block_disks_drop(disks, count);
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
    if (!device->discard_supported || !range) { serial_puts(range ? "discard not supported\n" : "discard check out of memory\n"); kfree(range); return; }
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

/* Free slots are reused before the table grows; -1 when it is full. The registry lock is held. */
static int block_device_slot_allocate(void) {
    for (int device_index = 0; device_index < block_devices_registered; device_index++)
        if (!block_devices[device_index]) return device_index;
    return block_devices_registered < BLOCK_DEVICE_MAXIMUM ? block_devices_registered++ : -1;
}

/* A new device with the registry's reference, so an old pointer never names a later device; a disk gets its request queue. */
static block_device_t *block_device_insert(const block_device_t *description) {
    if (!description->sector_size || !description->name[0]) return NULL;
    block_device_t *device = kmalloc(sizeof(*device));
    if (!device) return NULL;
    *device = *description;
    device->device = (device_t){ .release = block_device_free, .parent = description->device.parent };
    device->queue = description->parent ? NULL : block_queue_create(description);
    sleep_lock_acquire(&block_registry_lock);
    int slot = (description->parent || device->queue) && !block_device_find_locked(description->name) ? block_device_slot_allocate() : -1;
    if (slot >= 0) {
        device_retain(&device->device);
        block_devices[slot] = device;
    }
    sleep_lock_release(&block_registry_lock);
    if (slot >= 0) return device;
    block_queue_release(device->queue);
    kfree(device);
    return NULL;
}

/* Ends the device's I/O and frees its slot; its disk's queue has drained, so no request is in flight. */
static void block_device_detach(block_device_t *device) {
    sleep_lock_acquire(&block_registry_lock);
    for (int device_index = 0; device_index < block_devices_registered; device_index++)
        if (block_devices[device_index] == device) block_devices[device_index] = NULL;
    sleep_lock_release(&block_registry_lock);
    device->removed = 1;
    device->submit = NULL;
    device->poll = NULL;
    device->timeout = NULL;
    device->shutdown = NULL;
    device->ata_command = NULL;
    device->nvme_admin_command = NULL;
    device->driver_data = NULL;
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
        .read_only = disk->read_only,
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

/* Removes the partitions from the driver model first: probes take the hot-plug lock, then sleep on block requests. */
static void block_partition_devices_remove(block_device_t *disk) {
    for (block_device_t *partition = disk->first_partition; partition; partition = partition->next_partition)
        block_device_model_remove(partition);
}

/* Detaches the disk's partitions and returns them; the caller drops their registry references. */
static block_device_t *block_partitions_detach(block_device_t *disk) {
    block_device_t *partitions = disk->first_partition;
    for (block_device_t *partition = partitions; partition; partition = partition->next_partition) block_device_detach(partition);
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

/* The disk's queue is stopped and drained, so no request through an old partition is in flight while they go. */
int block_partitions_rescan(block_device_t *disk) {
    for (block_device_t *partition = disk->first_partition; partition; partition = partition->next_partition)
        if (partition->mounted) return -1;
    block_partition_devices_remove(disk);
    block_queue_stop(disk->queue);
    block_queue_drain(disk->queue);
    block_device_t *partitions = block_partitions_detach(disk);
    block_queue_start(disk->queue);
    block_partitions_release(partitions);
    return block_partitions_scan(disk);
}

/* Like Linux blk_validate_block_size: anything else would divide by zero or make the bounce-buffer split never progress. */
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

/* New requests fail at once; the ones in flight finish (the driver fails them when the device is gone) before the callbacks go. */
void block_device_unregister(block_device_t *device) {
    block_partition_devices_remove(device);
    block_device_model_remove(device);
    block_queue_kill(device->queue);
    block_log_prefix(device);
    serial_puts(device->name);
    serial_puts(" removed\n");
    block_device_t *partitions = block_partitions_detach(device);
    block_device_detach(device);
    block_partitions_release(partitions);
    block_device_release(device);
}
