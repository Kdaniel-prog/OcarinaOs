/* distribution/userspace/install_test/install_test.c — the installer smoke test (docs/testing.md step 23): installs from the live ISO, then checks the installed system. */
#include "syscall.h"
#include <stddef.h>

#define SYSTEM_FORK            57
#define SYSTEM_EXECVE          59
#define SYSTEM_WAIT4           61
#define SYSTEM_KILL            62
#define SYSTEM_FSYNC           74
#define SYSTEM_STATFS          137
#define SYSTEM_SYNC            162
#define OPEN_WRITE_CREATE_TRUNCATE 01101   /* O_WRONLY | O_CREAT | O_TRUNC */
#define EXT4_MAGIC             0xEF53
#define SIGNAL_TERMINATE       15
#define INIT_PROCESS           1
#define FILE_MODE              0644
#define STATFS_BYTES           120
#define DISK_COUNT             2
#define FIRST_BOOT_PATH        "/mnt/target/install-first-boot.txt"
#define FIRST_BOOT_PATH_INSTALLED "/install-first-boot.txt"
#define SECOND_BOOT_PATH       "/install-second-boot.txt"
#define FIRST_BOOT_TEXT        "written during the installation session\n"
#define SECOND_BOOT_TEXT       "written by the installed system\n"
#define INSTALLER_PATH         "/sbin/ocarina-install"
#define READ_CAPACITY          128

static const char *const disks[DISK_COUNT] = { "/dev/vda", "/dev/nvme0n1" };

static int64_t statfs_type(const char *path) {
    uint64_t reply[STATFS_BYTES / sizeof(uint64_t)];
    return sc2(SYSTEM_STATFS, path, reply) < 0 ? -1 : (int64_t)reply[0];
}

static int file_write(const char *path, const char *text) {
    int64_t descriptor = sc3(SYS_open, path, OPEN_WRITE_CREATE_TRUNCATE, FILE_MODE);
    if (descriptor < 0) return -1;
    int result = sys_write((int)descriptor, text, str_len(text)) == (int64_t)str_len(text) && sc1(SYSTEM_FSYNC, descriptor) == 0 ? 0 : -1;
    sys_close((int)descriptor);
    return result;
}

static int file_has_text(const char *path, const char *text) {
    int64_t descriptor = sys_open(path, 0);
    if (descriptor < 0) return 0;
    char buffer[READ_CAPACITY];
    int64_t length = sys_read((int)descriptor, buffer, sizeof(buffer) - 1);
    sys_close((int)descriptor);
    if (length < 0) return 0;
    buffer[length] = '\0';
    return str_eq(buffer, text);
}

static void power_off(void) {
    sc0(SYSTEM_SYNC);
    sc2(SYSTEM_KILL, INIT_PROCESS, SIGNAL_TERMINATE);
    for (;;) sys_yield();
}

static const char *disk_find(void) {
    for (int index = 0; index < DISK_COUNT; index++) {
        int64_t descriptor = sys_open(disks[index], 0);
        if (descriptor < 0) continue;
        sys_close((int)descriptor);
        return disks[index];
    }
    return NULL;
}

static int installer_run(const char *disk) {
    int64_t child = sc0(SYSTEM_FORK);
    if (child < 0) return -1;
    if (child == 0) {
        const char *arguments[] = { INSTALLER_PATH, disk, NULL };
        const char *environment[] = { NULL };
        sc3(SYSTEM_EXECVE, INSTALLER_PATH, arguments, environment);
        sys_exit(127);
    }
    int status = -1;
    if (sc4(SYSTEM_WAIT4, child, &status, 0, NULL) != child) return -1;
    return status;
}

static void live_session(void) {
    serial_log("[install-test] live session: running the installer\n");
    const char *disk = disk_find();
    if (!disk) { serial_log("[install-test] FAIL: no target disk\n"); return; }
    if (installer_run(disk) != 0) { serial_log("[install-test] FAIL: the installer did not finish\n"); return; }
    serial_log("OCARINA-INSTALL-INSTALLER-OK\n");
    if (file_write(FIRST_BOOT_PATH, FIRST_BOOT_TEXT) < 0) { serial_log("[install-test] FAIL: cannot write to the new root\n"); return; }
    serial_log("OCARINA-INSTALL-FIRST-BOOT-FILE-OK\n");
    power_off();
}

static void installed_system(void) {
    serial_log("[install-test] installed system: root is ext4\n");
    serial_log(file_has_text(FIRST_BOOT_PATH_INSTALLED, FIRST_BOOT_TEXT) ? "OCARINA-INSTALL-PERSISTENT-FILE-OK\n" : "OCARINA-INSTALL-PERSISTENT-FILE-FAIL\n");
    serial_log(file_write(SECOND_BOOT_PATH, SECOND_BOOT_TEXT) == 0 ? "OCARINA-INSTALL-SECOND-BOOT-FILE-OK\n" : "OCARINA-INSTALL-SECOND-BOOT-FILE-FAIL\n");
    power_off();
}

void install_test_main(void);

void install_test_main(void) {
    if (statfs_type("/") == EXT4_MAGIC) installed_system();
    else live_session();
}
