/* distribution/desktop/setup_wizard/disk/disk_text.c — how the Disk and Summary pages name sizes, buses, file systems and disk contents. */
#include "disk.h"
#include <stdio.h>

#define BINARY_UNIT      1024ull
#define ONE_DECIMAL      10ull       /* below ten units a size keeps one decimal: "1.5 GB", "12 GB" */

void setup_disk_size_text(uint64_t bytes, char *text, size_t capacity) {
    setup_size_format(bytes, text, capacity);
}

void setup_partition_size_text(uint64_t mebibytes, char *text, size_t capacity) {
    if (mebibytes < BINARY_UNIT) { snprintf(text, capacity, "%llu MB", (unsigned long long)mebibytes); return; }
    const char *unit = "GB";
    uint64_t divisor = BINARY_UNIT;
    if (mebibytes >= BINARY_UNIT * BINARY_UNIT) { unit = "TB"; divisor *= BINARY_UNIT; }
    uint64_t tenths = (mebibytes * ONE_DECIMAL + divisor / 2) / divisor;
    if (tenths < ONE_DECIMAL * ONE_DECIMAL && tenths % ONE_DECIMAL != 0)
        snprintf(text, capacity, "%llu.%llu %s", (unsigned long long)(tenths / ONE_DECIMAL), (unsigned long long)(tenths % ONE_DECIMAL), unit);
    else snprintf(text, capacity, "%llu %s", (unsigned long long)((tenths + ONE_DECIMAL / 2) / ONE_DECIMAL), unit);
}

const char *setup_bus_name(setup_bus_t bus) {
    static const char *const names[] = { [SETUP_BUS_NVME] = "NVMe", [SETUP_BUS_SATA] = "SATA", [SETUP_BUS_USB] = "USB", [SETUP_BUS_VIRTIO] = "VirtIO" };
    return names[bus];
}

const char *setup_filesystem_name(setup_filesystem_t filesystem) {
    static const char *const names[] = {
        [SETUP_FILESYSTEM_NONE] = "None", [SETUP_FILESYSTEM_EXT4] = "ext4", [SETUP_FILESYSTEM_FAT32] = "FAT32", [SETUP_FILESYSTEM_SWAP] = "swap",
        [SETUP_FILESYSTEM_FAT] = "FAT", [SETUP_FILESYSTEM_EXFAT] = "exFAT", [SETUP_FILESYSTEM_NTFS] = "NTFS", [SETUP_FILESYSTEM_ISO9660] = "ISO 9660",
    };
    return names[filesystem];
}

static uint64_t used_total(const setup_disk_t *disk) {
    uint64_t used = 0;
    for (int index = 0; index < disk->partition_count; index++) used += disk->partitions[index].used;
    return used;
}

void setup_disk_contents(const setup_disk_t *disk, char *text, size_t capacity) {
    char size[SETUP_SIZE_TEXT_CAPACITY];
    if (disk->state == SETUP_DISK_BOOT_MEDIUM) { snprintf(text, capacity, "Setup is running from it"); return; }
    if (disk->state == SETUP_DISK_READ_ONLY) { snprintf(text, capacity, "Read-only, cannot be changed"); return; }
    if (disk->system[0]) {
        setup_partition_size_text(used_total(disk), size, sizeof(size));
        snprintf(text, capacity, "%s · %s used", disk->system, size);
        return;
    }
    const setup_partition_t *main = setup_disk_main_partition(disk);
    if (main && main->label[0]) snprintf(text, capacity, "Data, %s · “%s”", setup_filesystem_name(main->filesystem), main->label);
    else if (main) snprintf(text, capacity, "Data, %s", setup_filesystem_name(main->filesystem));
    else if (disk->whole_filesystem != SETUP_FILESYSTEM_NONE) snprintf(text, capacity, "Data, %s over the whole disk", setup_filesystem_name(disk->whole_filesystem));
    else snprintf(text, capacity, "Empty");
}
