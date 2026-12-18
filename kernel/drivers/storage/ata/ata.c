/* kernel/drivers/storage/ata/ata.c — legacy ATA PIO driver for the primary IDE channel, 28-bit LBA (see docs/drivers/storage.md). */
#include "ata.h"
#include "block/block.h"
#include "hal/cpu/poll.h"
#include "hal/cpu/port_io.h"
#include "lib/locks/sleep_lock.h"
#include "mm/virtual/vmm.h"
#include "hal/platform/serial.h"
#include <stddef.h>

#define ATA_PORT_DATA            0x1F0
#define ATA_PORT_SECTOR_COUNT    0x1F2
#define ATA_PORT_LBA_LOW         0x1F3
#define ATA_PORT_LBA_MIDDLE      0x1F4
#define ATA_PORT_LBA_HIGH        0x1F5
#define ATA_PORT_DRIVE_SELECT    0x1F6
#define ATA_PORT_STATUS          0x1F7
#define ATA_PORT_COMMAND         0x1F7
#define ATA_PORT_CONTROL         0x3F6

#define ATA_STATUS_BUSY          0x80
#define ATA_STATUS_DATA_REQUEST  0x08
#define ATA_STATUS_ERROR         0x01
#define ATA_STATUS_FLOATING_BUS  0xFF
#define ATA_CONTROL_SOFT_RESET   0x04

#define ATA_SELECT_IDENTIFY      0xA0
#define ATA_SELECT_LBA           0xE0
#define ATA_SELECT_SLAVE         0x10
#define ATA_DRIVES_PER_CHANNEL   2
#define ATA_LBA28_LIMIT          (1u << 28)
#define ATA_PIO_MAXIMUM_SECTORS  255
#define ATA_TIMEOUT_MICROSECONDS 1000000
#define ATA_RESET_TIMEOUT_MILLISECONDS 31000   /* ATA spec: a drive may stay busy up to 31 s after a reset */
#define ATA_FLUSH_TIMEOUT_MILLISECONDS 30000   /* Linux's command timeout: the drive may write back its whole cache */

#define ATA_IDENTIFY_DATA_SET_MANAGEMENT_WORD 169
#define ATA_IDENTIFY_TRIM_SUPPORTED        0x0001
#define ATA_IDENTIFY_SERIAL_FIRST_WORD     10
#define ATA_IDENTIFY_MODEL_FIRST_WORD      27
#define ATA_IDENTIFY_QUEUE_DEPTH_WORD      75
#define ATA_IDENTIFY_QUEUE_DEPTH_MASK      0x1F
#define ATA_IDENTIFY_SATA_CAPABILITIES_WORD 76
#define ATA_IDENTIFY_SATA_NCQ              (1u << 8)
#define ATA_IDENTIFY_LBA28_WORD            60
#define ATA_IDENTIFY_FEATURES_WORD         83
#define ATA_IDENTIFY_FEATURE_LBA48         (1u << 10)
#define ATA_IDENTIFY_LBA48_WORD            100
#define ATA_IDENTIFY_SECTOR_FORMAT_WORD    106
#define ATA_IDENTIFY_SECTOR_FORMAT_VALID   0x4000
#define ATA_IDENTIFY_SECTOR_FORMAT_MASK    0xC000
#define ATA_IDENTIFY_LONG_LOGICAL_SECTOR   (1u << 12)
#define ATA_IDENTIFY_LOGICAL_SIZE_WORD     117

typedef struct {
    uint8_t select_bits;            /* ATA_SELECT_SLAVE for the second drive, 0 for the first */
} ata_drive_t;

static ata_drive_t ata_drives[ATA_DRIVES_PER_CHANNEL];

/* IDENTIFY strings hold two characters per word, high byte first, padded with spaces. */
static void ata_identify_string(const uint16_t *identify_words, int first_word, int length, char *text) {
    for (int character_pair = 0; character_pair < length / 2; character_pair++) {
        uint16_t word = identify_words[first_word + character_pair];
        text[character_pair * 2] = (char)(word >> 8);
        text[character_pair * 2 + 1] = (char)word;
    }
    text[length] = '\0';
    for (int index = length - 1; index >= 0 && text[index] == ' '; index--) text[index] = '\0';
}

