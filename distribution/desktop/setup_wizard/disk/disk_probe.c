/* distribution/desktop/setup_wizard/disk/disk_probe.c — file system signatures, labels and usage, like libblkid, plus the systems on mounted volumes. */
#include "disk.h"
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/statfs.h>
#include <unistd.h>

#define PROBE_BYTES             4096
#define EXT4_SUPERBLOCK         1024
#define EXT4_MAGIC_OFFSET       (EXT4_SUPERBLOCK + 0x38)
#define EXT4_MAGIC              0xEF53
#define EXT4_BLOCKS_LOW         (EXT4_SUPERBLOCK + 0x04)
#define EXT4_FREE_LOW           (EXT4_SUPERBLOCK + 0x0C)
#define EXT4_LOG_BLOCK_SIZE     (EXT4_SUPERBLOCK + 0x18)
#define EXT4_INCOMPATIBLE       (EXT4_SUPERBLOCK + 0x60)
#define EXT4_LABEL              (EXT4_SUPERBLOCK + 0x78)
#define EXT4_LABEL_BYTES        16
#define EXT4_BLOCKS_HIGH        (EXT4_SUPERBLOCK + 0x150)
#define EXT4_FREE_HIGH          (EXT4_SUPERBLOCK + 0x158)
#define EXT4_FEATURE_64BIT      0x80
#define EXT4_BLOCK_SIZE_BASE    1024
#define OEM_NAME_OFFSET         3
#define FAT32_TYPE_OFFSET       82
#define FAT16_TYPE_OFFSET       54
#define FAT32_LABEL_OFFSET      71
#define FAT16_LABEL_OFFSET      43
#define FAT_LABEL_BYTES         11
#define SWAP_SIGNATURE_OFFSET   4086
#define NTFS_SECTOR_SIZE        11
#define NTFS_CLUSTER_SECTORS    13
#define NTFS_MFT_CLUSTER        48
#define NTFS_RECORD_CLUSTERS    64
#define NTFS_VOLUME_RECORD      3
#define NTFS_RECORD_BYTES_MAXIMUM 4096
#define NTFS_FIXUP_OFFSET       4
#define NTFS_FIXUP_COUNT        6
#define NTFS_FIRST_ATTRIBUTE    20
#define NTFS_FIXUP_STRIDE       512
#define NTFS_ATTRIBUTE_END      0xFFFFFFFFu
#define NTFS_VOLUME_NAME        0x60
#define NTFS_VALUE_LENGTH       16
#define NTFS_VALUE_OFFSET       20
#define EXFAT_SECTOR_SHIFT      108
#define EXFAT_CLUSTER_SHIFT     109
#define EXFAT_HEAP_OFFSET       88
#define EXFAT_ROOT_CLUSTER      96
#define EXFAT_ENTRY_BYTES       32
#define EXFAT_LABEL_ENTRY       0x83
#define EXFAT_END_OF_DIRECTORY  0x00
#define EXFAT_LABEL_CHARACTERS  11
#define EXFAT_FIRST_CLUSTER     2
#define EXFAT_SCAN_BYTES        4096
#define MOUNT_DIRECTORY         "/mnt/"
#define PATH_CAPACITY           256
#define ROOT_CAPACITY           64              /* "/mnt/" and a device name */
#define LINE_CAPACITY           256
#define UTF8_TWO_BYTES          0x80
#define UTF8_THREE_BYTES        0x800
#define WINDOWS_KERNEL          "/Windows/System32/ntoskrnl.exe"
#define OS_RELEASE              "/etc/os-release"

static uint16_t load16(const uint8_t *bytes) { return (uint16_t)(bytes[0] | bytes[1] << 8); }
static uint32_t load32(const uint8_t *bytes) { return (uint32_t)load16(bytes) | (uint32_t)load16(bytes + 2) << 16; }

static int read_at(int descriptor, uint64_t offset, void *buffer, size_t length) {
    return pread(descriptor, buffer, length, (off_t)offset) == (ssize_t)length ? 0 : -1;
}

/* Copies a space-padded on-disk label, without the padding. */
static void label_copy(char *label, const uint8_t *field, size_t length) {
    while (length > 0 && (field[length - 1] == ' ' || field[length - 1] == '\0')) length--;
    if (length >= SETUP_PARTITION_TEXT_CAPACITY) length = SETUP_PARTITION_TEXT_CAPACITY - 1;
    memcpy(label, field, length);
    label[length] = '\0';
}

