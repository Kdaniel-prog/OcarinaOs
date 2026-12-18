/* Disk health test (glibc -static autostart of make test step 33, docs/testing.md): SMART through SG_IO and HDIO_DRIVE_CMD, the NVMe health log through NVME_IOCTL_ADMIN_CMD. */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <linux/hdreg.h>
#include <linux/nvme_ioctl.h>
#include <scsi/sg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <unistd.h>

#define SATA_PATH                 "/dev/sdb"
#define NVME_PATH                 "/dev/nvme0n1"
#define SECTOR_BYTES              512
#define SENSE_BYTES               32
#define ATA_IDENTIFY              0xEC
#define ATA_SMART                 0xB0
#define ATA_SET_FEATURES          0xEF
#define SMART_READ_DATA           0xD0
#define SMART_READ_THRESHOLDS     0xD1
#define SMART_ENABLE              0xD8
#define SMART_RETURN_STATUS       0xDA
#define SMART_LBA_MID             0x4F
#define SMART_LBA_HIGH            0xC2
#define SMART_ATTRIBUTE_AIRFLOW_TEMPERATURE 190
#define SMART_ATTRIBUTES          30
#define SMART_ATTRIBUTE_BYTES     12
#define QEMU_TEMPERATURE_CELSIUS  31        /* hw/ide/core.c smart_attributes */
#define QEMU_TEMPERATURE_THRESHOLD 0x32
#define PROTOCOL_NON_DATA         (3 << 1)
#define PROTOCOL_PIO_IN           (4 << 1)
#define TRANSFER_PIO_IN_BLOCKS    0x0E      /* T_DIR from device, BYT_BLK, length in the count field */
#define TRANSFER_CHECK_CONDITION  0x20
#define SENSE_KEY_ILLEGAL_REQUEST 0x05
#define NVME_ADMIN_GET_LOG_PAGE   0x02
#define NVME_ADMIN_IDENTIFY       0x06
#define NVME_ADMIN_SET_FEATURES   0x09
#define NVME_IDENTIFY_CONTROLLER  1         /* CNS value */
#define NVME_LOG_HEALTH           0x02
#define NVME_ALL_NAMESPACES       0xFFFFFFFFu
#define NVME_TEMPERATURE_KELVIN   323       /* hw/nvme/ctrl.c NVME_TEMPERATURE */
#define NVME_WARNING_TEMPERATURE  0x02      /* set by the host over QMP (disk_health_test.sh) */
#define WARNING_WAIT_TENTHS       600

static void report(const char *name, int passed) {
    if (passed) printf("OCARINA-HEALTH-%s-OK\n", name);
    else printf("OCARINA-HEALTH-%s-FAIL (errno %d)\n", name, errno);
    fflush(stdout);
}

typedef struct {
    uint8_t cdb[16];
    uint8_t data[SECTOR_BYTES];
    uint8_t sense[SENSE_BYTES];
    sg_io_hdr_t header;
} scsi_t;

static int scsi_run(int descriptor, scsi_t *scsi, int length, int data_bytes) {
    memset(&scsi->header, 0, sizeof(scsi->header));
    scsi->header.interface_id = 'S';
    scsi->header.dxfer_direction = data_bytes ? SG_DXFER_FROM_DEV : SG_DXFER_NONE;
    scsi->header.cmd_len = (unsigned char)length;
    scsi->header.mx_sb_len = SENSE_BYTES;
    scsi->header.dxfer_len = (unsigned)data_bytes;
    scsi->header.dxferp = scsi->data;
    scsi->header.cmdp = scsi->cdb;
    scsi->header.sbp = scsi->sense;
    scsi->header.timeout = 20000;
    return ioctl(descriptor, SG_IO, &scsi->header) == 0;
}

