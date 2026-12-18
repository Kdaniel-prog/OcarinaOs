/* kernel/vfs/mount/root_mount.c — switches "/" from the boot ramfs to the partition named by root=PARTUUID= (see docs/desktop/installer.md). */
#include "root_mount.h"
#include "disk_mount.h"
#include "vfs/cache/dentry.h"
#include "vfs/pseudo_filesystems/ramfs/ramfs.h"
#include "core/boot_parameters.h"
#include "hal/platform/serial.h"
#include <stddef.h>

#define ROOT_ARGUMENT           "root"
#define ROOT_PARTUUID_PREFIX    "PARTUUID="
#define GUID_TEXT_LENGTH        36
#define GUID_TEXT_DASH_FIRST    8
#define GUID_TEXT_DASH_SECOND   13
#define GUID_TEXT_DASH_THIRD    18
#define GUID_TEXT_DASH_FOURTH   23
#define GUID_LITTLE_ENDIAN_BYTES 8    /* the first three GUID fields are stored little endian */
#define ROOT_VALUE_CAPACITY     64
#define MOVED_DIRECTORY_MODE    (VFS_TYPE_DIR | 0755)

/* Virtual directories of the boot ramfs that stay visible after the switch. */
static const char *const moved_directories[] = { "sys", "dev", "proc", "run", "tmp", "mnt" };

static int hexadecimal_digit(char character) {
    if (character >= '0' && character <= '9') return character - '0';
    if (character >= 'a' && character <= 'f') return character - 'a' + 10;
    if (character >= 'A' && character <= 'F') return character - 'A' + 10;
    return -1;
}

static int guid_text_dash_at(int position) {
    return position == GUID_TEXT_DASH_FIRST || position == GUID_TEXT_DASH_SECOND ||
           position == GUID_TEXT_DASH_THIRD || position == GUID_TEXT_DASH_FOURTH;
}

/* Text "8-4-4-4-12" to the 16 bytes GPT stores: the first three fields are byte-swapped. */
static int guid_parse(const char *text, uint8_t guid[BLOCK_GUID_SIZE]) {
    uint8_t canonical[BLOCK_GUID_SIZE];
    int byte_count = 0;
    for (int position = 0; position < GUID_TEXT_LENGTH; position++) {
        if (guid_text_dash_at(position)) {
            if (text[position] != '-') return -1;
            continue;
        }
        int high = hexadecimal_digit(text[position]), low = hexadecimal_digit(text[position + 1]);
        if (high < 0 || low < 0) return -1;
        canonical[byte_count++] = (uint8_t)(high << 4 | low);
        position++;
    }
    if (text[GUID_TEXT_LENGTH] != '\0') return -1;
    static const uint8_t stored_order[GUID_LITTLE_ENDIAN_BYTES] = { 3, 2, 1, 0, 5, 4, 7, 6 };
    for (int byte = 0; byte < GUID_LITTLE_ENDIAN_BYTES; byte++) guid[byte] = canonical[stored_order[byte]];
    for (int byte = GUID_LITTLE_ENDIAN_BYTES; byte < BLOCK_GUID_SIZE; byte++) guid[byte] = canonical[byte];
    return 0;
}

static void root_failure(const char *reason, const char *value) {
    serial_puts("[VFS] root=");
    serial_puts(value);
    serial_puts(": ");
    serial_puts(reason);
    serial_puts(", staying on the boot ramfs\n");
}

/* An existing or new directory below "/", ready to carry a mount. */
static int mount_point_ensure(const char *path) {
    vnode_t *existing;
    if (vfs_lookup(path, &existing) == 0) { vnode_release(existing); return 0; }
    dentry_t *created;
    int result = vfs_create(path, MOVED_DIRECTORY_MODE, &created);
    if (result == 0) dentry_release(created);
    return result;
}

static void virtual_directories_move(void) {
    for (uint64_t index = 0; index < sizeof(moved_directories) / sizeof(moved_directories[0]); index++) {
        vnode_t *directory = ramfs_child(ramfs_root(), moved_directories[index]);
        if (!directory) continue;
        char path[ROOT_VALUE_CAPACITY] = "/";
        int length = 1;
        for (const char *name = moved_directories[index]; *name; name++) path[length++] = *name;
        path[length] = '\0';
        if (mount_point_ensure(path) < 0 || vfs_mount(path, directory) < 0) {
            serial_puts("[VFS] cannot move /");
            serial_puts(moved_directories[index]);
            serial_puts(" onto the new root\n");
        }
    }
}

void root_filesystem_mount(void) {
    char value[ROOT_VALUE_CAPACITY];
    if (boot_parameters_string(ROOT_ARGUMENT, value, sizeof(value)) < 0) return;
    const char *prefix = ROOT_PARTUUID_PREFIX, *text = value;
    while (*prefix && *text == *prefix) { prefix++; text++; }
    uint8_t guid[BLOCK_GUID_SIZE];
    if (*prefix || guid_parse(text, guid) < 0) return root_failure("only PARTUUID=<guid> is supported", value);
    block_device_t *device = block_device_find_by_partition_guid(guid);
    if (!device) return root_failure("no partition with that GUID", value);
    int result = disk_mount_at(device, "/", NULL);
    if (result == VFS_ERROR_INVALID) return root_failure("no known filesystem on the partition", value);
    if (result < 0) return root_failure("cannot mount it", value);
    virtual_directories_move();
    serial_puts("[VFS] root on ");
    serial_puts(device->name);
    serial_puts(" (");
    serial_puts(value);
    serial_puts(")\n");
}
