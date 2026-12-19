/* distribution/installer/system.h — the Linux system calls the installer uses, as raw wrappers (no libc). */
#pragma once
#include "syscall.h"

#define SYSTEM_READ            0
#define SYSTEM_WRITE           1
#define SYSTEM_OPEN            2
#define SYSTEM_CLOSE           3
#define SYSTEM_LSTAT           6
#define SYSTEM_IOCTL           16
#define SYSTEM_PREAD           17
#define SYSTEM_PWRITE          18
#define SYSTEM_FSYNC           74
#define SYSTEM_MKDIR           83
#define SYSTEM_CHMOD           90
#define SYSTEM_SYMLINK         88
#define SYSTEM_READLINK        89
#define SYSTEM_SYNC            162
#define SYSTEM_MOUNT           165
#define SYSTEM_UMOUNT2         166
#define SYSTEM_SWAPON          167
#define SYSTEM_GETDENTS        217
#define SYSTEM_CLOCK_GETTIME   228
#define SYSTEM_GETRANDOM       318
#define SYSTEM_KILL            62

#define OPEN_READ_ONLY         0
#define OPEN_WRITE_ONLY        1
#define OPEN_READ_WRITE        2
#define OPEN_CREATE            0x40
#define OPEN_TRUNCATE          0x200
#define OPEN_DIRECTORY         0x10000

#define FILE_TYPE_MASK         0xF000
#define FILE_TYPE_DIRECTORY    0x4000
#define FILE_TYPE_REGULAR      0x8000
#define FILE_TYPE_SYMLINK      0xA000
#define FILE_PERMISSION_MASK   07777

#define ERROR_EXISTS           17

/* struct stat of x86_64 Linux. */
typedef struct {
    uint64_t device, inode, link_count;
    uint32_t mode, user, group, padding;
    uint64_t special_device;
    int64_t  size, block_size, block_count;
    int64_t  access_time[2], modification_time[2], change_time[2];
    int64_t  reserved[3];
} file_status_t;

/* struct linux_dirent64 header; the name follows. */
typedef struct {
    uint64_t inode;
    int64_t  next_offset;
    uint16_t record_length;
    uint8_t  type;
    char     name[];
} directory_record_t;

static inline int64_t system_open(const char *path, int flags, int mode) { return sc3(SYSTEM_OPEN, path, flags, mode); }
static inline int64_t system_close(int descriptor) { return sc1(SYSTEM_CLOSE, descriptor); }
static inline int64_t system_read(int descriptor, void *buffer, uint64_t length) { return sc3(SYSTEM_READ, descriptor, buffer, length); }
static inline int64_t system_write(int descriptor, const void *buffer, uint64_t length) { return sc3(SYSTEM_WRITE, descriptor, buffer, length); }
static inline int64_t system_pread(int descriptor, void *buffer, uint64_t length, uint64_t offset) { return sc4(SYSTEM_PREAD, descriptor, buffer, length, offset); }
static inline int64_t system_pwrite(int descriptor, const void *buffer, uint64_t length, uint64_t offset) { return sc4(SYSTEM_PWRITE, descriptor, buffer, length, offset); }
static inline int64_t system_ioctl(int descriptor, uint64_t request, void *argument) { return sc3(SYSTEM_IOCTL, descriptor, request, argument); }
static inline int64_t system_fsync(int descriptor) { return sc1(SYSTEM_FSYNC, descriptor); }
static inline int64_t system_mkdir(const char *path, int mode) { return sc2(SYSTEM_MKDIR, path, mode); }
static inline int64_t system_chmod(const char *path, int mode) { return sc2(SYSTEM_CHMOD, path, mode); }
static inline int64_t system_symlink(const char *target, const char *path) { return sc2(SYSTEM_SYMLINK, target, path); }
static inline int64_t system_readlink(const char *path, char *buffer, uint64_t capacity) { return sc3(SYSTEM_READLINK, path, buffer, capacity); }
static inline int64_t system_lstat(const char *path, file_status_t *status) { return sc2(SYSTEM_LSTAT, path, status); }
static inline int64_t system_getdents(int descriptor, void *buffer, uint64_t capacity) { return sc3(SYSTEM_GETDENTS, descriptor, buffer, capacity); }
static inline int64_t system_mount(const char *source, const char *target, const char *type) { return sc5(SYSTEM_MOUNT, source, target, type, 0, 0); }
static inline int64_t system_umount(const char *target) { return sc2(SYSTEM_UMOUNT2, target, 0); }
static inline int64_t system_swapon(const char *path) { return sc2(SYSTEM_SWAPON, path, 0); }
static inline int64_t system_getrandom(void *buffer, uint64_t length) { return sc3(SYSTEM_GETRANDOM, buffer, length, 0); }
static inline int64_t system_kill(int process, int signal) { return sc2(SYSTEM_KILL, process, signal); }
static inline void system_sync(void) { sc0(SYSTEM_SYNC); }
