/* kernel/block/block_sysfs.c — block class devices: /sys/class/block, /sys/block, device numbers (block/genhd.c, partitions/core.c formats). */
#include "block.h"
#include "block/queue/request_queue.h"
#include "vfs/block_device/block_device_files.h"
#include "compatibility/linux/linux_uapi.h"
#include "hal/cpu/smp/smp.h"
#include "hal/platform/time/system_timer.h"
#include "hal/platform/serial.h"
#include <stddef.h>

#define SCSI_DISK_MAJOR          8      /* sd: 16 minors per disk, partitions 1-15 */
#define SCSI_DISK_MINORS         16
#define BLOCK_EXTENDED_MAJOR     259    /* Linux BLOCK_EXT_MAJOR: dynamic numbers for everything else */
#define LINUX_SECTOR_SIZE        512    /* size and start count 512-byte sectors whatever the device's sector size */
#define MILLISECONDS_PER_SECOND  1000
#define CPU_LIST_LENGTH          256

static uint32_t next_extended_minor;

static block_device_t *block_device_of(const void *object) {
    return (block_device_t *)((char *)object - offsetof(block_device_t, device));
}

static int decimal_line(text_t *text, uint64_t value) {
    text_append_decimal(text, value);
    text_append(text, "\n");
    return 0;
}

static uint64_t linux_sectors(const block_device_t *device, uint64_t sectors) {
    return sectors * (device->sector_size / LINUX_SECTOR_SIZE);
}

static int size_show(void *object, text_t *text) {
    const block_device_t *device = block_device_of(object);
    return decimal_line(text, linux_sectors(device, device->sector_count));
}

static int read_only_show(void *object, text_t *text) { return decimal_line(text, block_device_of(object)->read_only); }
static int removable_show(void *object, text_t *text) { return decimal_line(text, block_device_of(object)->removable); }

static int model_show(void *object, text_t *text) {
    text_append(text, block_device_of(object)->model);
    text_append(text, "\n");
    return 0;
}
static int partition_show(void *object, text_t *text) { return decimal_line(text, block_device_of(object)->partition_number); }

static int start_show(void *object, text_t *text) {
    const block_device_t *device = block_device_of(object);
    return decimal_line(text, linux_sectors(device, device->parent_first_sector));
}

static void block_uevent(const device_t *device, text_t *environment) {
    const block_device_t *block = block_device_of(device);
    if (!block->partition_number) return;
    text_append(environment, "PARTN=");
    text_append_decimal(environment, block->partition_number);
    text_append(environment, "\n");
}

static const device_attribute_t size_attribute = { "size", SYSFS_READ_ONLY, size_show, NULL };
static const device_attribute_t read_only_attribute = { "ro", SYSFS_READ_ONLY, read_only_show, NULL };
static const device_attribute_t removable_attribute = { "removable", SYSFS_READ_ONLY, removable_show, NULL };
static const device_attribute_t model_attribute = { "model", SYSFS_READ_ONLY, model_show, NULL };
static const device_attribute_t partition_attribute = { "partition", SYSFS_READ_ONLY, partition_show, NULL };
static const device_attribute_t start_attribute = { "start", SYSFS_READ_ONLY, start_show, NULL };
static const device_attribute_t *const disk_attributes[] = {
    &size_attribute, &read_only_attribute, &removable_attribute, &model_attribute, NULL,
};
static const device_attribute_t *const partition_attributes[] = {
    &size_attribute, &read_only_attribute, &partition_attribute, &start_attribute, NULL,
};

static const device_class_t block_class = { .name = "block", .block_devices = 1, .uevent = block_uevent };

/* sd disks keep Linux's fixed numbers (8:0 sda, 8:16 sdb...); the rest are numbered from 259:0 in order. */
static uint32_t device_number_for(const block_device_t *device) {
    const block_device_t *disk = device->parent ? device->parent : device;
    if (disk->name[0] == 's' && disk->name[1] == 'd' && disk->name[2] >= 'a' && disk->name[2] <= 'z' && !disk->name[3] &&
        device->partition_number < SCSI_DISK_MINORS)
        return vfs_device_encode(SCSI_DISK_MAJOR, (uint32_t)(disk->name[2] - 'a') * SCSI_DISK_MINORS + device->partition_number);
    return vfs_device_encode(BLOCK_EXTENDED_MAJOR, next_extended_minor++);
}

/* queue/io_timeout and io-timeout-fail take the block_device_t itself as their object. */
static int io_timeout_show(void *object, text_t *text) {
    const block_device_t *disk = object;
    return decimal_line(text, (uint64_t)disk->queue->timeout_ticks * MILLISECONDS_PER_SECOND / SYSTEM_TIMER_TICKS_PER_SECOND);
}

