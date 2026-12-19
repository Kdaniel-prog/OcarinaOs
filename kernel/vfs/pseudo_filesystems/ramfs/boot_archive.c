/* kernel/vfs/pseudo_filesystems/ramfs/boot_archive.c — a cpio (newc) boot module unpacked into the ramfs, as Linux unpacks an initramfs (docs/kernel/filesystems.md#boot-archives). */
#include "boot_archive.h"
#include "ramfs.h"
#include "hal/platform/serial.h"
#include "lib/text/text.h"

#define HEADER_SIZE       110
#define MAGIC             "070701"
#define MAGIC_LENGTH      6
#define FIELD_DIGITS      8
#define FIELD_MODE        1             /* field numbers after the magic */
#define FIELD_FILE_SIZE   6
#define FIELD_NAME_SIZE   11
#define ALIGNMENT         4
#define MODE_TYPE_MASK    0170000u
#define MODE_DIRECTORY    0040000u
#define MODE_REGULAR      0100000u
#define MODE_SYMLINK      0120000u
#define LINK_TARGET_LIMIT 256
#define TRAILER           "TRAILER!!!"

static uint64_t aligned(uint64_t offset) {
    return (offset + ALIGNMENT - 1) & ~(uint64_t)(ALIGNMENT - 1);
}

/* One 8-digit hexadecimal header field; -1 when it holds anything else. */
static int64_t header_field(const char *header, int field) {
    const char *digits = header + MAGIC_LENGTH + field * FIELD_DIGITS;
    int64_t value = 0;
    for (int index = 0; index < FIELD_DIGITS; index++) {
        char digit = digits[index];
        int nibble = digit >= '0' && digit <= '9' ? digit - '0' : digit >= 'A' && digit <= 'F' ? digit - 'A' + 10
                   : digit >= 'a' && digit <= 'f' ? digit - 'a' + 10 : -1;
        if (nibble < 0) return -1;
        value = value << 4 | nibble;
    }
    return value;
}

/* The directory that holds path's last component, created on the way; name gets that component. */
static vnode_t *parent_directory(const char *path, char name[VFS_NAME_MAX + 1]) {
    vnode_t *directory = ramfs_root();
    while (directory) {
        while (*path == '/') path++;
        uint64_t length = 0;
        while (path[length] && path[length] != '/') length++;
        if (length == 0 || length > VFS_NAME_MAX) return NULL;
        for (uint64_t index = 0; index < length; index++) name[index] = path[index];
        name[length] = '\0';
        path += length;
        while (*path == '/') path++;
        if (!*path) return directory;
        vnode_t *child = ramfs_child(directory, name);
        directory = child ? child : ramfs_mkdir(directory, name);
    }
    return NULL;
}

static int entry_install(const char *path, uint32_t mode, const uint8_t *data, uint64_t size) {
    char name[VFS_NAME_MAX + 1];
    vnode_t *directory = parent_directory(path, name);
    if (!directory) return -1;
    switch (mode & MODE_TYPE_MASK) {
    case MODE_DIRECTORY:
        return ramfs_child(directory, name) || ramfs_mkdir(directory, name) ? 0 : -1;
    case MODE_REGULAR:
        return ramfs_create_bigfile(directory, name, data, size) ? 0 : -1;
    case MODE_SYMLINK: {
        char target[LINK_TARGET_LIMIT];
        if (size == 0 || size >= sizeof(target)) return -1;
        for (uint64_t index = 0; index < size; index++) target[index] = (char)data[index];
        target[size] = '\0';
        return ramfs_create_symlink(directory, name, target) == 0 ? 0 : -1;
    }
    default:
        return -1;
    }
}

int64_t boot_archive_install(const void *archive, uint64_t size) {
    const uint8_t *bytes = archive;
    uint64_t offset = 0;
    int64_t installed = 0;
    while (offset + HEADER_SIZE <= size) {
        const char *header = (const char *)bytes + offset;
        for (int index = 0; index < MAGIC_LENGTH; index++) if (header[index] != MAGIC[index]) return -1;
        int64_t mode = header_field(header, FIELD_MODE), file_size = header_field(header, FIELD_FILE_SIZE);
        int64_t name_size = header_field(header, FIELD_NAME_SIZE);
        uint64_t name_offset = offset + HEADER_SIZE;
        if (mode < 0 || file_size < 0 || name_size < 1 || name_offset + (uint64_t)name_size > size) return -1;
        const char *name = (const char *)bytes + name_offset;
        if (name[name_size - 1] != '\0') return -1;
        uint64_t data_offset = aligned(name_offset + (uint64_t)name_size);
        if (text_equal(name, TRAILER)) return installed;
        if (data_offset + (uint64_t)file_size > size) return -1;
        if (entry_install(name, (uint32_t)mode, bytes + data_offset, (uint64_t)file_size) < 0) {
            serial_puts("[VFS] archive: cannot install "); serial_puts(name); serial_puts("\n");
        } else {
            installed++;
        }
        offset = aligned(data_offset + (uint64_t)file_size);
    }
    return -1;
}