/* UTF-16LE (no surrogates: labels are short and Latin) to UTF-8. */
static void utf16_copy(char *label, const uint8_t *field, size_t characters) {
    size_t length = 0;
    for (size_t index = 0; index < characters; index++) {
        unsigned code = load16(field + 2 * index);
        if (code == 0 || length + 4 >= SETUP_PARTITION_TEXT_CAPACITY) break;
        if (code < UTF8_TWO_BYTES) label[length++] = (char)code;
        else if (code < UTF8_THREE_BYTES) { label[length++] = (char)(0xC0 | code >> 6); label[length++] = (char)(0x80 | (code & 0x3F)); }
        else { label[length++] = (char)(0xE0 | code >> 12); label[length++] = (char)(0x80 | ((code >> 6) & 0x3F)); label[length++] = (char)(0x80 | (code & 0x3F)); }
    }
    label[length] = '\0';
}

static void ext4_read(const uint8_t *block, setup_partition_t *partition) {
    uint64_t blocks = load32(block + EXT4_BLOCKS_LOW), free_blocks = load32(block + EXT4_FREE_LOW);
    if (load32(block + EXT4_INCOMPATIBLE) & EXT4_FEATURE_64BIT) {
        blocks |= (uint64_t)load32(block + EXT4_BLOCKS_HIGH) << 32;
        free_blocks |= (uint64_t)load32(block + EXT4_FREE_HIGH) << 32;
    }
    uint64_t block_size = (uint64_t)EXT4_BLOCK_SIZE_BASE << load32(block + EXT4_LOG_BLOCK_SIZE);
    partition->used = free_blocks <= blocks ? (blocks - free_blocks) * block_size / SETUP_MEBIBYTE : 0;
    label_copy(partition->label, block + EXT4_LABEL, EXT4_LABEL_BYTES);
}

/* The volume name is the $VOLUME_NAME attribute of MFT record 3 ($Volume). */
static void ntfs_label(int descriptor, uint64_t offset, const uint8_t *boot, setup_partition_t *partition) {
    static uint8_t record[NTFS_RECORD_BYTES_MAXIMUM];
    uint64_t cluster = (uint64_t)load16(boot + NTFS_SECTOR_SIZE) * boot[NTFS_CLUSTER_SECTORS];
    int8_t clusters_per_record = (int8_t)boot[NTFS_RECORD_CLUSTERS];
    uint64_t record_bytes = clusters_per_record < 0 ? 1ull << -clusters_per_record : (uint64_t)clusters_per_record * cluster;
    uint64_t mft = offset + (uint64_t)load32(boot + NTFS_MFT_CLUSTER) * cluster;
    if (!cluster || record_bytes > sizeof(record) || read_at(descriptor, mft + NTFS_VOLUME_RECORD * record_bytes, record, record_bytes) < 0) return;
    uint16_t fixup = load16(record + NTFS_FIXUP_OFFSET), fixups = load16(record + NTFS_FIXUP_COUNT);
    for (uint16_t index = 1; index < fixups && fixup + 2u * index + 1 < record_bytes && index * NTFS_FIXUP_STRIDE <= record_bytes; index++)
        memcpy(record + index * NTFS_FIXUP_STRIDE - 2, record + fixup + 2 * index, 2);
    for (uint32_t at = load16(record + NTFS_FIRST_ATTRIBUTE); at + NTFS_VALUE_OFFSET + 2 <= record_bytes;) {
        uint32_t type = load32(record + at), length = load32(record + at + 4);
        if (type == NTFS_ATTRIBUTE_END || length == 0) return;
        uint32_t value_length = load32(record + at + NTFS_VALUE_LENGTH), value = load16(record + at + NTFS_VALUE_OFFSET);
        if (type == NTFS_VOLUME_NAME && at + value + value_length <= record_bytes) { utf16_copy(partition->label, record + at + value, value_length / 2); return; }
        at += length;
    }
}