/* Linux io_timeout_store: milliseconds, 0 is rejected. */
static int io_timeout_store(void *object, const char *buffer, uint64_t length) {
    block_device_t *disk = object;
    uint64_t milliseconds;
    if (!text_parse_decimal(buffer, length, &milliseconds) || !milliseconds || milliseconds > UINT32_MAX) return -EINVAL;
    uint64_t ticks = milliseconds * SYSTEM_TIMER_TICKS_PER_SECOND / MILLISECONDS_PER_SECOND;
    disk->queue->timeout_ticks = ticks ? (uint32_t)ticks : 1;
    return 0;
}

static int injected_timeouts_show(void *object, text_t *text) { return decimal_line(text, ((block_device_t *)object)->queue->injected_timeouts); }

/* The count of read and write commands the driver drops (Linux takes 0 or 1 here and a fault_attr in debugfs). */
static int injected_timeouts_store(void *object, const char *buffer, uint64_t length) {
    block_device_t *disk = object;
    uint64_t count;
    if (!disk->timeout) return -EOPNOTSUPP;
    if (!text_parse_decimal(buffer, length, &count) || count > UINT32_MAX) return -EINVAL;
    __atomic_store_n(&disk->queue->injected_timeouts, (uint32_t)count, __ATOMIC_RELEASE);
    return 0;
}

static const sysfs_attribute_t io_timeout_attribute = { "io_timeout", SYSFS_READ_WRITE, io_timeout_show, io_timeout_store };
static const sysfs_attribute_t injected_timeouts_attribute = { "io-timeout-fail", SYSFS_READ_WRITE, injected_timeouts_show, injected_timeouts_store };

/* "0, 4": the online CPUs that submit on this hardware queue (block_request_t.hardware_queue). */
static void cpu_list_of_queue(text_t *text, uint32_t queue_index, uint32_t queue_count) {
    uint64_t online = sched_online_cpu_mask();
    int first = 1;
    for (uint32_t cpu = 0; cpu < SMP_MAXIMUM_CPUS; cpu++) {
        if (!(online & (1ULL << cpu)) || cpu % queue_count != queue_index) continue;
        if (!first) text_append(text, ", ");
        text_append_decimal(text, cpu);
        first = 0;
    }
}

/* Linux /sys/block/<disk>/mq/<n>/{cpu_list,nr_tags} and queue/{nr_requests,io_timeout}: fixed values written once, io_timeout live. */
static void disk_queue_files_add(block_device_t *disk) {
    vnode_t *directory = disk->device.sysfs_directory;
    vnode_t *queue_directory = sysfs_directory_create(directory, "queue");
    vnode_t *hardware_directory = sysfs_directory_create(directory, "mq");
    uint32_t queue_count = disk->hardware_queue_count ? disk->hardware_queue_count : 1;
    if (!queue_directory || !hardware_directory ||
        !sysfs_number_file_add(queue_directory, "nr_requests", disk->queue->depth) ||
        !sysfs_attribute_add(queue_directory, &io_timeout_attribute, disk, &disk->device.bindings) ||
        !sysfs_attribute_add(directory, &injected_timeouts_attribute, disk, &disk->device.bindings)) {
        serial_puts("[block] queue attributes not created\n");
        return;
    }
    for (uint32_t queue_index = 0; queue_index < queue_count; queue_index++) {
        char name[DEVICE_NAME_LENGTH], cpus[CPU_LIST_LENGTH];
        text_t name_text = TEXT_INITIALIZER(name), cpu_text = TEXT_INITIALIZER(cpus);
        text_append_decimal(&name_text, queue_index);
        cpu_list_of_queue(&cpu_text, queue_index, queue_count);
        vnode_t *queue_files = sysfs_directory_create(hardware_directory, name);
        if (!queue_files || !sysfs_text_file_add(queue_files, "cpu_list", cpus) || !sysfs_number_file_add(queue_files, "nr_tags", disk->queue->depth))
            serial_puts("[block] hardware queue attributes not created\n");
    }
}

void block_device_model_add(block_device_t *device) {
    device_t *model = &device->device;
    text_t name = TEXT_INITIALIZER(model->name);
    text_append(&name, device->name);
    model->parent = device->parent ? &device->parent->device : model->parent ? model->parent : device_probing();
    model->class = &block_class;
    model->type_name = device->parent ? "partition" : "disk";
    model->attributes = device->parent ? partition_attributes : disk_attributes;
    model->device_number = device_number_for(device);
    block_device_file_add(device);
    if (!device_add(model)) serial_puts("[block] /sys/class/block entry not created\n");
    if (device->parent) return;
    disk_queue_files_add(device);
    char path[SYSFS_PATH_MAX];
    text_t path_text = TEXT_INITIALIZER(path);
    device_sysfs_path(model, &path_text);
    sysfs_link_add(sysfs_directory("block"), "/sys/block", device->name, path);
}

void block_device_model_remove(block_device_t *device) {
    block_device_file_remove(device);
    if (!device->parent) sysfs_remove(sysfs_directory("block"), device->name);
    device_remove(&device->device);
}
