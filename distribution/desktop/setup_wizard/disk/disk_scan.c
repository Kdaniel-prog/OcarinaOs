/* distribution/desktop/setup_wizard/disk/disk_scan.c — the disks of /sys/block with their partition tables, file systems and systems (docs/desktop/setup-wizard.md#disk-page). */
#include "disk.h"
#include <dirent.h>
#include <fcntl.h>
#include <linux/fs.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <unistd.h>

#define SYSTEM_BLOCK           "/sys/block"
#define PATH_CAPACITY          256
#define LINE_CAPACITY          512
#define LINUX_SECTOR_BYTES     512
#define SECTOR_BYTES_MAXIMUM   4096
#define GPT_SIGNATURE          "EFI PART"
#define GPT_LAST_USABLE        48
#define GPT_ENTRIES            72
#define GPT_ENTRY_COUNT        80
#define GPT_ENTRY_SIZE         84
#define GPT_ENTRY_LIMIT        128
#define GPT_ENTRY_BYTES        128
#define GPT_ENTRY_FIRST        32
#define GPT_ENTRY_LAST         40
#define GPT_ENTRY_NAME         56
#define GPT_NAME_CHARACTERS    36
#define GPT_BACKUP_BYTES       (GPT_ENTRY_LIMIT * GPT_ENTRY_BYTES)
#define GUID_BYTES             16
#define MBR_TABLE              446
#define MBR_ENTRY_BYTES        16
#define MBR_ENTRY_COUNT        4
#define MBR_TYPE               4
#define MBR_START              8
#define MBR_SECTORS            12
#define MBR_SIGNATURE          510
#define MBR_PROTECTIVE         0xEE
#define MBR_ESP                0xEF
#define MBR_EXTENDED           0x05
#define MBR_EXTENDED_LBA       0x0F
#define ISO_DESCRIPTOR         32768
#define ISO_VOLUME_ID          40
#define ISO_VOLUME_ID_BYTES    32
#define LIVE_VOLUME_ID         "OCARINA_LIVE"
#define ASCII_LIMIT            0x80

static const uint8_t esp_type[GUID_BYTES]      = { 0x28, 0x73, 0x2A, 0xC1, 0x1F, 0xF8, 0xD2, 0x11, 0xBA, 0x4B, 0x00, 0xA0, 0xC9, 0x3E, 0xC9, 0x3B };
static const uint8_t reserved_type[GUID_BYTES] = { 0x16, 0xE3, 0xC9, 0xE3, 0x5C, 0x0B, 0xB8, 0x4D, 0x81, 0x7D, 0xF9, 0x2D, 0xF0, 0x02, 0x15, 0xAE };
static const uint8_t recovery_type[GUID_BYTES] = { 0xA4, 0xBB, 0x94, 0xDE, 0xD1, 0x06, 0x40, 0x4D, 0xA1, 0x6A, 0xBF, 0xD5, 0x01, 0x79, 0xD6, 0xAC };

static uint32_t load32(const uint8_t *bytes) { return (uint32_t)bytes[0] | (uint32_t)bytes[1] << 8 | (uint32_t)bytes[2] << 16 | (uint32_t)bytes[3] << 24; }
static uint64_t load64(const uint8_t *bytes) { return (uint64_t)load32(bytes) | (uint64_t)load32(bytes + 4) << 32; }

/* The first line of a sysfs attribute, without the newline. */
static int attribute_read(const char *disk, const char *name, char *text, size_t capacity) {
    char path[PATH_CAPACITY];
    snprintf(path, sizeof(path), SYSTEM_BLOCK "/%s/%s", disk, name);
    FILE *file = fopen(path, "r");
    if (!file) return -1;
    int found = fgets(text, (int)capacity, file) != NULL;
    fclose(file);
    if (!found) return -1;
    text[strcspn(text, "\n")] = '\0';
    for (size_t length = strlen(text); length > 0 && text[length - 1] == ' '; length--) text[length - 1] = '\0';
    return 0;
}

static uint64_t attribute_number(const char *disk, const char *name) {
    char text[SETUP_DISK_TEXT_CAPACITY];
    return attribute_read(disk, name, text, sizeof(text)) == 0 ? strtoull(text, NULL, 10) : 0;
}