/* ATA PASS-THROUGH (16) the way smartctl builds it: SMART commands carry the 4Fh/C2h signature in LBA mid and high. */
static int ata_run(int descriptor, scsi_t *scsi, uint8_t command, uint8_t feature) {
    int data_in = command == ATA_IDENTIFY || feature == SMART_READ_DATA || feature == SMART_READ_THRESHOLDS;
    memset(scsi->cdb, 0, sizeof(scsi->cdb));
    scsi->cdb[0] = 0x85;
    scsi->cdb[1] = data_in ? PROTOCOL_PIO_IN : PROTOCOL_NON_DATA;
    scsi->cdb[2] = data_in ? TRANSFER_PIO_IN_BLOCKS : TRANSFER_CHECK_CONDITION;
    scsi->cdb[4] = feature;
    scsi->cdb[6] = data_in ? 1 : 0;
    scsi->cdb[10] = command == ATA_SMART ? SMART_LBA_MID : 0;
    scsi->cdb[12] = command == ATA_SMART ? SMART_LBA_HIGH : 0;
    scsi->cdb[14] = command;
    return scsi_run(descriptor, scsi, 16, data_in ? SECTOR_BYTES : 0);
}

/* The attribute's raw value byte 0 (data) or threshold (thresholds) for one SMART attribute id. */
static int smart_attribute_byte(const uint8_t *table, int id, int byte_offset) {
    for (int index = 0; index < SMART_ATTRIBUTES; index++)
        if (table[2 + index * SMART_ATTRIBUTE_BYTES] == id) return table[2 + index * SMART_ATTRIBUTE_BYTES + byte_offset];
    return -1;
}

static int checksum_good(const uint8_t *sector) {
    uint8_t sum = 0;
    for (int index = 0; index < SECTOR_BYTES; index++) sum = (uint8_t)(sum + sector[index]);
    return sum == 0;
}

static void sata_checks(void) {
    int descriptor = open(SATA_PATH, O_RDONLY | O_NONBLOCK);
    scsi_t scsi = { 0 };
    scsi.cdb[0] = 0x12;
    scsi.cdb[4] = 36;
    report("INQUIRY", descriptor >= 0 && scsi_run(descriptor, &scsi, 6, 36) && scsi.header.status == 0 && memcmp(scsi.data + 8, "ATA     ", 8) == 0 &&
                          memcmp(scsi.data + 16, "QEMU HARDDISK", 13) == 0);
    report("ATA-IDENTIFY", ata_run(descriptor, &scsi, ATA_IDENTIFY, 0) && scsi.header.status == 0 && scsi.data[54] == 'E' && scsi.data[55] == 'Q');
    int status = ata_run(descriptor, &scsi, ATA_SMART, SMART_RETURN_STATUS);
    report("SMART-STATUS", status && scsi.header.status == 2 && scsi.header.sb_len_wr >= 22 && scsi.sense[8] == 0x09 &&
                               scsi.sense[8 + 1] == 0x0C && scsi.sense[8 + 9] == SMART_LBA_MID && scsi.sense[8 + 11] == SMART_LBA_HIGH);
    uint8_t values[SECTOR_BYTES];
    int read = ata_run(descriptor, &scsi, ATA_SMART, SMART_READ_DATA) && scsi.header.status == 0 && checksum_good(scsi.data);
    memcpy(values, scsi.data, sizeof(values));
    int temperature = smart_attribute_byte(values, SMART_ATTRIBUTE_AIRFLOW_TEMPERATURE, 5);
    printf("SMART attribute 190 (airflow temperature): %d C\n", temperature);
    report("SMART-DATA", read && temperature == QEMU_TEMPERATURE_CELSIUS);
    int thresholds = ata_run(descriptor, &scsi, ATA_SMART, SMART_READ_THRESHOLDS) && scsi.header.status == 0;
    report("SMART-THRESHOLDS", thresholds && smart_attribute_byte(scsi.data, SMART_ATTRIBUTE_AIRFLOW_TEMPERATURE, 1) == QEMU_TEMPERATURE_THRESHOLD);
    report("SMART-WRITE-REFUSED", ata_run(descriptor, &scsi, ATA_SMART, SMART_ENABLE) && scsi.header.status == 2 &&
                                      (scsi.sense[1] & 0x0F) == SENSE_KEY_ILLEGAL_REQUEST);
    uint8_t arguments[4 + SECTOR_BYTES] = { ATA_SMART, 0, SMART_READ_DATA, 1 };
    report("HDIO-SMART-DATA", ioctl(descriptor, HDIO_DRIVE_CMD, arguments) == 0 && memcmp(arguments + 4, values, 362) == 0);
    uint8_t status_arguments[4] = { ATA_SMART, 0, SMART_RETURN_STATUS, 0 };
    uint8_t refused[4] = { ATA_SET_FEATURES, 0, 0x02, 0 };
    errno = 0;
    report("HDIO-STATUS", ioctl(descriptor, HDIO_DRIVE_CMD, status_arguments) == 0 && ioctl(descriptor, HDIO_DRIVE_CMD, refused) < 0 && errno == EPERM);
    errno = 0;
    report("SATA-NO-NVME-IOCTL", ioctl(descriptor, NVME_IOCTL_ID) < 0 && errno == ENOTTY);
    close(descriptor);
}

