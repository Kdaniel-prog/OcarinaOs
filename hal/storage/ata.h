#pragma once
/*
 * hal/ata.h — OcarinaOs ATA PIO disk driver
 *
 * Detects ATA drives on the primary IDE channel (ports 0x1F0–0x1F7).
 * Reads sectors in PIO mode (28-bit LBA).
 * Used by the partition manager to read MBR/GPT tables.
 */
#include <stdint.h>

/* ── Disk descriptor ─────────────────────────────────────────────────────── */
typedef struct {
    int      present;        /* 1 = drive detected                           */
    uint32_t lba28_sectors;  /* total addressable sectors (LBA28, up to 4 G) */
    uint64_t lba48_sectors;  /* LBA48 total sectors (0 if not supported)     */
    char     model[41];      /* null-terminated model string from IDENTIFY   */
} ata_disk_t;

/* ── API ─────────────────────────────────────────────────────────────────── */

/*
 * ata_init()
 *   Detect primary master/slave ATA drives via IDENTIFY command.
 *   Call once at boot.  Returns number of drives found (0, 1, or 2).
 */
int ata_init(void);

/*
 * ata_disk_count()
 *   Returns the number of detected ATA drives (0–2).
 */
int ata_disk_count(void);

/*
 * ata_get_disk(idx, out)
 *   Copy descriptor of drive `idx` (0=master, 1=slave) into `out`.
 *   Returns 0 on success, -1 if idx out of range.
 */
int ata_get_disk(int idx, ata_disk_t *out);

/*
 * ata_read(drive, lba, count, buf)
 *   Read `count` sectors (each 512 bytes) starting at `lba` from `drive`.
 *   `buf` must point to at least count*512 bytes.
 *   Returns 0 on success, -1 on error.
 */
int ata_read(int drive, uint32_t lba, uint8_t count, void *buf);

/*
 * ata_write(drive, lba, count, buf)
 *   Write `count` sectors (each 512 bytes) to `lba` on `drive`.
 *   `buf` must point to at least count*512 bytes of data to write.
 *   Returns 0 on success, -1 on error.
 *   WARNING: destructive — overwrites existing data on disk.
 */
int ata_write(int drive, uint32_t lba, uint8_t count, const void *buf);