void ata_identify_parse(const uint16_t *identify_words, ata_identity_t *identity) {
    ata_identify_string(identify_words, ATA_IDENTIFY_MODEL_FIRST_WORD, ATA_MODEL_LENGTH, identity->model);
    ata_identify_string(identify_words, ATA_IDENTIFY_SERIAL_FIRST_WORD, ATA_SERIAL_LENGTH, identity->serial);
    identity->trim_supported = (identify_words[ATA_IDENTIFY_DATA_SET_MANAGEMENT_WORD] & ATA_IDENTIFY_TRIM_SUPPORTED) != 0;
    identity->ncq_depth = (identify_words[ATA_IDENTIFY_SATA_CAPABILITIES_WORD] & ATA_IDENTIFY_SATA_NCQ)
                              ? (identify_words[ATA_IDENTIFY_QUEUE_DEPTH_WORD] & ATA_IDENTIFY_QUEUE_DEPTH_MASK) + 1u : 0;

    identity->sector_count = ((uint32_t)identify_words[ATA_IDENTIFY_LBA28_WORD + 1] << 16) | identify_words[ATA_IDENTIFY_LBA28_WORD];
    if (identify_words[ATA_IDENTIFY_FEATURES_WORD] & ATA_IDENTIFY_FEATURE_LBA48) {
        identity->sector_count = 0;
        for (int word_index = 3; word_index >= 0; word_index--)
            identity->sector_count = (identity->sector_count << 16) | identify_words[ATA_IDENTIFY_LBA48_WORD + word_index];
    }

    identity->sector_size = ATA_SECTOR_SIZE;
    uint16_t sector_format = identify_words[ATA_IDENTIFY_SECTOR_FORMAT_WORD];
    if ((sector_format & ATA_IDENTIFY_SECTOR_FORMAT_MASK) == ATA_IDENTIFY_SECTOR_FORMAT_VALID &&
        (sector_format & ATA_IDENTIFY_LONG_LOGICAL_SECTOR)) {
        uint32_t size_in_words = ((uint32_t)identify_words[ATA_IDENTIFY_LOGICAL_SIZE_WORD + 1] << 16) |
                                 identify_words[ATA_IDENTIFY_LOGICAL_SIZE_WORD];
        identity->sector_size = size_in_words * 2;
    }
}

static uint8_t ata_status(void) { return port_read8(ATA_PORT_STATUS); }

/* Reading the alternate status four times gives the 400 ns the drive needs after a select. */
static void ata_settle(void) {
    for (int read_index = 0; read_index < 4; read_index++) port_read8(ATA_PORT_CONTROL);
}

static int ata_wait_not_busy(void) {
    return POLL_UNTIL(!(ata_status() & ATA_STATUS_BUSY), ATA_TIMEOUT_MICROSECONDS);
}

/* Returns 1 when the drive asks for data, 0 on error or timeout. */
static int ata_wait_data_request(void) {
    if (!POLL_UNTIL(ata_status() & (ATA_STATUS_DATA_REQUEST | ATA_STATUS_ERROR), ATA_TIMEOUT_MICROSECONDS)) return 0;
    return !(ata_status() & ATA_STATUS_ERROR);
}

static void ata_select_sectors(const ata_drive_t *drive, uint64_t first_sector, uint32_t sector_count) {
    port_write8(ATA_PORT_DRIVE_SELECT, (uint8_t)(ATA_SELECT_LBA | drive->select_bits | ((first_sector >> 24) & 0x0F)));
    ata_settle();
    port_write8(ATA_PORT_SECTOR_COUNT, (uint8_t)sector_count);
    port_write8(ATA_PORT_LBA_LOW, (uint8_t)first_sector);
    port_write8(ATA_PORT_LBA_MIDDLE, (uint8_t)(first_sector >> 8));
    port_write8(ATA_PORT_LBA_HIGH, (uint8_t)(first_sector >> 16));
}

static int ata_read(const ata_drive_t *drive, uint64_t first_sector, uint32_t sector_count, uint64_t buffer_physical_address) {
    uint16_t *words = (uint16_t *)phys_to_virt(buffer_physical_address);
    if (!ata_wait_not_busy()) return -1;
    ata_select_sectors(drive, first_sector, sector_count);
    port_write8(ATA_PORT_COMMAND, ATA_COMMAND_READ_SECTORS);
    for (uint32_t sector = 0; sector < sector_count; sector++) {
        ata_settle();
        if (!ata_wait_not_busy() || !ata_wait_data_request()) return -1;
        for (int word_index = 0; word_index < ATA_SECTOR_SIZE / 2; word_index++) *words++ = port_read16(ATA_PORT_DATA);
    }
    return 0;
}

static int ata_write(const ata_drive_t *drive, uint64_t first_sector, uint32_t sector_count, uint64_t buffer_physical_address) {
    const uint16_t *words = (const uint16_t *)phys_to_virt(buffer_physical_address);
    if (!ata_wait_not_busy()) return -1;
    ata_select_sectors(drive, first_sector, sector_count);
    port_write8(ATA_PORT_COMMAND, ATA_COMMAND_WRITE_SECTORS);
    for (uint32_t sector = 0; sector < sector_count; sector++) {
        ata_settle();
        if (!ata_wait_not_busy() || !ata_wait_data_request()) return -1;
        for (int word_index = 0; word_index < ATA_SECTOR_SIZE / 2; word_index++) port_write16(ATA_PORT_DATA, *words++);
    }
    ata_settle();
    return ata_wait_not_busy() ? 0 : -1;
}

