/* Step 18: a panic log must survive the reboot in /sys/fs/pstore and be removable, then kexec must enter a new image (docs/testing.md). */
#define _GNU_SOURCE
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <linux/kexec.h>
#include <linux/reboot.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <unistd.h>

#define PSTORE_DIRECTORY   "/sys/fs/pstore"
#define MARKER_PATH        "/mnt/sda/crash-capture-marker"   /* written before the crash: a second empty boot is a failure */
#define PANIC_TEXT         "Kernel panic - not syncing: Fatal exception #PF Page Fault: kernel NULL pointer dereference"
#define RECORD_LIMIT       64
#define RECORD_BYTES_LIMIT 16384
#define DESTINATION        0x1000000UL
#define PAGE_BYTES         4096UL

static char record_names[RECORD_LIMIT][256];

/* Writes "OCARINA-KEXEC-OK\n" to COM1 with outb, then halts: position independent, no stack needed. */
static const unsigned char payload[] = {
    0x48, 0x8D, 0x35, 0x10, 0x00, 0x00, 0x00,   /* lea rsi, [rip + 16]: the message */
    0x66, 0xBA, 0xF8, 0x03,                     /* mov dx, 0x3F8 */
    0xAC,                                       /* lodsb */
    0x84, 0xC0,                                 /* test al, al */
    0x74, 0x03,                                 /* jz halt */
    0xEE,                                       /* out dx, al */
    0xEB, 0xF8,                                 /* jmp lodsb */
    0xFA, 0xF4, 0xEB, 0xFC,                     /* halt: cli; hlt; jmp halt */
    'O', 'C', 'A', 'R', 'I', 'N', 'A', '-', 'K', 'E', 'X', 'E', 'C', '-', 'O', 'K', '\n', 0,
};

static int failures;

static void fail(const char *what) {
    printf("OCARINA-CRASH-TEST-FAIL %s (errno %d)\n", what, errno);
    failures++;
}

static long kexec_load(unsigned long entry, unsigned long count, const struct kexec_segment *segments, unsigned long flags) {
    return syscall(SYS_kexec_load, entry, count, segments, flags);
}

static long reboot_command(unsigned int magic1, unsigned int command) {
    return syscall(SYS_reboot, magic1, LINUX_REBOOT_MAGIC2, command, NULL);
}

static void expect_error(long result, int expected, const char *what) {
    if (result != -1 || errno != expected) fail(what);
}

/* Reads one record; 1 when it holds the panic line. */
static int record_check(const char *name) {
    char path[512], text[RECORD_BYTES_LIMIT + 1];
    snprintf(path, sizeof(path), PSTORE_DIRECTORY "/%.255s", name);
    struct stat status;
    if (stat(path, &status) < 0 || !S_ISREG(status.st_mode) || (status.st_mode & 07777) != 0444) { fail("record is a 0444 file"); return 0; }
    int descriptor = open(path, O_RDONLY);
    if (descriptor < 0) { fail("record opens"); return 0; }
    ssize_t length = read(descriptor, text, RECORD_BYTES_LIMIT);
    close(descriptor);
    if (length <= 0 || length != status.st_size) { fail("record reads its full size"); return 0; }
    text[length] = '\0';
    if (strncmp(text, "Panic#", 6) != 0) fail("record starts with the kmsg dump header");
    printf("[crash-test] %s: %zd bytes\n", name, length);
    return strstr(text, PANIC_TEXT) != NULL;
}

static int record_list(void) {
    DIR *directory = opendir(PSTORE_DIRECTORY);
    if (!directory) { fail("open " PSTORE_DIRECTORY); return -1; }
    int count = 0;
    for (struct dirent *entry; (entry = readdir(directory)) && count < RECORD_LIMIT;) {
        if (strncmp(entry->d_name, "dmesg-", 6) == 0) snprintf(record_names[count++], sizeof(record_names[0]), "%.255s", entry->d_name);
    }
    closedir(directory);
    return count;
}

/* Number of records found; each is checked and then removed. */
static int pstore_check(void) {
    int count = record_list();
    if (count <= 0) return count;
    int panic_found = 0;
    for (int index = 0; index < count; index++) panic_found |= record_check(record_names[index]);
    if (!panic_found) fail("the panic line is in a record");
    else printf("OCARINA-PSTORE-READ-OK %s\n", record_names[0]);
    for (int index = 0; index < count; index++) {
        char path[512];
        snprintf(path, sizeof(path), PSTORE_DIRECTORY "/%.255s", record_names[index]);
        if (unlink(path) < 0) fail("unlink a record");
    }
    if (record_list() == 0) puts("OCARINA-PSTORE-ERASE-OK");
    else fail("records are gone after unlink");
    unlink(MARKER_PATH);
    return count;
}

