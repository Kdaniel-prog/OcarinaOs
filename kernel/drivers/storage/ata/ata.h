/* kernel/drivers/storage/ata/ata.h — ATA command set shared by the legacy PIO driver and AHCI, plus the PIO driver entry point. */
#pragma once
#include <stdint.h>

#define ATA_COMMAND_READ_SECTORS   0x20
#define ATA_COMMAND_WRITE_SECTORS  0x30
#define ATA_COMMAND_READ_DMA_EXT   0x25
#define ATA_COMMAND_WRITE_DMA_EXT  0x35
#define ATA_COMMAND_IDENTIFY       0xEC
#define ATA_COMMAND_FLUSH_CACHE    0xE7
#define ATA_COMMAND_DATA_SET_MANAGEMENT 0x06
#define ATA_FEATURE_TRIM           0x01
#define ATA_COMMAND_FLUSH_CACHE_EXT 0xEA
#define ATA_COMMAND_READ_FPDMA_QUEUED  0x60
#define ATA_COMMAND_WRITE_FPDMA_QUEUED 0x61
#define ATA_COMMAND_READ_LOG_EXT   0x2F
#define ATA_COMMAND_SMART          0xB0
#define ATA_LOG_NCQ_COMMAND_ERROR  0x10
#define ATA_ERROR_UNCORRECTABLE    0x40   /* error register UNC: the medium cannot return the data */

#define ATA_SECTOR_SIZE            512
#define ATA_IDENTIFY_WORDS         256
#define ATA_MODEL_LENGTH           40
#define ATA_SERIAL_LENGTH          20

typedef struct {
    char     model[ATA_MODEL_LENGTH + 1];
    char     serial[ATA_SERIAL_LENGTH + 1];
    uint64_t sector_count;          /* LBA48 count when supported, else the LBA28 count */
    uint32_t sector_size;
    int      trim_supported;        /* IDENTIFY word 169 bit 0: DATA SET MANAGEMENT with TRIM */
    uint32_t ncq_depth;             /* NCQ queue depth (word 75), 0 without NCQ (word 76 bit 8) */
} ata_identity_t;

void ata_identify_parse(const uint16_t *identify_words, ata_identity_t *identity);

/* Probes the primary IDE channel and registers each ATA disk as a block device. */
void ata_initialize(void);
