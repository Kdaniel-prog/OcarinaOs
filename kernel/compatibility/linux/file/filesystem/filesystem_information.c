/* kernel/compatibility/linux/file/filesystem/filesystem_information.c — statfs, fstatfs, /proc/self/mountinfo and /proc/mounts; see docs/kernel/linux-abi.md ("statfs and mounts"). */
#include "filesystem_information.h"
#include "compatibility/linux/process/task.h"
#include "vfs/pseudo_filesystems/ramfs/ramfs.h"
#include "vfs/cache/dentry.h"
#include "lib/text/text.h"
#include "block/block.h"
#include "mm/heap/heap.h"

#define LISTING_CAPACITY        (VFS_MOUNT_MAX * (VFS_PATH_MAX + 256))
#define MOUNT_FLAG_NOSUID       2          /* ST_NOSUID */
#define MOUNT_FLAG_NODEV        4
#define MOUNT_FLAG_NOEXEC       8
#define MOUNT_FLAG_RELATIME     0x1000
#define MOUNT_IDENTIFIER_FIRST  22         /* Linux numbers the first mounts after the early boot ones */

/* Pseudo filesystems are nosuid, nodev and noexec like Linux kernfs; the flags show in statfs and in the options. */
static int pseudo_filesystem(const mount_t *mount) { return text_equal(mount->filesystem_type, "cgroup2"); }

int64_t linux_mount_flags(const mount_t *mount) {
    if (!mount) return 0;
    return pseudo_filesystem(mount) ? MOUNT_FLAG_NOSUID | MOUNT_FLAG_NODEV | MOUNT_FLAG_NOEXEC | MOUNT_FLAG_RELATIME : MOUNT_FLAG_RELATIME;
}

/* ── /proc/self/mountinfo and /proc/mounts ───────────────────────────── */

static int parent_index_of(const mount_t *mount) {
    const mount_t *parent = mount->covered && mount->covered->vnode->mount ? mount->covered->vnode->mount : mount;
    return vfs_mount_index(parent);
}

/* The mount source as Linux shows it: the device node of a volume, the type of a pseudo filesystem, else "none". */
static void source_append(text_t *text, const mount_t *mount) {
    if (mount->device) {
        text_append(text, "/dev/");
        text_append(text, mount->device->name);
    } else text_append(text, pseudo_filesystem(mount) ? mount->filesystem_type : "none");
}

static void options_append(text_t *text, const mount_t *mount) {
    text_append(text, "rw");
    if (pseudo_filesystem(mount)) text_append(text, ",nosuid,nodev,noexec");
    text_append(text, ",relatime");
}

static void mountinfo_line(text_t *text, const mount_t *mount) {
    text_append_decimal(text, MOUNT_IDENTIFIER_FIRST + (uint64_t)vfs_mount_index(mount));
    text_append_character(text, ' ');
    text_append_decimal(text, MOUNT_IDENTIFIER_FIRST + (uint64_t)parent_index_of(mount));
    text_append(text, " 0:");
    text_append_decimal(text, mount->device_number);
    text_append(text, " / ");
    text_append(text, mount->path);
    text_append_character(text, ' ');
    options_append(text, mount);
    text_append(text, " - ");
    text_append(text, mount->filesystem_type);
    text_append_character(text, ' ');
    source_append(text, mount);
    text_append(text, " rw\n");
}

static void mounts_line(text_t *text, const mount_t *mount) {
    source_append(text, mount);
    text_append_character(text, ' ');
    text_append(text, mount->path);
    text_append_character(text, ' ');
    text_append(text, mount->filesystem_type);
    text_append_character(text, ' ');
    options_append(text, mount);
    text_append(text, " 0 0\n");
}

static int64_t listing_read(void (*line)(text_t *, const mount_t *), void *buffer, uint64_t offset, uint64_t length) {
    char *content = kmalloc(LISTING_CAPACITY);
    if (!content) return -ENOMEM;
    text_t text = { content, 0, LISTING_CAPACITY, 0 };
    for (int index = 0; index < vfs_mount_count(); index++) if (vfs_mount_at(index)) line(&text, vfs_mount_at(index));
    int64_t result = 0;
    if (offset < text.length) {
        if (length > text.length - offset) length = text.length - offset;
        memory_copy(buffer, content + offset, length);
        result = (int64_t)length;
    }
    kfree(content);
    return result;
}

int64_t linux_mountinfo_read(void *buffer, uint64_t offset, uint64_t length) {
    return listing_read(mountinfo_line, buffer, offset, length);
}

static int64_t mounts_read(vnode_t *vnode, void *buffer, uint64_t offset, uint64_t length) {
    (void)vnode;
    return listing_read(mounts_line, buffer, offset, length);
}

static vnode_ops_t mounts_operations    = { .read = mounts_read };

void linux_filesystem_information_initialize(vnode_t *proc_directory) {
    ramfs_create_node(proc_directory, "mounts", VFS_TYPE_REG, &mounts_operations, NULL);
}
