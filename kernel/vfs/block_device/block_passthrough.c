/* kernel/vfs/block_device/block_passthrough.c — SG_IO, HDIO_DRIVE_CMD and the NVMe admin ioctls of disk nodes: the read-only subset smartctl and nvme-cli use (see docs/drivers/storage.md, "Disk health"). */
#include "block_passthrough.h"
#include "drivers/storage/ata/ata.h"
#include "compatibility/linux/process/credentials/credentials.h"
#include "compatibility/linux/linux_uapi.h"
#include "lib/memory.h"
#include "mm/heap/heap.h"
#include "mm/virtual/user_memory.h"
#include <stddef.h>

#define SG_IO_REQUEST               0x2285
#define SG_GET_VERSION_NUM          0x2282
#define SG_VERSION_NUMBER           30527     /* what Linux's block layer reports (scsi_ioctl.c) */
#define SG_INTERFACE_ID             'S'
#define SG_DXFER_NONE               (-1)
#define SG_DXFER_FROM_DEV           (-3)
#define SG_COMMAND_LENGTH_MAXIMUM   16
#define HDIO_DRIVE_CMD              0x031F
#define HDIO_ARGUMENT_BYTES         4
#define NVME_IOCTL_ID               0x4E40
#define NVME_IOCTL_ADMIN_CMD        0xC0484E41

#define SCSI_STATUS_GOOD            0x00
#define SCSI_STATUS_CHECK_CONDITION 0x02
#define SG_MASKED_CHECK_CONDITION   0x01
#define SG_DRIVER_SENSE             0x08
#define SCSI_TEST_UNIT_READY        0x00
#define SCSI_INQUIRY                0x12
#define SCSI_READ_CAPACITY_10       0x25
#define SCSI_SERVICE_ACTION_IN_16   0x9E
#define SCSI_READ_CAPACITY_16       0x10      /* service action of SERVICE ACTION IN (16) */
#define SCSI_ATA_PASS_THROUGH_12    0xA1
#define SCSI_ATA_PASS_THROUGH_16    0x85
#define SCSI_INQUIRY_EVPD           0x01
#define SCSI_INQUIRY_BYTES          36
#define SCSI_INQUIRY_VERSION_SPC3   0x05
#define SCSI_INQUIRY_RESPONSE_FORMAT 0x02
#define SCSI_INQUIRY_REMOVABLE      0x80
#define SCSI_VENDOR_OFFSET          8
#define SCSI_VENDOR_LENGTH          8
#define SCSI_PRODUCT_OFFSET         16
#define SCSI_PRODUCT_LENGTH         16
#define SCSI_CAPACITY_10_BYTES      8
#define SCSI_CAPACITY_16_BYTES      32
#define SCSI_SENSE_DESCRIPTOR_FORMAT 0x72
#define SCSI_SENSE_KEY_RECOVERED_ERROR 0x01
#define SCSI_SENSE_KEY_ILLEGAL_REQUEST 0x05
#define SCSI_SENSE_KEY_ABORTED_COMMAND 0x0B
#define SCSI_ASC_INVALID_OPCODE     0x20
#define SCSI_ASC_INVALID_FIELD      0x24
#define SCSI_ASCQ_ATA_INFORMATION   0x1D      /* ASC 00h: ATA pass-through information available */
#define SCSI_SENSE_HEADER_BYTES     8
#define ATA_STATUS_DESCRIPTOR       0x09
#define ATA_STATUS_DESCRIPTOR_BYTES 14
#define SCSI_SENSE_BYTES            (SCSI_SENSE_HEADER_BYTES + ATA_STATUS_DESCRIPTOR_BYTES)

#define ATA_PROTOCOL_NON_DATA       3
#define ATA_PROTOCOL_PIO_DATA_IN    4
#define ATA_PASS_THROUGH_CHECK_CONDITION 0x20  /* CK_COND: return the registers even on success */
#define ATA_PASS_THROUGH_FROM_DEVICE 0x08      /* T_DIR */
#define ATA_PASS_THROUGH_BLOCKS     0x04       /* BYT_BLK: the length counts sectors */
#define ATA_PASS_THROUGH_LENGTH_MASK 0x03      /* T_LENGTH: 2 = in the count field */
#define ATA_PASS_THROUGH_LENGTH_IN_COUNT 0x02
#define ATA_PASS_THROUGH_EXTEND     0x01
#define ATA_COMMAND_CHECK_POWER_MODE 0xE5
#define ATA_SMART_READ_DATA         0xD0
#define ATA_SMART_READ_THRESHOLDS   0xD1
#define ATA_SMART_READ_LOG          0xD5
#define ATA_SMART_RETURN_STATUS     0xDA
#define ATA_SMART_LBA_SIGNATURE     0xC24F00ULL   /* LBA mid 4Fh, LBA high C2h */
#define ATA_STATUS_ERROR            0x01

