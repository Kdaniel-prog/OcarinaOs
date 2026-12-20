/* kernel/block/passthrough.h — driver commands behind SG_IO, HDIO_DRIVE_CMD and NVME_IOCTL_ADMIN_CMD (see docs/drivers/storage.md, "Disk health"). */
#pragma once
#include <stdint.h>

struct block_device;

#define BLOCK_PASSTHROUGH_BYTES_MAXIMUM 4096   /* one page of data per command */
#define BLOCK_ATA_SECTOR_BYTES          512

/* One ATA command with 48-bit registers; the driver writes the device's result registers back into it. */
typedef struct {
    uint8_t  command;
    uint8_t  device;
    uint16_t features;
    uint16_t count;
    uint16_t data_sectors;    /* PIO data-in of this many 512-byte sectors into buffer, 0 = non-data */
    uint8_t  status;          /* result: ATA status register */
    uint8_t  error;           /* result: ATA error register */
    uint64_t lba;             /* in: command LBA; result: the device's LBA registers (SMART RETURN STATUS) */
    void    *buffer;          /* kernel buffer of data_sectors * 512 bytes, at most BLOCK_PASSTHROUGH_BYTES_MAXIMUM */
} block_ata_taskfile_t;

/* One NVMe admin command that moves data from the controller (Identify, Get Log Page, Get Features). */
typedef struct {
    uint8_t  opcode;
    uint32_t namespace_id;
    uint32_t command_dwords[6];   /* command dwords 10-15 */
    void    *buffer;              /* kernel buffer of data_length bytes */
    uint32_t data_length;         /* at most BLOCK_PASSTHROUGH_BYTES_MAXIMUM */
    uint32_t result;              /* completion dword 0 */
} block_nvme_admin_request_t;

/* 0 once the device answered (status may carry an ATA error), -1 when the command could not run. */
typedef int (*block_ata_command_function_t)(struct block_device *disk, block_ata_taskfile_t *taskfile);
/* The NVMe completion status (0 = success), or -1 when the controller did not answer. */
typedef int (*block_nvme_admin_command_function_t)(struct block_device *disk, block_nvme_admin_request_t *request);