static int ata_flush(const ata_drive_t *drive) {
    if (!ata_wait_not_busy()) return -1;
    port_write8(ATA_PORT_DRIVE_SELECT, (uint8_t)(ATA_SELECT_LBA | drive->select_bits));
    ata_settle();
    port_write8(ATA_PORT_COMMAND, ATA_COMMAND_FLUSH_CACHE);
    ata_settle();
    int idle = SLEEP_UNTIL(!(ata_status() & ATA_STATUS_BUSY), ATA_FLUSH_TIMEOUT_MILLISECONDS);
    return idle && !(ata_status() & ATA_STATUS_ERROR) ? 0 : -1;
}

/* Master and slave share the channel's registers, so their disks' queues take turns (FLUSH CACHE sleeps). */
static sleep_lock_t ata_channel_lock = SLEEP_LOCK_INITIALIZER;

/* Synchronous: the request is complete when this returns. */
static void ata_submit(block_device_t *disk, block_request_t *request) {
    const ata_drive_t *drive = disk->driver_data;
    uint32_t sector_count = (uint32_t)request->sector_count;
    int result = -1;
    sleep_lock_acquire(&ata_channel_lock);
    if (request->operation == BLOCK_OPERATION_READ) result = ata_read(drive, request->first_sector, sector_count, request->buffer_physical_address);
    else if (request->operation == BLOCK_OPERATION_WRITE) result = ata_write(drive, request->first_sector, sector_count, request->buffer_physical_address);
    else if (request->operation == BLOCK_OPERATION_FLUSH) result = ata_flush(drive);
    sleep_lock_release(&ata_channel_lock);
    block_request_complete(request, result);
}

/* Returns 1 and fills identity when an ATA (not ATAPI) disk answers IDENTIFY. */
static int ata_identify(const ata_drive_t *drive, ata_identity_t *identity) {
    port_write8(ATA_PORT_DRIVE_SELECT, (uint8_t)(ATA_SELECT_IDENTIFY | drive->select_bits));
    ata_settle();
    uint8_t status = ata_status();
    if (status == 0 || status == ATA_STATUS_FLOATING_BUS) return 0;
    port_write8(ATA_PORT_SECTOR_COUNT, 0);
    port_write8(ATA_PORT_LBA_LOW, 0);
    port_write8(ATA_PORT_LBA_MIDDLE, 0);
    port_write8(ATA_PORT_LBA_HIGH, 0);
    port_write8(ATA_PORT_COMMAND, ATA_COMMAND_IDENTIFY);
    ata_settle();
    if (ata_status() == 0 || !ata_wait_not_busy()) return 0;
    if (port_read8(ATA_PORT_LBA_MIDDLE) || port_read8(ATA_PORT_LBA_HIGH)) return 0;
    if (!ata_wait_data_request()) return 0;
    uint16_t identify_words[ATA_IDENTIFY_WORDS];
    for (int word_index = 0; word_index < ATA_IDENTIFY_WORDS; word_index++) identify_words[word_index] = port_read16(ATA_PORT_DATA);
    ata_identify_parse(identify_words, identity);
    return identity->sector_size == ATA_SECTOR_SIZE;
}

void ata_initialize(void) {
    port_write8(ATA_PORT_CONTROL, ATA_CONTROL_SOFT_RESET);
    ata_settle();
    port_write8(ATA_PORT_CONTROL, 0);
    ata_settle();
    /* QEMU ends the reset later on its main loop and drops commands sent before; an empty channel floats at 0xFF. */
    SLEEP_UNTIL(ata_status() == ATA_STATUS_FLOATING_BUS || !(ata_status() & ATA_STATUS_BUSY), ATA_RESET_TIMEOUT_MILLISECONDS);
    for (int drive_index = 0; drive_index < ATA_DRIVES_PER_CHANNEL; drive_index++) {
        ata_drive_t *drive = &ata_drives[drive_index];
        drive->select_bits = drive_index ? ATA_SELECT_SLAVE : 0;
        ata_identity_t identity;
        if (!ata_identify(drive, &identity)) continue;
        serial_puts(drive_index ? "[ATA] slave: " : "[ATA] master: ");
        serial_puts(identity.model);
        serial_puts("\n");
        block_device_t description = {
            .driver_name = "ATA",
            .sector_size = ATA_SECTOR_SIZE,
            .sector_count = identity.sector_count < ATA_LBA28_LIMIT ? identity.sector_count : ATA_LBA28_LIMIT,
            .maximum_sectors_per_transfer = ATA_PIO_MAXIMUM_SECTORS,
            .submit = ata_submit,
            .volatile_write_cache = 1,
            .driver_data = drive,
        };
        block_device_name_with_letter(description.name, "sd");
        block_model_append(description.model, identity.model, ATA_MODEL_LENGTH);
        block_device_register(&description);
    }
}