/* USB disks sit below a USB controller in the device tree; /sys/block/<disk> links there. */
static setup_bus_t bus_of(const char *name, int removable) {
    if (strncmp(name, "nvme", 4) == 0) return SETUP_BUS_NVME;
    if (strncmp(name, "vd", 2) == 0) return SETUP_BUS_VIRTIO;
    char path[PATH_CAPACITY], target[PATH_CAPACITY];
    snprintf(path, sizeof(path), SYSTEM_BLOCK "/%s", name);
    ssize_t length = readlink(path, target, sizeof(target) - 1);
    if (length > 0) target[length] = '\0';
    return removable || (length > 0 && strstr(target, "usb")) ? SETUP_BUS_USB : SETUP_BUS_SATA;
}

static void partition_device(const setup_disk_t *disk, int number, char *device) {
    char name[SETUP_DISK_NAME_CAPACITY];
    memcpy(name, disk->name, sizeof(name));
    size_t length = strlen(name);
    int digit = length > 0 && name[length - 1] >= '0' && name[length - 1] <= '9';
    snprintf(device, SETUP_DEVICE_CAPACITY, "%s%s%d", name, digit ? "p" : "", number);
}

static setup_partition_kind_t gpt_kind(const uint8_t *type) {
    if (memcmp(type, esp_type, GUID_BYTES) == 0) return SETUP_PARTITION_ESP;
    if (memcmp(type, reserved_type, GUID_BYTES) == 0) return SETUP_PARTITION_MICROSOFT_RESERVED;
    if (memcmp(type, recovery_type, GUID_BYTES) == 0) return SETUP_PARTITION_RECOVERY;
    return SETUP_PARTITION_DATA;
}

static void gpt_name(const uint8_t *field, char *name) {
    size_t length = 0;
    for (int index = 0; index < GPT_NAME_CHARACTERS && field[2 * index]; index++)
        if (field[2 * index] < ASCII_LIMIT && !field[2 * index + 1] && length + 1 < SETUP_PARTITION_TEXT_CAPACITY) name[length++] = (char)field[2 * index];
    name[length] = '\0';
}

static setup_partition_t *partition_add(setup_disk_t *disk, int number, uint64_t first_byte, uint64_t bytes) {
    if (disk->partition_count >= SETUP_PARTITION_LIMIT) return NULL;
    setup_partition_t *partition = &disk->partitions[disk->partition_count++];
    *partition = (setup_partition_t){ .action = SETUP_PARTITION_KEEP, .number = number, .start = first_byte / SETUP_MEBIBYTE,
                                      .size = bytes / SETUP_MEBIBYTE };
    partition_device(disk, number, partition->device);
    return partition;
}

static void gpt_read(setup_disk_t *disk, int descriptor, const uint8_t *header, uint32_t sector) {
    static uint8_t entries[GPT_ENTRY_LIMIT * GPT_ENTRY_BYTES];
    uint32_t count = load32(header + GPT_ENTRY_COUNT), size = load32(header + GPT_ENTRY_SIZE);
    disk->table = SETUP_TABLE_GPT;
    disk->usable_end = (load64(header + GPT_LAST_USABLE) + 1) * sector / SETUP_MEBIBYTE;
    if (count > GPT_ENTRY_LIMIT || size != GPT_ENTRY_BYTES) return;
    if (pread(descriptor, entries, count * size, (off_t)(load64(header + GPT_ENTRIES) * sector)) != (ssize_t)(count * size)) return;
    for (uint32_t index = 0; index < count; index++) {
        const uint8_t *entry = entries + index * size;
        static const uint8_t unused[GUID_BYTES];
        if (memcmp(entry, unused, GUID_BYTES) == 0) continue;
        uint64_t first = load64(entry + GPT_ENTRY_FIRST), last = load64(entry + GPT_ENTRY_LAST);
        setup_partition_t *partition = partition_add(disk, (int)index + 1, first * sector, (last - first + 1) * sector);
        if (!partition) return;
        partition->kind = gpt_kind(entry);
        gpt_name(entry + GPT_ENTRY_NAME, partition->name);
    }
}