/* Returns the ioctl result: 0, the NVMe status of a failed command, or -1 with errno. */
static int nvme_admin(int descriptor, uint8_t opcode, uint32_t dword10, void *data) {
    struct nvme_admin_cmd command;
    memset(&command, 0, sizeof(command));
    command.opcode = opcode;
    command.addr = (uint64_t)(uintptr_t)data;
    command.data_len = data ? 4096 : 0;
    command.cdw10 = dword10;
    return ioctl(descriptor, NVME_IOCTL_ADMIN_CMD, &command);
}

/* SMART / Health Information log (NVMe 2.0 section 5.16.1.3): 512 bytes, NUMDL counts dwords minus one. */
static int nvme_health_log(int descriptor, uint8_t *log) {
    struct nvme_admin_cmd command;
    memset(&command, 0, sizeof(command));
    command.opcode = NVME_ADMIN_GET_LOG_PAGE;
    command.nsid = NVME_ALL_NAMESPACES;
    command.addr = (uint64_t)(uintptr_t)log;
    command.data_len = SECTOR_BYTES;
    command.cdw10 = ((SECTOR_BYTES / 4 - 1) << 16) | NVME_LOG_HEALTH;
    return ioctl(descriptor, NVME_IOCTL_ADMIN_CMD, &command) == 0;
}

static void nvme_checks(void) {
    int descriptor = open(NVME_PATH, O_RDONLY);
    static uint8_t identify[4096], log[SECTOR_BYTES];
    report("NVME-ID", descriptor >= 0 && ioctl(descriptor, NVME_IOCTL_ID) == 1);
    report("NVME-IDENTIFY", nvme_admin(descriptor, NVME_ADMIN_IDENTIFY, NVME_IDENTIFY_CONTROLLER, identify) == 0 && memcmp(identify + 24, "QEMU NVMe Ctrl", 14) == 0);
    int logged = nvme_health_log(descriptor, log);
    unsigned temperature = log[1] | log[2] << 8;
    printf("NVMe health log: critical warning 0x%02x, temperature %u K\n", log[0], temperature);
    report("NVME-HEALTH", logged && temperature == NVME_TEMPERATURE_KELVIN && log[0] == 0);
    errno = 0;
    report("NVME-WRITE-REFUSED", nvme_admin(descriptor, NVME_ADMIN_SET_FEATURES, 0, NULL) < 0 && errno == EPERM);
    printf("OCARINA-HEALTH-NVME-READY\n");
    fflush(stdout);
    for (int tenth = 0; tenth < WARNING_WAIT_TENTHS && nvme_health_log(descriptor, log) && log[0] == 0; tenth++) usleep(100000);
    printf("NVMe health log after qom-set: critical warning 0x%02x\n", log[0]);
    report("NVME-WARNING", log[0] == NVME_WARNING_TEMPERATURE);
    errno = 0;
    scsi_t scsi = { 0 };
    report("NVME-NO-SG-IO", !scsi_run(descriptor, &scsi, 6, 0) && errno == ENOTTY);
    close(descriptor);
}

int main(void) {
    sata_checks();
    nvme_checks();
    printf("OCARINA-HEALTH-TEST-DONE\n");
    fflush(stdout);
    return 0;
}