#define NVME_ADMIN_GET_LOG_PAGE     0x02
#define NVME_ADMIN_IDENTIFY         0x06
#define NVME_ADMIN_GET_FEATURES     0x0A
#define NVME_IDENTIFY_CNS_MASK      0xFF
#define NVME_IDENTIFY_NAMESPACE     0x00
#define NVME_IDENTIFY_CONTROLLER    0x01

/* <scsi/sg.h> struct sg_io_hdr on x86_64. */
typedef struct {
    int32_t  interface_id;
    int32_t  dxfer_direction;
    uint8_t  cmd_len;
    uint8_t  mx_sb_len;
    uint16_t iovec_count;
    uint32_t dxfer_len;
    uint64_t dxferp;
    uint64_t cmdp;
    uint64_t sbp;
    uint32_t timeout;
    uint32_t flags;
    int32_t  pack_id;
    uint64_t usr_ptr;
    uint8_t  status;
    uint8_t  masked_status;
    uint8_t  msg_status;
    uint8_t  sb_len_wr;
    uint16_t host_status;
    uint16_t driver_status;
    int32_t  resid;
    uint32_t duration;
    uint32_t info;
} sg_io_hdr_t;
_Static_assert(sizeof(sg_io_hdr_t) == 88, "struct sg_io_hdr is 88 bytes");

/* <linux/nvme_ioctl.h> struct nvme_passthru_cmd. */
typedef struct {
    uint8_t  opcode;
    uint8_t  flags;
    uint16_t rsvd1;
    uint32_t nsid;
    uint32_t cdw2;
    uint32_t cdw3;
    uint64_t metadata;
    uint64_t addr;
    uint32_t metadata_len;
    uint32_t data_len;
    uint32_t cdw10_to_cdw15[6];
    uint32_t timeout_ms;
    uint32_t result;
} nvme_passthru_cmd_t;
_Static_assert(sizeof(nvme_passthru_cmd_t) == 72, "struct nvme_passthru_cmd is 72 bytes");

/* One SCSI command on a disk: the CDB in, data, status and sense out. */
typedef struct {
    block_device_t *disk;
    uint8_t         cdb[SG_COMMAND_LENGTH_MAXIMUM];
    uint8_t         cdb_length;
    uint8_t        *data;
    uint32_t        data_capacity;
    uint32_t        data_length;
    uint8_t         status;
    uint8_t         sense[SCSI_SENSE_BYTES];
    uint8_t         sense_length;
} scsi_command_t;

/* The read-only ATA subset: IDENTIFY, CHECK POWER MODE, READ LOG EXT and the SMART reads, each with its own data direction. */
static int ata_passthrough_allowed(const block_ata_taskfile_t *taskfile) {
    int data_in = taskfile->data_sectors != 0;
    switch (taskfile->command) {
    case ATA_COMMAND_IDENTIFY:
    case ATA_COMMAND_READ_LOG_EXT:
        return data_in;
    case ATA_COMMAND_CHECK_POWER_MODE:
        return !data_in;
    case ATA_COMMAND_SMART:
        if ((taskfile->lba & 0xFFFF00ULL) != ATA_SMART_LBA_SIGNATURE) return 0;
        if (taskfile->features == ATA_SMART_RETURN_STATUS) return !data_in;
        return data_in && (taskfile->features == ATA_SMART_READ_DATA || taskfile->features == ATA_SMART_READ_THRESHOLDS ||
                           taskfile->features == ATA_SMART_READ_LOG);
    default:
        return 0;
    }
}

/* 0, -EPERM for a command outside the subset, -EIO when the disk could not run it. */
static int ata_passthrough_execute(block_device_t *disk, block_ata_taskfile_t *taskfile) {
    if (!ata_passthrough_allowed(taskfile)) return -EPERM;
    if (!disk->ata_command || disk->removed || disk->ata_command(disk, taskfile) != 0) return -EIO;
    return 0;
}