/* The four primary entries; logical partitions inside an extended one are shown as that one container. */
static void mbr_read(setup_disk_t *disk, const uint8_t *sector_zero) {
    disk->table = SETUP_TABLE_MBR;
    for (int index = 0; index < MBR_ENTRY_COUNT; index++) {
        const uint8_t *entry = sector_zero + MBR_TABLE + index * MBR_ENTRY_BYTES;
        uint64_t sectors = load32(entry + MBR_SECTORS);
        if (!entry[MBR_TYPE] || !sectors) continue;
        setup_partition_t *partition = partition_add(disk, index + 1, (uint64_t)load32(entry + MBR_START) * LINUX_SECTOR_BYTES, sectors * LINUX_SECTOR_BYTES);
        if (!partition) return;
        uint8_t type = entry[MBR_TYPE];
        partition->kind = type == MBR_ESP ? SETUP_PARTITION_ESP : type == MBR_EXTENDED || type == MBR_EXTENDED_LBA ? SETUP_PARTITION_EXTENDED : SETUP_PARTITION_DATA;
    }
}

static int iso_read(setup_disk_t *disk, int descriptor) {
    uint8_t descriptor_sector[ISO_VOLUME_ID + ISO_VOLUME_ID_BYTES];
    if (pread(descriptor, descriptor_sector, sizeof(descriptor_sector), ISO_DESCRIPTOR) != (ssize_t)sizeof(descriptor_sector)) return 0;
    if (memcmp(descriptor_sector + 1, "CD001", 5) != 0) return 0;
    disk->table = SETUP_TABLE_ISO;
    disk->whole_filesystem = SETUP_FILESYSTEM_ISO9660;
    if (memcmp(descriptor_sector + ISO_VOLUME_ID, LIVE_VOLUME_ID, strlen(LIVE_VOLUME_ID)) == 0) disk->state = SETUP_DISK_BOOT_MEDIUM;
    return 1;
}

static int partition_compare(const void *left, const void *right) {
    uint64_t first = ((const setup_partition_t *)left)->start, second = ((const setup_partition_t *)right)->start;
    return first < second ? -1 : first > second;
}

static void table_read(setup_disk_t *disk, int descriptor) {
    uint8_t sectors[2 * SECTOR_BYTES_MAXIMUM];
    int sector = LINUX_SECTOR_BYTES;
    if (ioctl(descriptor, BLKSSZGET, &sector) < 0 || sector < LINUX_SECTOR_BYTES || sector > SECTOR_BYTES_MAXIMUM) sector = LINUX_SECTOR_BYTES;
    disk->usable_start = 1;
    disk->usable_end = (disk->bytes - GPT_BACKUP_BYTES - (uint64_t)sector) / SETUP_MEBIBYTE;
    if (iso_read(disk, descriptor) || pread(descriptor, sectors, 2 * (size_t)sector, 0) != 2 * sector) return;
    if (memcmp(sectors + sector, GPT_SIGNATURE, 8) == 0) gpt_read(disk, descriptor, sectors + sector, (uint32_t)sector);
    else if (sectors[MBR_SIGNATURE] == 0x55 && sectors[MBR_SIGNATURE + 1] == 0xAA && sectors[MBR_TABLE + MBR_TYPE] != MBR_PROTECTIVE) mbr_read(disk, sectors);
    else disk->whole_filesystem = setup_filesystem_probe(descriptor, 0, &(setup_partition_t){0});
    qsort(disk->partitions, (size_t)disk->partition_count, sizeof(disk->partitions[0]), partition_compare);
}

/* What the user knows a partition as: its system, its role, its label or its GPT name. */
static void partition_name(setup_partition_t *partition, const char *system) {
    static const char *const kinds[] = { [SETUP_PARTITION_ESP] = "EFI system partition", [SETUP_PARTITION_MICROSOFT_RESERVED] = "Microsoft reserved",
                                         [SETUP_PARTITION_RECOVERY] = "Windows recovery", [SETUP_PARTITION_EXTENDED] = "Extended partition" };
    if (strcmp(system, "Windows") == 0) snprintf(partition->name, sizeof(partition->name), "Windows (C:)");
    else if (system[0]) snprintf(partition->name, sizeof(partition->name), "%s", system);
    else if (partition->kind != SETUP_PARTITION_DATA) snprintf(partition->name, sizeof(partition->name), "%s", kinds[partition->kind]);
    else if (partition->label[0]) snprintf(partition->name, sizeof(partition->name), "%s", partition->label);
    else if (!partition->name[0]) snprintf(partition->name, sizeof(partition->name), "Partition %d", partition->number);
}

