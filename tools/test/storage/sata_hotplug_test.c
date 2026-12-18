/* SATA hot-plug test (glibc -static autostart of make test step 32, docs/testing.md): delete a mounted disk through sysfs, rescan the host, old handles stay dead. */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#define DISK_PATH            "/dev/sdb"
#define PARTITION_PATH       "/dev/sdb1"
#define MOUNTED_FILE         "/mnt/sdb1/data.bin"
#define DELETE_PATH          "/sys/block/sdb/device/delete"
#define SCAN_PATH            "/sys/class/scsi_host/host1/scan"
#define DISK_SYSFS_PATH      "/sys/block/sdb"
#define FILE_BYTES           (4 * 1024 * 1024)
#define UNCACHED_OFFSET      (3 * 1024 * 1024)   /* never read before the delete, so only the disk could supply it */
#define PAGE_BYTES           4096
#define SECTOR_BYTES         512
#define EXT4_MAGIC_OFFSET    (1024 + 56)
#define EXT4_MAGIC           0xEF53
#define PARTITION_OFFSET     (1024 * 1024)
#define WAIT_TENTHS          300

static void report(const char *name, int passed) {
    if (passed) printf("OCARINA-HOTPLUG-%s-OK\n", name);
    else printf("OCARINA-HOTPLUG-%s-FAIL (errno %d)\n", name, errno);
    fflush(stdout);
}

static uint8_t pattern_byte(uint64_t offset) { return (uint8_t)((offset / SECTOR_BYTES) * 7 + offset % 251 + 1); }

static int write_text(const char *path, const char *text) {
    int descriptor = open(path, O_WRONLY);
    if (descriptor < 0) return 0;
    ssize_t written = write(descriptor, text, strlen(text));
    close(descriptor);
    return written == (ssize_t)strlen(text);
}

/* Polls in tenths of a second: until path exists as another inode than old_inode (0: any), or until it is gone. */
static int wait_for_path(const char *path, int present, ino_t old_inode) {
    struct stat status;
    for (int tenth = 0; tenth < WAIT_TENTHS; tenth++) {
        int exists = stat(path, &status) == 0 && status.st_ino != old_inode;
        if (exists == present) return 1;
        usleep(100000);
    }
    return 0;
}

static int ext4_magic_at(int descriptor, off_t partition_offset) {
    uint16_t magic = 0;
    return pread(descriptor, &magic, sizeof(magic), partition_offset + EXT4_MAGIC_OFFSET) == sizeof(magic) && magic == EXT4_MAGIC;
}

int main(void) {
    struct stat disk_status, partition_status;
    uint8_t page[PAGE_BYTES];
    int found = wait_for_path(MOUNTED_FILE, 1, 0);
    int raw = open(DISK_PATH, O_RDWR), file = open(MOUNTED_FILE, O_RDWR);
    int opened = found && raw >= 0 && file >= 0 && stat(DISK_PATH, &disk_status) == 0 && stat(PARTITION_PATH, &partition_status) == 0 &&
                 pread(file, page, sizeof(page), 0) == sizeof(page) && page[0] == pattern_byte(0) && page[PAGE_BYTES - 1] == pattern_byte(PAGE_BYTES - 1);
    report("MOUNTED", opened);
    if (!opened) return 0;
    report("DELETE", write_text(DELETE_PATH, "1") && wait_for_path(DISK_SYSFS_PATH, 0, 0) && access(PARTITION_PATH, F_OK) != 0);
    errno = 0;
    int raw_failed = pread(raw, page, SECTOR_BYTES, 0) < 0 && errno == EIO;
    int file_failed = pread(file, page, sizeof(page), UNCACHED_OFFSET) < 0 && errno == EIO;
    int write_failed = pwrite(file, page, sizeof(page), 0) < 0 || fsync(file) != 0;
    report("OLD-HANDLES-EIO", raw_failed && file_failed && write_failed);
    report("RESCAN", write_text(SCAN_PATH, "- - -") && wait_for_path(DISK_PATH, 1, disk_status.st_ino) && wait_for_path(PARTITION_PATH, 1, partition_status.st_ino));
    int fresh = open(DISK_PATH, O_RDONLY);
    struct stat fresh_status;
    errno = 0;
    int old_still_dead = pread(raw, page, SECTOR_BYTES, 0) < 0 && errno == EIO;
    report("NEW-DISK", fresh >= 0 && fstat(fresh, &fresh_status) == 0 && fresh_status.st_rdev == disk_status.st_rdev &&
                       ext4_magic_at(fresh, PARTITION_OFFSET) && old_still_dead);
    printf("OCARINA-HOTPLUG-TEST-DONE\n");
    fflush(stdout);
    return 0;
}