/* ── SG_IO ──────────────────────────────────────────────────────────── */

static void scsi_sense_set(scsi_command_t *command, uint8_t key, uint8_t additional_code, uint8_t qualifier) {
    memory_zero(command->sense, sizeof(command->sense));
    command->sense[0] = SCSI_SENSE_DESCRIPTOR_FORMAT;
    command->sense[1] = key;
    command->sense[2] = additional_code;
    command->sense[3] = qualifier;
    command->sense_length = SCSI_SENSE_HEADER_BYTES;
    command->status = SCSI_STATUS_CHECK_CONDITION;
}

/* SAT-5 ATA Status Return sense data descriptor: the device's registers after the command. */
static void scsi_ata_descriptor_add(scsi_command_t *command, const block_ata_taskfile_t *taskfile, int extend) {
    uint8_t *descriptor = command->sense + SCSI_SENSE_HEADER_BYTES;
    descriptor[0] = ATA_STATUS_DESCRIPTOR;
    descriptor[1] = ATA_STATUS_DESCRIPTOR_BYTES - 2;
    descriptor[2] = (uint8_t)(extend ? ATA_PASS_THROUGH_EXTEND : 0);
    descriptor[3] = taskfile->error;
    descriptor[4] = (uint8_t)(taskfile->count >> 8);
    descriptor[5] = (uint8_t)taskfile->count;
    for (int register_index = 0; register_index < 3; register_index++) {
        descriptor[6 + 2 * register_index] = (uint8_t)(taskfile->lba >> (24 + 8 * register_index));
        descriptor[7 + 2 * register_index] = (uint8_t)(taskfile->lba >> (8 * register_index));
    }
    descriptor[12] = taskfile->device;
    descriptor[13] = taskfile->status;
    command->sense[7] = ATA_STATUS_DESCRIPTOR_BYTES;
    command->sense_length = SCSI_SENSE_BYTES;
}

static void scsi_data_put(scsi_command_t *command, const uint8_t *bytes, uint32_t length) {
    command->data_length = length < command->data_capacity ? length : command->data_capacity;
    memory_copy(command->data, bytes, command->data_length);
}

/* SAT: vendor "ATA", the model's first 16 characters as the product (Linux ata_scsiop_inq_std). */
static void scsi_inquiry(scsi_command_t *command) {
    if (command->cdb[1] & SCSI_INQUIRY_EVPD) {
        scsi_sense_set(command, SCSI_SENSE_KEY_ILLEGAL_REQUEST, SCSI_ASC_INVALID_FIELD, 0);
        return;
    }
    uint8_t inquiry[SCSI_INQUIRY_BYTES];
    memory_set(inquiry, ' ', sizeof(inquiry));
    inquiry[0] = 0;
    inquiry[1] = command->disk->removable ? SCSI_INQUIRY_REMOVABLE : 0;
    inquiry[2] = SCSI_INQUIRY_VERSION_SPC3;
    inquiry[3] = SCSI_INQUIRY_RESPONSE_FORMAT;
    inquiry[4] = SCSI_INQUIRY_BYTES - 5;
    inquiry[5] = inquiry[6] = inquiry[7] = 0;
    memory_copy(inquiry + SCSI_VENDOR_OFFSET, "ATA     ", SCSI_VENDOR_LENGTH);
    for (int index = 0; index < SCSI_PRODUCT_LENGTH && command->disk->model[index]; index++)
        inquiry[SCSI_PRODUCT_OFFSET + index] = (uint8_t)command->disk->model[index];
    scsi_data_put(command, inquiry, sizeof(inquiry));
}

static void scsi_big_endian_put(uint8_t *bytes, uint64_t value, int length) {
    for (int index = length - 1; index >= 0; index--, value >>= 8) bytes[index] = (uint8_t)value;
}

static void scsi_read_capacity(scsi_command_t *command, int sixteen) {
    uint8_t capacity[SCSI_CAPACITY_16_BYTES] = { 0 };
    uint64_t last_sector = command->disk->sector_count - 1;
    if (sixteen) {
        scsi_big_endian_put(capacity, last_sector, 8);
        scsi_big_endian_put(capacity + 8, command->disk->sector_size, 4);
        scsi_data_put(command, capacity, SCSI_CAPACITY_16_BYTES);
        return;
    }
    scsi_big_endian_put(capacity, last_sector > 0xFFFFFFFFULL ? 0xFFFFFFFFULL : last_sector, 4);
    scsi_big_endian_put(capacity + 4, command->disk->sector_size, 4);
    scsi_data_put(command, capacity, SCSI_CAPACITY_10_BYTES);
}