static void crash(void) {
    if (access(MARKER_PATH, F_OK) == 0) { fail("a record after the crash"); return; }
    int marker = open(MARKER_PATH, O_WRONLY | O_CREAT, 0644);
    if (marker < 0 || fsync(marker) < 0) { fail("create the marker"); return; }
    close(marker);
    puts("[crash-test] " PSTORE_DIRECTORY " is empty: triggering a crash");
    int trigger = open("/proc/sysrq-trigger", O_WRONLY);
    if (trigger < 0) { fail("open /proc/sysrq-trigger"); return; }
    fail(write(trigger, "c", 1) < 0 ? "write /proc/sysrq-trigger" : "the crash returned");
}

static void kexec_errors(const struct kexec_segment *segment) {
    struct kexec_segment segments[KEXEC_SEGMENT_MAX + 1];
    for (int index = 0; index <= KEXEC_SEGMENT_MAX; index++) segments[index] = *segment;
    expect_error(reboot_command(LINUX_REBOOT_MAGIC1, LINUX_REBOOT_CMD_KEXEC), EINVAL, "reboot(KEXEC) without an image");
    expect_error(reboot_command(0x12345678u, LINUX_REBOOT_CMD_RESTART), EINVAL, "reboot with a wrong magic");
    expect_error(kexec_load(DESTINATION, KEXEC_SEGMENT_MAX + 1, segments, 0), EINVAL, "more than 16 segments");
    expect_error(kexec_load(DESTINATION, 1, segments, KEXEC_ARCH_386), EINVAL, "another architecture");
    expect_error(kexec_load(DESTINATION, 1, segments, KEXEC_PRESERVE_CONTEXT), EINVAL, "KEXEC_PRESERVE_CONTEXT");
    expect_error(kexec_load(DESTINATION, 1, segments, KEXEC_ON_CRASH), EADDRNOTAVAIL, "crash kernel without crashkernel=");
    expect_error(kexec_load(DESTINATION, 1, NULL, 0), EFAULT, "unreadable segment list");
    segments[0].mem = (const void *)(DESTINATION + 1);
    expect_error(kexec_load(DESTINATION, 1, segments, 0), EADDRNOTAVAIL, "unaligned destination");
    segments[0] = *segment;
    segments[0].bufsz = PAGE_BYTES + 1;
    expect_error(kexec_load(DESTINATION, 1, segments, 0), EINVAL, "buffer larger than the destination");
    segments[0] = *segment;
    segments[1].memsz = 2 * PAGE_BYTES;
    expect_error(kexec_load(DESTINATION, 2, segments, 0), EINVAL, "overlapping destinations");
    segments[1] = *segment;
    segments[0].buf = (const void *)8;
    expect_error(kexec_load(DESTINATION, 1, segments, 0), EFAULT, "unreadable segment data");
    if (kexec_load(DESTINATION, 1, segment, 0) != 0 || kexec_load(0, 0, NULL, 0) != 0) fail("load and unload");
    expect_error(reboot_command(LINUX_REBOOT_MAGIC1, LINUX_REBOOT_CMD_KEXEC), EINVAL, "reboot(KEXEC) after unload");
}

static void kexec_boot(void) {
    static unsigned char page[PAGE_BYTES] __attribute__((aligned(PAGE_BYTES)));
    memcpy(page, payload, sizeof(payload));
    struct kexec_segment segment = { page, sizeof(payload), (const void *)DESTINATION, PAGE_BYTES };
    kexec_errors(&segment);
    if (failures) return;
    puts("OCARINA-KEXEC-ERRNO-OK");
    if (kexec_load(DESTINATION, 1, &segment, KEXEC_ARCH_X86_64) != 0) { fail("kexec_load"); return; }
    puts("[crash-test] rebooting into the new image");
    reboot_command(LINUX_REBOOT_MAGIC1, LINUX_REBOOT_CMD_KEXEC);
    fail("reboot(KEXEC) returned");
}

int main(void) {
    setvbuf(stdout, NULL, _IONBF, 0);
    int records = pstore_check();
    if (records == 0) crash();
    else if (records > 0 && !failures) kexec_boot();
    return 1;
}
