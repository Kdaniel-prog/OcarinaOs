/* distribution/userspace/installer/fat32.c — FAT32 volume creation: boot sector and backup, FSInfo, two FATs and an empty root directory. */
#include "fat32.h"
#include "runtime.h"
#include "system.h"
#include "byte_order.h"

#define CLUSTER_BYTES              4096
#define SECTOR_BYTES_MAXIMUM       4096
#define RESERVED_SECTORS           32
#define FAT_COUNT                  2
#define FAT_ENTRY_BYTES            4
#define MINIMUM_CLUSTERS           65525   /* fewer clusters make a FAT16 volume by definition */
#define BACKUP_BOOT_SECTOR         6
#define FSINFO_SECTOR              1
#define BACKUP_FSINFO_SECTOR       7
#define ROOT_CLUSTER               2
#define FIRST_FREE_CLUSTER         3
#define MEDIA_FIXED_DISK           0xF8
#define SECTORS_PER_TRACK          63
#define HEAD_COUNT                 255
#define DRIVE_NUMBER_FIRST_DISK    0x80
#define EXTENDED_BOOT_SIGNATURE    0x29
#define LABEL_LENGTH               11
#define FAT_END_OF_CHAIN           0x0FFFFFFFu   /* also carries the clean-shutdown bit of FAT[1] */
#define FAT_MEDIA_ENTRY            0x0FFFFFF8u
#define FSINFO_LEAD_SIGNATURE      0x41615252u
#define FSINFO_STRUCTURE_SIGNATURE 0x61417272u
#define FSINFO_TRAIL_SIGNATURE     0xAA550000u
#define BOOT_SIGNATURE_OFFSET      510
#define ATTRIBUTE_VOLUME_LABEL     0x08

typedef struct {
    uint32_t sector_size;
    uint32_t sectors_per_cluster;
    uint32_t total_sectors;
    uint32_t fat_sectors;
    uint32_t cluster_count;
} fat32_geometry_t;

static uint8_t sector_buffer[SECTOR_BYTES_MAXIMUM];


static int geometry_plan(const block_file_t *partition, fat32_geometry_t *geometry) {
    uint64_t sectors = partition->byte_count / partition->sector_size;
    if (sectors > 0xFFFFFFFFull || partition->sector_size > SECTOR_BYTES_MAXIMUM) return -1;
    geometry->sector_size = partition->sector_size;
    geometry->sectors_per_cluster = CLUSTER_BYTES > partition->sector_size ? CLUSTER_BYTES / partition->sector_size : 1;
    geometry->total_sectors = (uint32_t)sectors;
    uint64_t clusters_estimate = (sectors - RESERVED_SECTORS) / geometry->sectors_per_cluster;
    uint64_t fat_bytes = (clusters_estimate + 2) * FAT_ENTRY_BYTES;
    geometry->fat_sectors = (uint32_t)((fat_bytes + partition->sector_size - 1) / partition->sector_size);
    geometry->cluster_count = (uint32_t)((sectors - RESERVED_SECTORS - (uint64_t)FAT_COUNT * geometry->fat_sectors) / geometry->sectors_per_cluster);
    return geometry->cluster_count >= MINIMUM_CLUSTERS ? 0 : -1;
}

static void label_store(uint8_t *field, const char *label) {
    int index = 0;
    for (; index < LABEL_LENGTH && label[index]; index++) field[index] = (uint8_t)label[index];
    for (; index < LABEL_LENGTH; index++) field[index] = ' ';
}

static void boot_sector_build(const fat32_geometry_t *geometry, uint32_t hidden_sectors, const char *label) {
    uint8_t *sector = sector_buffer;
    memset(sector, 0, geometry->sector_size);
    sector[0] = 0xEB; sector[1] = 0x58; sector[2] = 0x90;
    memcpy(sector + 3, "OCARINA ", 8);
    store_little_endian16(sector + 11, (uint16_t)geometry->sector_size);
    sector[13] = (uint8_t)geometry->sectors_per_cluster;
    store_little_endian16(sector + 14, RESERVED_SECTORS);
    sector[16] = FAT_COUNT;
    sector[21] = MEDIA_FIXED_DISK;
    store_little_endian16(sector + 24, SECTORS_PER_TRACK);
    store_little_endian16(sector + 26, HEAD_COUNT);
    store_little_endian32(sector + 28, hidden_sectors);
    store_little_endian32(sector + 32, geometry->total_sectors);
    store_little_endian32(sector + 36, geometry->fat_sectors);
    store_little_endian32(sector + 44, ROOT_CLUSTER);
    store_little_endian16(sector + 48, FSINFO_SECTOR);
    store_little_endian16(sector + 50, BACKUP_BOOT_SECTOR);
    sector[64] = DRIVE_NUMBER_FIRST_DISK;
    sector[66] = EXTENDED_BOOT_SIGNATURE;
    uint32_t volume_id = 0;
    system_getrandom(&volume_id, sizeof(volume_id));
    store_little_endian32(sector + 67, volume_id);
    label_store(sector + 71, label);
    memcpy(sector + 82, "FAT32   ", 8);
    sector[BOOT_SIGNATURE_OFFSET] = 0x55;
    sector[BOOT_SIGNATURE_OFFSET + 1] = 0xAA;
}