static void partitions_probe(setup_disk_t *disk, int descriptor) {
    for (int index = 0; index < disk->partition_count; index++) {
        setup_partition_t *partition = &disk->partitions[index];
        char system[SETUP_DISK_TEXT_CAPACITY];
        partition->filesystem = partition->previous_filesystem = setup_filesystem_probe(descriptor, partition->start * SETUP_MEBIBYTE, partition);
        setup_partition_inspect(partition, system, sizeof(system));
        partition_name(partition, system);
        if (system[0] && !disk->system[0]) snprintf(disk->system, sizeof(disk->system), "%s", system);
    }
}

/* The installed system's root disk, or the live medium with the OcarinaOs ISO volume, runs setup. */
static int runs_setup(const char *name) {
    FILE *mounts = fopen("/proc/mounts", "r");
    if (!mounts) return 0;
    char line[LINE_CAPACITY], prefix[PATH_CAPACITY];
    snprintf(prefix, sizeof(prefix), "/dev/%s", name);
    int found = 0;
    while (!found && fgets(line, sizeof(line), mounts))
        found = strncmp(line, prefix, strlen(prefix)) == 0 && strstr(line, " / ") != NULL;
    fclose(mounts);
    return found;
}

static int disk_read(setup_disk_t *disk, const char *name) {
    *disk = (setup_disk_t){0};
    snprintf(disk->name, sizeof(disk->name), "%s", name);
    disk->bytes = attribute_number(name, "size") * LINUX_SECTOR_BYTES;
    if (!disk->bytes) return -1;
    if (attribute_read(name, "model", disk->model, sizeof(disk->model)) < 0 || !disk->model[0]) snprintf(disk->model, sizeof(disk->model), "Disk %s", name);
    disk->bus = bus_of(name, (int)attribute_number(name, "removable"));
    if (attribute_number(name, "ro")) disk->state = SETUP_DISK_READ_ONLY;
    char path[PATH_CAPACITY];
    snprintf(path, sizeof(path), "/dev/%s", name);
    int descriptor = open(path, O_RDONLY | O_CLOEXEC);
    if (descriptor < 0) return -1;
    table_read(disk, descriptor);
    partitions_probe(disk, descriptor);
    close(descriptor);
    if (runs_setup(name)) disk->state = SETUP_DISK_BOOT_MEDIUM;
    if (disk->state == SETUP_DISK_USABLE && disk->bytes / SETUP_MEBIBYTE < SETUP_ROOT_MINIMUM + SETUP_ESP_SIZE + 2) disk->state = SETUP_DISK_TOO_SMALL;
    return 0;
}

static void disk_log(const setup_disk_t *disk) {
    static const char *const states[] = { "", ", setup runs from it", ", too small", ", read-only" };
    static const char *const tables[] = { "no partition table", "GPT", "MBR", "ISO 9660" };
    char size[SETUP_SIZE_TEXT_CAPACITY], contents[SETUP_DISK_TEXT_CAPACITY * 2];
    setup_disk_size_text(disk->bytes, size, sizeof(size));
    setup_disk_contents(disk, contents, sizeof(contents));
    printf("[setup] disk %s: %s, %s, %s, %s, %d partitions, %s%s\n", disk->name, disk->model, size, setup_bus_name(disk->bus),
           tables[disk->table], disk->partition_count, contents, states[disk->state]);
}

static int name_compare(const void *left, const void *right) {
    return strcmp(((const setup_disk_t *)left)->name, ((const setup_disk_t *)right)->name);
}

/* RAM disks, loop devices and compressed swap are not places to install to. */
static int is_virtual(const char *name) {
    return name[0] == '.' || strncmp(name, "loop", 4) == 0 || strncmp(name, "ram", 3) == 0 || strncmp(name, "zram", 4) == 0;
}

int setup_disks_scan(setup_disk_t *disks, int limit) {
    DIR *directory = opendir(SYSTEM_BLOCK);
    if (!directory) return 0;
    int count = 0;
    for (struct dirent *entry; count < limit && (entry = readdir(directory));)
        if (!is_virtual(entry->d_name) && disk_read(&disks[count], entry->d_name) == 0) count++;
    closedir(directory);
    qsort(disks, (size_t)count, sizeof(disks[0]), name_compare);
    for (int index = 0; index < count; index++) disk_log(&disks[index]);
    fflush(stdout);
    return count;
}
