/* kernel/block/block_sysfs.c — block class devices: /sys/class/block, /sys/block, device numbers (block/genhd.c, partitions/core.c formats). */
#include "block.h"
#include "vfs/block_device_files.h"
#include "hal/platform/serial.h"
#include <stddef.h>

#define SCSI_DISK_MAJOR          8      /* sd: 16 minors per disk, partitions 1-15 */
#define SCSI_DISK_MINORS         16
#define BLOCK_EXTENDED_MAJOR     259    /* Linux BLOCK_EXT_MAJOR: dynamic numbers for everything else */
#define LINUX_SECTOR_SIZE        512    /* size and start count 512-byte sectors whatever the device's sector size */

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

static int read_only_show(void *object, text_t *text) { return decimal_line(text, block_device_of(object)->write == NULL); }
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

void block_device_model_add(block_device_t *device) {
    device_t *model = &device->device;
    text_t name = TEXT_INITIALIZER(model->name);
    text_append(&name, device->name);
    model->parent = device->parent ? &device->parent->device : device_probing();
    model->class = &block_class;
    model->type_name = device->parent ? "partition" : "disk";
    model->attributes = device->parent ? partition_attributes : disk_attributes;
    model->device_number = device_number_for(device);
    block_device_file_add(device);
    if (!device_add(model)) serial_puts("[block] /sys/class/block entry not created\n");
    if (device->parent) return;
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