static void fsinfo_build(const fat32_geometry_t *geometry) {
    uint8_t *sector = sector_buffer;
    memset(sector, 0, geometry->sector_size);
    store_little_endian32(sector, FSINFO_LEAD_SIGNATURE);
    store_little_endian32(sector + 484, FSINFO_STRUCTURE_SIGNATURE);
    store_little_endian32(sector + 488, geometry->cluster_count - 1);   /* the root directory uses one */
    store_little_endian32(sector + 492, FIRST_FREE_CLUSTER);
    store_little_endian32(sector + 508, FSINFO_TRAIL_SIGNATURE);
}

static int sector_write(const block_file_t *partition, uint32_t sector_number) {
    return block_file_write(partition, (uint64_t)sector_number * partition->sector_size, sector_buffer, partition->sector_size);
}

static int reserved_area_write(const block_file_t *partition, const fat32_geometry_t *geometry, uint32_t hidden_sectors, const char *label) {
    if (block_file_zero(partition, 0, (uint64_t)RESERVED_SECTORS * geometry->sector_size) < 0) return -1;
    boot_sector_build(geometry, hidden_sectors, label);
    if (sector_write(partition, 0) < 0 || sector_write(partition, BACKUP_BOOT_SECTOR) < 0) return -1;
    fsinfo_build(geometry);
    return sector_write(partition, FSINFO_SECTOR) < 0 || sector_write(partition, BACKUP_FSINFO_SECTOR) < 0 ? -1 : 0;
}

static int fats_write(const block_file_t *partition, const fat32_geometry_t *geometry) {
    for (uint32_t copy = 0; copy < FAT_COUNT; copy++) {
        uint32_t first = RESERVED_SECTORS + copy * geometry->fat_sectors;
        if (block_file_zero(partition, (uint64_t)first * geometry->sector_size, (uint64_t)geometry->fat_sectors * geometry->sector_size) < 0) return -1;
        memset(sector_buffer, 0, geometry->sector_size);
        store_little_endian32(sector_buffer, FAT_MEDIA_ENTRY);
        store_little_endian32(sector_buffer + FAT_ENTRY_BYTES, FAT_END_OF_CHAIN);
        store_little_endian32(sector_buffer + 2 * FAT_ENTRY_BYTES, FAT_END_OF_CHAIN);   /* the root directory's only cluster */
        if (sector_write(partition, first) < 0) return -1;
    }
    return 0;
}

/* An empty root directory holding only the volume label entry, so the boot sector label and the directory agree. */
static int root_directory_write(const block_file_t *partition, const fat32_geometry_t *geometry, const char *label) {
    uint64_t offset = ((uint64_t)RESERVED_SECTORS + (uint64_t)FAT_COUNT * geometry->fat_sectors) * geometry->sector_size;
    if (block_file_zero(partition, offset, (uint64_t)geometry->sectors_per_cluster * geometry->sector_size) < 0) return -1;
    memset(sector_buffer, 0, geometry->sector_size);
    label_store(sector_buffer, label);
    sector_buffer[LABEL_LENGTH] = ATTRIBUTE_VOLUME_LABEL;
    return block_file_write(partition, offset, sector_buffer, geometry->sector_size);
}

int fat32_format(const block_file_t *partition, uint32_t hidden_sectors, const char *label) {
    fat32_geometry_t geometry;
    if (geometry_plan(partition, &geometry) < 0) return -1;
    if (reserved_area_write(partition, &geometry, hidden_sectors, label) < 0 || fats_write(partition, &geometry) < 0) return -1;
    if (root_directory_write(partition, &geometry, label) < 0) return -1;
    return block_file_flush(partition);
}