/* ATA PASS-THROUGH (12) and (16), SAT-5 sections 12.2.2 and 12.2.3: the 48-bit register pairs sit high byte first. */
static int scsi_taskfile_parse(const scsi_command_t *command, block_ata_taskfile_t *taskfile) {
    const uint8_t *cdb = command->cdb;
    *taskfile = (block_ata_taskfile_t){ 0 };
    if (cdb[0] == SCSI_ATA_PASS_THROUGH_16) {
        taskfile->features = (uint16_t)((cdb[1] & ATA_PASS_THROUGH_EXTEND ? cdb[3] << 8 : 0) | cdb[4]);
        taskfile->count = (uint16_t)((cdb[1] & ATA_PASS_THROUGH_EXTEND ? cdb[5] << 8 : 0) | cdb[6]);
        for (int register_index = 0; register_index < 3; register_index++) {
            taskfile->lba |= (uint64_t)cdb[8 + 2 * register_index] << (8 * register_index);
            if (cdb[1] & ATA_PASS_THROUGH_EXTEND) taskfile->lba |= (uint64_t)cdb[7 + 2 * register_index] << (24 + 8 * register_index);
        }
        taskfile->device = cdb[13];
        taskfile->command = cdb[14];
    } else {
        taskfile->features = cdb[3];
        taskfile->count = cdb[4];
        taskfile->lba = (uint64_t)cdb[5] | (uint64_t)cdb[6] << 8 | (uint64_t)cdb[7] << 16;
        taskfile->device = cdb[8];
        taskfile->command = cdb[9];
    }
    uint8_t protocol = (cdb[1] >> 1) & 0x0F, transfer = cdb[2];
    if (protocol == ATA_PROTOCOL_NON_DATA) return (transfer & ATA_PASS_THROUGH_LENGTH_MASK) == 0;
    if (protocol != ATA_PROTOCOL_PIO_DATA_IN || !(transfer & ATA_PASS_THROUGH_FROM_DEVICE) || !(transfer & ATA_PASS_THROUGH_BLOCKS) ||
        (transfer & ATA_PASS_THROUGH_LENGTH_MASK) != ATA_PASS_THROUGH_LENGTH_IN_COUNT) return 0;
    taskfile->data_sectors = taskfile->count;
    return taskfile->data_sectors && (uint32_t)taskfile->data_sectors * BLOCK_ATA_SECTOR_BYTES <= command->data_capacity;
}

/* 0 with status and sense set, or -errno for the ioctl. */
static int scsi_ata_pass_through(scsi_command_t *command) {
    block_ata_taskfile_t taskfile;
    if (!capable(CAP_SYS_RAWIO)) return -EPERM;
    if (!scsi_taskfile_parse(command, &taskfile) || !ata_passthrough_allowed(&taskfile)) {
        scsi_sense_set(command, SCSI_SENSE_KEY_ILLEGAL_REQUEST, SCSI_ASC_INVALID_FIELD, 0);
        return 0;
    }
    taskfile.buffer = command->data;
    int result = ata_passthrough_execute(command->disk, &taskfile);
    if (result < 0) return result;
    if (taskfile.status & ATA_STATUS_ERROR) scsi_sense_set(command, SCSI_SENSE_KEY_ABORTED_COMMAND, 0, 0);
    else command->data_length = (uint32_t)taskfile.data_sectors * BLOCK_ATA_SECTOR_BYTES;
    if (!(taskfile.status & ATA_STATUS_ERROR) && (command->cdb[2] & ATA_PASS_THROUGH_CHECK_CONDITION))
        scsi_sense_set(command, SCSI_SENSE_KEY_RECOVERED_ERROR, 0, SCSI_ASCQ_ATA_INFORMATION);
    if (command->status == SCSI_STATUS_CHECK_CONDITION) scsi_ata_descriptor_add(command, &taskfile, command->cdb[0] == SCSI_ATA_PASS_THROUGH_16);
    return 0;
}

