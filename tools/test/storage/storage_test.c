/* Storage smoke test (glibc -static, autostart of make test step 28): mounted disk removal and slot reuse. See docs/testing.md. */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mount.h>
#include <sys/stat.h>
#include <sys/sysmacros.h>
#include <unistd.h>

#define USB_DISK_PATH          "/dev/sdb"
#define USB_AUTOMOUNT_FILE     "/mnt/sdb/old.txt"
#define USB_MOUNT_POINT        "/mnt/storage-old"
#define USB_MOUNTED_FILE       USB_MOUNT_POINT "/old.txt"
#define USB_NEW_FILE_SUFFIX    "/created-after-unplug.txt"
#define OLD_FILE_BYTES         (4 * 1024 * 1024)
#define OLD_UNCACHED_OFFSET    (3 * 1024 * 1024)   /* never read before the unplug, so only the disk can supply it */
#define NEW_DISK_BYTES         (8 * 1024 * 1024)
#define SECTOR_BYTES           512
#define PAGE_BYTES             4096
#define WAIT_SECONDS           180
#define JOURNAL_COMMIT_SECONDS 6                   /* one jbd2 commit interval and a margin: a late write-back would land by then */

static void report(const char *name, int passed, const char *detail) {
    if (passed) printf("OCARINA-%s-OK\n", name);
    else printf("OCARINA-%s-FAIL: %s (errno %d)\n", name, detail, errno);
    fflush(stdout);
}

/* The byte the host wrote at offset of a pattern disk or file (tools/test/storage/make_storage_disks.sh). */
static uint8_t pattern_byte(uint64_t offset, uint8_t seed) {
    return (uint8_t)((offset / SECTOR_BYTES) * 7 + offset % 251 + seed);
}

static int pattern_matches(const uint8_t *data, uint64_t offset, uint64_t length, uint8_t seed) {
    for (uint64_t index = 0; index < length; index++)
        if (data[index] != pattern_byte(offset + index, seed)) return 0;
    return 1;
}

/* Waits until path exists as another node than old_inode (0: any node), so a fast unplug and re-plug is not missed. */
static int wait_for_new_node(const char *path, ino_t old_inode) {
    struct stat status;
    for (int second = 0; second < WAIT_SECONDS; second++) {
        if (stat(path, &status) == 0 && status.st_ino != old_inode) return 1;
        sleep(1);
    }
    return 0;
}

typedef struct {
    int    raw_descriptor;
    int    file_descriptor;
    char   mount_point[64];
    dev_t  device_number;
    ino_t  node;
} old_disk_t;

/* Opens the USB disk's node and a file on its ext4 volume, mounting it when the boot did not. */
static int old_disk_open(old_disk_t *disk) {
    if (!wait_for_new_node(USB_DISK_PATH, 0)) return 0;
    const char *file = USB_AUTOMOUNT_FILE;
    strcpy(disk->mount_point, "/mnt/sdb");
    if (access(file, F_OK) != 0) {
        if (mkdir(USB_MOUNT_POINT, 0755) != 0 && errno != EEXIST) return 0;
        if (mount(USB_DISK_PATH, USB_MOUNT_POINT, "ext4", 0, NULL) != 0) return 0;
        file = USB_MOUNTED_FILE;
        strcpy(disk->mount_point, USB_MOUNT_POINT);
    }
    struct stat status;
    disk->raw_descriptor = open(USB_DISK_PATH, O_RDWR);
    disk->file_descriptor = open(file, O_RDWR);
    if (disk->raw_descriptor < 0 || disk->file_descriptor < 0 || fstat(disk->raw_descriptor, &status) != 0) return 0;
    disk->device_number = status.st_rdev;
    disk->node = status.st_ino;
    static uint8_t page[PAGE_BYTES];
    return pread(disk->file_descriptor, page, PAGE_BYTES, 0) == PAGE_BYTES && pattern_matches(page, 0, PAGE_BYTES, 1);
}

/* Every path through the old handles must fail now: the raw node, an uncached file read, an fsync and a new file. */
static int old_handles_refused(const old_disk_t *disk) {
    static uint8_t page[PAGE_BYTES];
    memset(page, 0xEE, sizeof(page));
    int refused = pread(disk->raw_descriptor, page, SECTOR_BYTES, 0) < 0;
    refused = refused && pwrite(disk->raw_descriptor, page, SECTOR_BYTES, SECTOR_BYTES) < 0;
    refused = refused && pread(disk->file_descriptor, page, PAGE_BYTES, OLD_UNCACHED_OFFSET) < 0;
    int written = pwrite(disk->file_descriptor, page, PAGE_BYTES, 0) == PAGE_BYTES;
    refused = refused && (!written || fsync(disk->file_descriptor) != 0);
    char path[96];
    snprintf(path, sizeof(path), "%s%s", disk->mount_point, USB_NEW_FILE_SUFFIX);
    int created = open(path, O_WRONLY | O_CREAT | O_TRUNC, 0644);
    if (created >= 0) {
        refused = refused && (write(created, page, PAGE_BYTES) != PAGE_BYTES || fsync(created) != 0);
        close(created);
    }
    sync();
    return refused;
}

/* The disk now in the slot must hold exactly the host's pattern. */
static int new_disk_intact(dev_t old_device_number) {
    int descriptor = open(USB_DISK_PATH, O_RDONLY);
    struct stat status;
    if (descriptor < 0 || fstat(descriptor, &status) != 0 || status.st_rdev != old_device_number) return 0;
    static uint8_t chunk[64 * 1024];
    int intact = 1;
    for (uint64_t offset = 0; intact && offset < NEW_DISK_BYTES; offset += sizeof(chunk))
        intact = pread(descriptor, chunk, sizeof(chunk), (off_t)offset) == (ssize_t)sizeof(chunk) && pattern_matches(chunk, offset, sizeof(chunk), 2);
    close(descriptor);
    return intact;
}

static void removal_test(void) {
    old_disk_t disk = { -1, -1, "", 0, 0 };
    if (!old_disk_open(&disk)) { report("STORAGE-REMOVAL", 0, "USB disk or its ext4 file not ready"); return; }
    printf("OCARINA-STORAGE-UNPLUG-READY %u:%u\n", major(disk.device_number), minor(disk.device_number));
    fflush(stdout);
    if (!wait_for_new_node(USB_DISK_PATH, disk.node)) { report("STORAGE-REMOVAL", 0, "no unplug and re-plug"); return; }
    if (!old_handles_refused(&disk)) { report("STORAGE-REMOVAL", 0, "an old handle still reached a disk"); return; }
    sleep(JOURNAL_COMMIT_SECONDS);
    int intact = new_disk_intact(disk.device_number);
    close(disk.file_descriptor);
    close(disk.raw_descriptor);
    report("STORAGE-REMOVAL", intact && new_disk_intact(disk.device_number), "the new disk in the slot changed or got another number");
}

int main(void) {
    removal_test();
    printf("OCARINA-STORAGE-TEST-DONE\n");
    fflush(stdout);
    return 0;
}