/* The volume label entry (0x83) in the first cluster of the root directory. */
static void exfat_label(int descriptor, uint64_t offset, const uint8_t *boot, setup_partition_t *partition) {
    uint8_t entries[EXFAT_SCAN_BYTES];
    uint64_t sector = 1ull << boot[EXFAT_SECTOR_SHIFT], cluster = sector << boot[EXFAT_CLUSTER_SHIFT];
    uint64_t root = offset + load32(boot + EXFAT_HEAP_OFFSET) * sector + (load32(boot + EXFAT_ROOT_CLUSTER) - EXFAT_FIRST_CLUSTER) * cluster;
    size_t bytes = cluster < sizeof(entries) ? (size_t)cluster : sizeof(entries);
    if (read_at(descriptor, root, entries, bytes) < 0) return;
    for (size_t at = 0; at + EXFAT_ENTRY_BYTES <= bytes && entries[at] != EXFAT_END_OF_DIRECTORY; at += EXFAT_ENTRY_BYTES)
        if (entries[at] == EXFAT_LABEL_ENTRY) {
            size_t characters = entries[at + 1] < EXFAT_LABEL_CHARACTERS ? entries[at + 1] : EXFAT_LABEL_CHARACTERS;
            utf16_copy(partition->label, entries + at + 2, characters);
            return;
        }
}

static void fat_label(const uint8_t *boot, int offset, setup_partition_t *partition) {
    label_copy(partition->label, boot + offset, FAT_LABEL_BYTES);
    if (strcmp(partition->label, "NO NAME") == 0) partition->label[0] = '\0';
}

setup_filesystem_t setup_filesystem_probe(int descriptor, uint64_t offset, setup_partition_t *partition) {
    uint8_t block[PROBE_BYTES];
    if (read_at(descriptor, offset, block, sizeof(block)) < 0) return SETUP_FILESYSTEM_NONE;
    if (load16(block + EXT4_MAGIC_OFFSET) == EXT4_MAGIC) { ext4_read(block, partition); return SETUP_FILESYSTEM_EXT4; }
    if (memcmp(block + OEM_NAME_OFFSET, "NTFS    ", 8) == 0) { ntfs_label(descriptor, offset, block, partition); return SETUP_FILESYSTEM_NTFS; }
    if (memcmp(block + OEM_NAME_OFFSET, "EXFAT   ", 8) == 0) { exfat_label(descriptor, offset, block, partition); return SETUP_FILESYSTEM_EXFAT; }
    if (memcmp(block + FAT32_TYPE_OFFSET, "FAT32   ", 8) == 0) { fat_label(block, FAT32_LABEL_OFFSET, partition); return SETUP_FILESYSTEM_FAT32; }
    if (memcmp(block + FAT16_TYPE_OFFSET, "FAT1", 4) == 0) { fat_label(block, FAT16_LABEL_OFFSET, partition); return SETUP_FILESYSTEM_FAT; }
    if (memcmp(block + SWAP_SIGNATURE_OFFSET, "SWAPSPACE2", 10) == 0) return SETUP_FILESYSTEM_SWAP;
    return SETUP_FILESYSTEM_NONE;
}

/* PRETTY_NAME="Ubuntu 24.04 LTS" from os-release, without the quotes. */
static int os_release_name(const char *path, char *system, size_t capacity) {
    FILE *file = fopen(path, "r");
    if (!file) return 0;
    char line[LINE_CAPACITY];
    int found = 0;
    while (!found && fgets(line, sizeof(line), file)) {
        if (strncmp(line, "PRETTY_NAME=", strlen("PRETTY_NAME=")) != 0) continue;
        char *value = line + strlen("PRETTY_NAME=");
        value[strcspn(value, "\r\n")] = '\0';
        size_t length = strlen(value);
        if (length >= 2 && value[0] == '"' && value[length - 1] == '"') { value[length - 1] = '\0'; value++; }
        snprintf(system, capacity, "%s", value);
        found = 1;
    }
    fclose(file);
    return found;
}

void setup_partition_inspect(setup_partition_t *partition, char *system, size_t capacity) {
    char root[ROOT_CAPACITY], path[PATH_CAPACITY];
    snprintf(root, sizeof(root), MOUNT_DIRECTORY "%s", partition->device);
    struct statfs usage;
    if (!partition->used && statfs(root, &usage) == 0 && usage.f_blocks >= usage.f_bfree)
        partition->used = (uint64_t)(usage.f_blocks - usage.f_bfree) * (uint64_t)usage.f_bsize / SETUP_MEBIBYTE;
    struct stat status;
    snprintf(path, sizeof(path), "%s" WINDOWS_KERNEL, root);
    if (stat(path, &status) == 0) { snprintf(system, capacity, "Windows"); return; }
    snprintf(path, sizeof(path), "%s" OS_RELEASE, root);
    if (!os_release_name(path, system, capacity)) system[0] = '\0';
}