/* libata's SCSI translation for a SATA disk, limited to what SMART tools send. */
static int scsi_command_execute(scsi_command_t *command) {
    command->status = SCSI_STATUS_GOOD;
    switch (command->cdb[0]) {
    case SCSI_TEST_UNIT_READY:
        return 0;
    case SCSI_INQUIRY:
        scsi_inquiry(command);
        return 0;
    case SCSI_READ_CAPACITY_10:
        scsi_read_capacity(command, 0);
        return 0;
    case SCSI_SERVICE_ACTION_IN_16:
        if ((command->cdb[1] & 0x1F) == SCSI_READ_CAPACITY_16) scsi_read_capacity(command, 1);
        else scsi_sense_set(command, SCSI_SENSE_KEY_ILLEGAL_REQUEST, SCSI_ASC_INVALID_FIELD, 0);
        return 0;
    case SCSI_ATA_PASS_THROUGH_12:
    case SCSI_ATA_PASS_THROUGH_16:
        return scsi_ata_pass_through(command);
    default:
        break;
    }
    scsi_sense_set(command, SCSI_SENSE_KEY_ILLEGAL_REQUEST, SCSI_ASC_INVALID_OPCODE, 0);
    return 0;
}

/* Writes data, sense and the result fields back into the caller's sg_io_hdr. */
static int scsi_result_copy_out(const scsi_command_t *command, sg_io_hdr_t *header, uint64_t argument) {
    if (command->data_length && copy_to_user(header->dxferp, command->data, command->data_length) < 0) return -EFAULT;
    uint8_t sense_length = command->sense_length < header->mx_sb_len ? command->sense_length : header->mx_sb_len;
    if (sense_length && copy_to_user(header->sbp, command->sense, sense_length) < 0) return -EFAULT;
    header->status = command->status;
    header->masked_status = command->status >> 1;
    header->msg_status = 0;
    header->sb_len_wr = sense_length;
    header->host_status = 0;
    header->driver_status = sense_length ? SG_DRIVER_SENSE : 0;
    header->resid = (int32_t)(header->dxfer_len - command->data_length);
    header->duration = 0;
    header->info = command->status ? 1u : 0u;
    return copy_to_user(argument, header, sizeof(*header)) < 0 ? -EFAULT : 0;
}

/* Linux sg_io for a block device: v3 header, no iovec, data in or none (SMART tools only read). */
static int64_t scsi_generic_io(block_device_t *disk, uint64_t argument) {
    sg_io_hdr_t header;
    if (copy_from_user(&header, argument, sizeof(header)) < 0) return -EFAULT;
    if (header.interface_id != SG_INTERFACE_ID || header.iovec_count || !header.cmd_len || header.cmd_len > SG_COMMAND_LENGTH_MAXIMUM ||
        (header.dxfer_direction != SG_DXFER_NONE && header.dxfer_direction != SG_DXFER_FROM_DEV)) return -EINVAL;
    scsi_command_t command = { .disk = disk, .cdb_length = header.cmd_len };
    if (copy_from_user(command.cdb, header.cmdp, header.cmd_len) < 0) return -EFAULT;
    uint32_t capacity = header.dxfer_direction == SG_DXFER_FROM_DEV ? header.dxfer_len : 0;
    command.data_capacity = capacity < BLOCK_PASSTHROUGH_BYTES_MAXIMUM ? capacity : BLOCK_PASSTHROUGH_BYTES_MAXIMUM;
    command.data = kmalloc(BLOCK_PASSTHROUGH_BYTES_MAXIMUM);
    if (!command.data) return -ENOMEM;
    memory_zero(command.data, BLOCK_PASSTHROUGH_BYTES_MAXIMUM);
    int64_t result = scsi_command_execute(&command);
    if (result == 0) result = scsi_result_copy_out(&command, &header, argument);
    kfree(command.data);
    return result;
}

/* ── HDIO_DRIVE_CMD ─────────────────────────────────────────────────── */

/* libata ata_cmd_ioctl: {command, sector, feature, count} then count sectors; SMART puts sector in LBA low and the signature in LBA mid and high. */
static int64_t hdio_drive_command(block_device_t *disk, uint64_t argument) {
    if (!capable(CAP_SYS_ADMIN) || !capable(CAP_SYS_RAWIO)) return -EACCES;
    uint8_t arguments[HDIO_ARGUMENT_BYTES];
    if (copy_from_user(arguments, argument, sizeof(arguments)) < 0) return -EFAULT;
    block_ata_taskfile_t taskfile = { .command = arguments[0], .features = arguments[2], .data_sectors = arguments[3] };
    if (arguments[0] == ATA_COMMAND_SMART) {
        taskfile.count = arguments[3];
        taskfile.lba = ATA_SMART_LBA_SIGNATURE | arguments[1];
    } else {
        taskfile.count = arguments[1];
    }
    uint32_t bytes = (uint32_t)taskfile.data_sectors * BLOCK_ATA_SECTOR_BYTES;
    if (bytes > BLOCK_PASSTHROUGH_BYTES_MAXIMUM) return -EINVAL;
    taskfile.buffer = kmalloc(bytes ? bytes : 1);
    if (!taskfile.buffer) return -ENOMEM;
    int64_t result = ata_passthrough_execute(disk, &taskfile);
    if (result == 0 && !bytes) {
        arguments[0] = taskfile.status;
        arguments[1] = taskfile.error;
        arguments[2] = (uint8_t)taskfile.count;
    }
    if (result == 0 && (taskfile.status & ATA_STATUS_ERROR)) result = -EIO;
    if (result == 0 && (copy_to_user(argument, arguments, sizeof(arguments)) < 0 ||
                        (bytes && copy_to_user(argument + sizeof(arguments), taskfile.buffer, bytes) < 0))) result = -EFAULT;
    kfree(taskfile.buffer);
    return result;
}

/* ── NVMe ───────────────────────────────────────────────────────────── */

/* Admin commands that only move data from the controller; without CAP_SYS_ADMIN only the Identify structures Linux allows. */
static int nvme_admin_allowed(const nvme_passthru_cmd_t *command) {
    uint32_t structure = command->cdw10_to_cdw15[0] & NVME_IDENTIFY_CNS_MASK;
    if (command->opcode == NVME_ADMIN_IDENTIFY && (structure == NVME_IDENTIFY_NAMESPACE || structure == NVME_IDENTIFY_CONTROLLER)) return 1;
    return capable(CAP_SYS_ADMIN) && (command->opcode == NVME_ADMIN_IDENTIFY || command->opcode == NVME_ADMIN_GET_LOG_PAGE ||
                                      command->opcode == NVME_ADMIN_GET_FEATURES);
}

/* Returns the NVMe status field like Linux (0 = success), with completion dword 0 in result. */
static int64_t nvme_admin_command(block_device_t *disk, uint64_t argument) {
    nvme_passthru_cmd_t command;
    if (copy_from_user(&command, argument, sizeof(command)) < 0) return -EFAULT;
    if (command.flags || command.metadata_len || command.data_len > BLOCK_PASSTHROUGH_BYTES_MAXIMUM) return -EINVAL;
    if (!nvme_admin_allowed(&command)) return -EPERM;
    block_nvme_admin_request_t request = { .opcode = command.opcode, .namespace_id = command.nsid, .data_length = command.data_len };
    memory_copy(request.command_dwords, command.cdw10_to_cdw15, sizeof(request.command_dwords));
    request.buffer = kmalloc(BLOCK_PASSTHROUGH_BYTES_MAXIMUM);
    if (!request.buffer) return -ENOMEM;
    int64_t status = disk->removed || !disk->nvme_admin_command ? -1 : disk->nvme_admin_command(disk, &request);
    if (status < 0) status = -EIO;
    else if ((command.data_len && copy_to_user(command.addr, request.buffer, command.data_len) < 0) ||
             put_user(request.result, argument + offsetof(nvme_passthru_cmd_t, result)) < 0) status = -EFAULT;
    kfree(request.buffer);
    return status;
}

int64_t block_passthrough_ioctl(block_device_t *device, uint64_t request, uint64_t argument) {
    block_device_t *disk = device->parent ? device->parent : device;
    switch (request) {
    case SG_GET_VERSION_NUM:
        return disk->ata_command ? put_user((int32_t)SG_VERSION_NUMBER, argument) : -ENOTTY;
    case SG_IO_REQUEST:
        return disk->ata_command ? scsi_generic_io(disk, argument) : -ENOTTY;
    case HDIO_DRIVE_CMD:
        return disk->ata_command ? hdio_drive_command(disk, argument) : -ENOTTY;
    case NVME_IOCTL_ID:
        return disk->nvme_namespace_id ? (int64_t)disk->nvme_namespace_id : -ENOTTY;
    case NVME_IOCTL_ADMIN_CMD:
        return disk->nvme_admin_command ? nvme_admin_command(disk, argument) : -ENOTTY;
    default:
        return -ENOTTY;
    }
}
