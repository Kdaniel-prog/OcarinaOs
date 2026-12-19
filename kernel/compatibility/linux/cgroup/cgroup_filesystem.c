/* kernel/compatibility/linux/cgroup/cgroup_filesystem.c — the cgroup2 filesystem at /sys/fs/cgroup and /proc/<pid>/cgroup; see docs/kernel/linux-abi.md ("cgroup v2"). */
#include "cgroup_internal.h"
#include "vfs/pseudo_filesystems/ramfs/ramfs.h"
#include "vfs/cache/dentry.h"
#include "vfs/vfs_lock.h"
#include "mm/heap/heap.h"
#include "hal/platform/serial.h"

#define DIRECTORY_PERMISSIONS  0755
#define READ_WRITE_PERMISSIONS 0644
#define READ_ONLY_PERMISSIONS  0444
#define WRITE_ONLY_PERMISSIONS 0200
#define TEXT_INITIAL_CAPACITY  256
#define COMMAND_MAXIMUM        4096                    /* kernfs takes at most a page per write */
#define READDIR_FIRST_FILE     2                       /* cursors 0 and 1 are "." and ".." */
#define READDIR_FIRST_CHILD    0x100000000ULL          /* then file positions, then child ids from here */
#define MOUNT_PATH             "/sys/fs/cgroup"
#define NO_CONTROLLER          CGROUP_CONTROLLER_COUNT
#define CGROUP2_SUPER_MAGIC    0x63677270u

/* An open name of an interface file; created by lookup, freed with its last reference. */
typedef struct cgroup_file_node {
    vnode_t              vnode;
    cgroup_t            *cgroup;   /* referenced */
    const cgroup_file_t *file;
} cgroup_file_node_t;

static vnode_ops_t directory_operations, file_operations;
static uint64_t next_inode_number = 1;

/* ── Text and parsing ────────────────────────────────────────────────── */

static int text_reserve(cgroup_text_t *text, uint64_t extra) {
    if (text->failed) return 0;
    if (text->length + extra < text->capacity) return 1;
    uint64_t capacity = text->capacity ? text->capacity : TEXT_INITIAL_CAPACITY;
    while (capacity <= text->length + extra) capacity *= 2;
    char *data = kmalloc(capacity);
    if (!data) { text->failed = 1; return 0; }
    if (text->length) memory_copy(data, text->data, text->length);
    kfree(text->data);
    text->data = data;
    text->capacity = capacity;
    return 1;
}

void cgroup_text_append(cgroup_text_t *text, const char *string) {
    uint64_t length = string_length(string);
    if (!text_reserve(text, length)) return;
    memory_copy(text->data + text->length, string, length);
    text->length += length;
}

void cgroup_text_append_decimal(cgroup_text_t *text, uint64_t value) {
    char digits[21];
    int position = (int)sizeof(digits) - 1;
    digits[position] = '\0';
    do { digits[--position] = (char)('0' + value % 10); value /= 10; } while (value);
    cgroup_text_append(text, &digits[position]);
}

void cgroup_text_append_limit(cgroup_text_t *text, uint64_t value) {
    if (value == CGROUP_LIMIT_MAXIMUM) cgroup_text_append(text, "max");
    else cgroup_text_append_decimal(text, value);
}

void cgroup_text_append_path(cgroup_text_t *text, const cgroup_t *cgroup, const cgroup_t *base) {
    const cgroup_t *ancestor = cgroup_common_ancestor(cgroup, base ? base : cgroup_root());
    uint32_t up = (base ? base->depth : 0) - ancestor->depth, count = cgroup->depth - ancestor->depth;
    if (!up && !count) { cgroup_text_append(text, "/"); return; }
    for (uint32_t level = 0; level < up; level++) cgroup_text_append(text, "/..");
    const cgroup_t **chain = kmalloc((count + 1) * sizeof(cgroup_t *));
    if (!chain) { text->failed = 1; return; }
    for (uint32_t index = count; index > 0; cgroup = cgroup->parent) chain[--index] = cgroup;
    for (uint32_t index = 0; index < count; index++) {
        cgroup_text_append(text, "/");
        cgroup_text_append(text, chain[index]->name_node.name);
    }
    kfree(chain);
}

static int is_space(char character) { return character == ' ' || character == '\t' || character == '\n'; }

char *cgroup_word_take(char **command) {
    while (is_space(**command)) (*command)++;
    char *word = *command;
    while (**command && !is_space(**command)) (*command)++;
    if (**command) *(*command)++ = '\0';
    return word;
}

int cgroup_parse_decimal(const char *string, uint64_t *value) {
    if (!*string) return -EINVAL;
    uint64_t result = 0;
    for (; *string; string++) {
        if (*string < '0' || *string > '9') return -EINVAL;
        uint64_t digit = (uint64_t)(*string - '0');
        if (result > (UINT64_MAX - digit) / 10) return -ERANGE;
        result = result * 10 + digit;
    }
    *value = result;
    return 0;
}

int cgroup_parse_limit(const char *string, uint64_t *value) {
    if (cgroup_name_compare(string, "max") == 0) { *value = CGROUP_LIMIT_MAXIMUM; return 0; }
    return cgroup_parse_decimal(string, value);
}

/* ── Interface files: the core files, then each controller's, in one numbering ── */

static const cgroup_file_t *file_by_position(uint32_t position, uint32_t *controller) {
    *controller = NO_CONTROLLER;
    if (position < cgroup_core_file_count) return &cgroup_core_files[position];
    position -= cgroup_core_file_count;
    for (uint32_t index = 0; index < CGROUP_CONTROLLER_COUNT; index++) {
        if (position < cgroup_controllers[index]->file_count) { *controller = index; return &cgroup_controllers[index]->files[position]; }
        position -= cgroup_controllers[index]->file_count;
    }
    return NULL;
}

static int file_visible(const cgroup_t *cgroup, const cgroup_file_t *file, uint32_t controller) {
    if ((file->flags & CGROUP_FILE_NOT_ON_ROOT) && !cgroup->parent) return 0;
    return controller == NO_CONTROLLER || (cgroup->controllers & (1u << controller));
}

/* The first visible file at *position or after it (a few dozen files at most), with *position updated. */
static const cgroup_file_t *file_visible_next(const cgroup_t *cgroup, uint32_t *position) {
    uint32_t controller;
    for (const cgroup_file_t *file; (file = file_by_position(*position, &controller)); (*position)++)
        if (file_visible(cgroup, file, controller)) return file;
    return NULL;
}

static const cgroup_file_t *file_named(const cgroup_t *cgroup, const char *name) {
    uint32_t position = 0;
    for (const cgroup_file_t *file; (file = file_visible_next(cgroup, &position)); position++)
        if (cgroup_name_compare(file->name, name) == 0) return file;
    return NULL;
}

int cgroup_file_name_reserved(const char *name) {
    uint32_t controller;
    for (uint32_t position = 0; ; position++) {
        const cgroup_file_t *file = file_by_position(position, &controller);
        if (!file) return 0;
        if (cgroup_name_compare(file->name, name) == 0) return 1;
    }
}

void cgroup_files_changed(cgroup_t *cgroup, const cgroup_controller_t *controller) {
    for (uint32_t index = 0; index < controller->file_count; index++)
        dentry_invalidate_child(&cgroup->directory, controller->files[index].name);
}

static uint16_t file_permissions(const cgroup_file_t *file) {
    if (file->show && file->write) return READ_WRITE_PERMISSIONS;
    return file->show ? READ_ONLY_PERMISSIONS : WRITE_ONLY_PERMISSIONS;
}

/* ── Directories ─────────────────────────────────────────────────────── */

void cgroup_directory_initialize(cgroup_t *cgroup) {
    vnode_t *directory = &cgroup->directory;
    directory->type         = VFS_TYPE_DIR;
    directory->permissions  = DIRECTORY_PERMISSIONS;
    directory->link_count   = 2;
    directory->inode_number = next_inode_number++;
    directory->ops          = &directory_operations;
    directory->private      = cgroup;
    directory->mount        = cgroup->parent ? cgroup_root()->directory.mount : NULL;
}

static int file_node_create(vnode_t *directory, const cgroup_file_t *file, vnode_t **out) {
    cgroup_t *cgroup = directory->private;
    int notifies = (file->flags & CGROUP_FILE_NOTIFIES) != 0;
    if (notifies && cgroup->notify_vnode[cgroup_file_slot(file)]) {   /* one live vnode per notifying file keeps inotify watches on it */
        vnode_retain(cgroup->notify_vnode[cgroup_file_slot(file)]);
        *out = cgroup->notify_vnode[cgroup_file_slot(file)];
        return 0;
    }
    cgroup_file_node_t *node = kmalloc(sizeof(cgroup_file_node_t));
    if (!node) return VFS_ERROR_NO_MEMORY;
    memory_set(node, 0, sizeof(cgroup_file_node_t));
    node->vnode.type         = VFS_TYPE_REG;
    node->vnode.permissions  = file_permissions(file);
    if (file->flags & CGROUP_FILE_DELEGATED) { node->vnode.uid = directory->uid; node->vnode.gid = directory->gid; }
    node->vnode.link_count   = 1;
    node->vnode.inode_number = next_inode_number++;
    node->vnode.ops          = &file_operations;
    node->vnode.private      = node;
    node->vnode.mount        = directory->mount;
    node->cgroup = directory->private;
    node->file   = file;
    cgroup_get(node->cgroup);
    if (notifies) cgroup->notify_vnode[cgroup_file_slot(file)] = &node->vnode;
    vnode_retain(&node->vnode);
    *out = &node->vnode;
    return 0;
}

static int lookup_locked(vnode_t *directory, const char *name, vnode_t **out) {
    cgroup_t *cgroup = directory->private;
    if (cgroup->removed) return VFS_ERROR_NOT_FOUND;
    cgroup_t *child = cgroup_child_find(cgroup, name);
    if (child) {
        vnode_retain(&child->directory);
        *out = &child->directory;
        return 0;
    }
    const cgroup_file_t *file = file_named(cgroup, name);
    return file ? file_node_create(directory, file, out) : VFS_ERROR_NOT_FOUND;
}

static int directory_lookup(vnode_t *directory, const char *name, vnode_t **out) {
    cgroup_lock_acquire();
    int result = lookup_locked(directory, name, out);
    cgroup_lock_release();
    return result;
}

static void entry_fill(vfs_directory_entry_t *entry, const char *name, uint16_t type, uint64_t inode_number) {
    uint32_t index = 0;
    for (; index < VFS_NAME_MAX && name[index]; index++) entry->name[index] = name[index];
    entry->name[index] = '\0';
    entry->type = type;
    entry->inode_number = inode_number;
}

static int readdir_locked(vnode_t *directory, uint64_t *cursor, vfs_directory_entry_t *entry) {
    cgroup_t *cgroup = directory->private;
    if (*cursor < READDIR_FIRST_FILE) {
        entry->name[0] = '.'; entry->name[1] = *cursor ? '.' : '\0'; entry->name[2] = '\0';
        entry->type = VFS_TYPE_DIR;
        entry->inode_number = directory->inode_number;
        (*cursor)++;
        return 1;
    }
    if (*cursor < READDIR_FIRST_CHILD) {
        uint32_t position = (uint32_t)(*cursor - READDIR_FIRST_FILE);
        const cgroup_file_t *file = file_visible_next(cgroup, &position);
        if (file) {
            entry_fill(entry, file->name, VFS_TYPE_REG, directory->inode_number + position + 1);
            *cursor = READDIR_FIRST_FILE + position + 1;
            return 1;
        }
        *cursor = READDIR_FIRST_CHILD;
    }
    uint32_t id = (uint32_t)(*cursor - READDIR_FIRST_CHILD);
    cgroup_t *child = cgroup->removed ? NULL : id_table_next(&cgroup->children_by_id, &id);
    if (!child) return 0;
    entry_fill(entry, child->name_node.name, VFS_TYPE_DIR, child->directory.inode_number);
    *cursor = READDIR_FIRST_CHILD + id + 1;
    return 1;
}

static int directory_readdir(vnode_t *directory, uint64_t *cursor, vfs_directory_entry_t *entry) {
    cgroup_lock_acquire();
    int result = readdir_locked(directory, cursor, entry);
    cgroup_lock_release();
    return result;
}

/* mkdir makes a cgroup; kernfs has no regular-file creation (EACCES). */
static int directory_create(vnode_t *directory, const char *name, uint32_t mode, vnode_t **out) {
    if ((mode & VFS_TYPE_MASK) != VFS_TYPE_DIR) return -EACCES;
    cgroup_t *made;
    cgroup_lock_acquire();
    int result = cgroup_make(directory->private, name, &made);
    if (result == 0) {
        vnode_retain(&made->directory);
        *out = &made->directory;
    }
    cgroup_lock_release();
    return result;
}

static int unlink_locked(vnode_t *directory, const char *name, int remove_directory) {
    cgroup_t *cgroup = directory->private;
    int is_cgroup = cgroup_child_find(cgroup, name) != NULL;
    if (!remove_directory) return is_cgroup ? VFS_ERROR_IS_DIRECTORY : -EPERM;
    if (!is_cgroup) return file_named(cgroup, name) ? VFS_ERROR_NOT_DIRECTORY : VFS_ERROR_NOT_FOUND;
    return cgroup_remove(cgroup, name);
}

static int directory_unlink(vnode_t *directory, const char *name, int remove_directory) {
    cgroup_lock_acquire();
    int result = unlink_locked(directory, name, remove_directory);
    cgroup_lock_release();
    return result;
}

/* Linux cgroup_rename through kernfs: only a cgroup moves, and not to another parent. */
static int rename_locked(vnode_t *old_directory, const char *old_name, vnode_t *new_directory, const char *new_name) {
    cgroup_t *parent = old_directory->private, *cgroup = cgroup_child_find(parent, old_name);
    if (!cgroup) return file_named(parent, old_name) ? -ENOTDIR : VFS_ERROR_NOT_FOUND;
    if (new_directory != old_directory) return -EIO;
    return cgroup_rename(cgroup, new_name);
}

static int directory_rename(vnode_t *old_directory, const char *old_name, vnode_t *new_directory, const char *new_name) {
    cgroup_lock_acquire();
    int result = rename_locked(old_directory, old_name, new_directory, new_name);
    cgroup_lock_release();
    return result;
}

/* chown and chmod of a cgroup directory move the delegation files with it: their cached names are dropped. */
static int directory_set_attributes(vnode_t *vnode, const vfs_attributes_t *attributes) {
    vnode->permissions = (uint16_t)(attributes->permissions & VFS_PERMISSION_BITS);
    vnode->flags |= VNODE_FLAG_MODE_SET;
    vnode->uid = attributes->uid;
    vnode->gid = attributes->gid;
    for (uint32_t index = 0; index < cgroup_core_file_count; index++)
        if (cgroup_core_files[index].flags & CGROUP_FILE_DELEGATED) dentry_invalidate_child(vnode, cgroup_core_files[index].name);
    return 0;
}

static void directory_release(vnode_t *vnode) {
    cgroup_lock_acquire();
    if (vnode_release_finish(vnode)) cgroup_directory_released(vnode->private);
    cgroup_lock_release();
}

static vnode_ops_t directory_operations = {
    .release = directory_release, .lookup = directory_lookup, .readdir = directory_readdir,
    .create = directory_create, .unlink = directory_unlink, .rename = directory_rename, .set_attributes = directory_set_attributes,
};

cgroup_t *cgroup_from_descriptor(int descriptor) {
    open_file_t *file = fd_get_current_reference(descriptor);
    if (!file) return NULL;
    cgroup_t *cgroup = file->vnode && file->vnode->ops == &directory_operations ? file->vnode->private : NULL;
    if (cgroup) cgroup_get(cgroup);
    open_file_release(file);
    return cgroup;
}

/* ── Interface file I/O ──────────────────────────────────────────────── */

static const file_operations_t notifying_operations;

/* kernfs_fop_open: write access needs a write handler, read access a show handler; a notifying file remembers what it saw. */
static int file_open(vnode_t *vnode, open_file_t *file) {
    const cgroup_file_node_t *node = vnode->private;
    uint32_t access = file->status_flags & O_ACCMODE;
    if (access != O_RDONLY && !node->file->write) return -EACCES;
    if (access != O_WRONLY && !node->file->show) return -EACCES;
    if (!(node->file->flags & CGROUP_FILE_NOTIFIES)) return 0;
    uint64_t *seen = kmalloc(sizeof(*seen));
    if (!seen) return -ENOMEM;
    *seen = __atomic_load_n(&node->cgroup->notify_generation[cgroup_file_slot(node->file)], __ATOMIC_ACQUIRE);
    file->private_data = seen;
    file->operations = &notifying_operations;
    return 0;
}

static int64_t text_copy(const cgroup_text_t *text, void *buffer, uint64_t offset, uint64_t length) {
    if (text->failed) return -ENOMEM;
    if (offset >= text->length) return 0;
    if (length > text->length - offset) length = text->length - offset;
    memory_copy(buffer, text->data + offset, length);
    return (int64_t)length;
}

/* Each read generates the whole text and returns the part at offset. */
static int64_t generated_read(void (*show)(cgroup_t *, cgroup_text_t *), cgroup_t *cgroup, void *buffer,
                              const uint64_t range[2]) {
    cgroup_text_t text = { 0 };
    cgroup_lock_acquire();
    show(cgroup, &text);
    cgroup_lock_release();
    int64_t result = text_copy(&text, buffer, range[0], range[1]);
    kfree(text.data);
    return result;
}

static int64_t file_read(vnode_t *vnode, void *buffer, uint64_t offset, uint64_t length) {
    cgroup_file_node_t *node = vnode->private;
    if (!node->file->show) return -EACCES;
    const uint64_t range[2] = { offset, length };
    return generated_read(node->file->show, node->cgroup, buffer, range);
}

/* The VFS lock ranks before the cgroup lock and is held here because the command may drop cached names. */
static int command_run(const cgroup_file_node_t *node, char *command) {
    if (node->file->flags & CGROUP_FILE_LOCKS_ITSELF) return node->file->write(node->cgroup, command);
    vfs_lock_acquire();
    cgroup_lock_acquire();
    int result = node->file->write(node->cgroup, command);
    cgroup_lock_release();
    vfs_lock_release();
    return result;
}

/* One write is one command, stripped of surrounding whitespace like Linux strstrip. */
static int64_t file_write(vnode_t *vnode, const void *buffer, uint64_t offset, uint64_t length) {
    (void)offset;
    cgroup_file_node_t *node = vnode->private;
    if (!node->file->write) return -EACCES;
    if (length > COMMAND_MAXIMUM) length = COMMAND_MAXIMUM;
    char *command = kmalloc(length + 1);
    if (!command) return -ENOMEM;
    memory_copy(command, buffer, length);
    uint64_t end = length, start = 0;
    while (end && is_space(command[end - 1])) end--;
    while (start < end && is_space(command[start])) start++;
    command[end] = '\0';
    int result = command_run(node, command + start);
    kfree(command);
    return result < 0 ? result : (int64_t)length;
}

/* Shells open with O_TRUNC; interface files ignore it, as on Linux. */
static int file_truncate(vnode_t *vnode, uint64_t size) { (void)vnode; (void)size; return 0; }

/* cgroup_notify takes a reference to notify_vnode under the cgroup lock, so the release decides under it too. */
static void file_release(vnode_t *vnode) {
    cgroup_lock_acquire();
    cgroup_file_node_t *node = vnode_release_finish(vnode) ? vnode->private : NULL;
    if (node) {
        cgroup_notify_slot_t slot = cgroup_file_slot(node->file);
        if (node->cgroup->notify_vnode[slot] == vnode) node->cgroup->notify_vnode[slot] = NULL;
        cgroup_put(node->cgroup);
    }
    cgroup_lock_release();
    kfree(node);
}

/* A delegation file already has the directory's owner; asking for the same ownership succeeds, anything else is EPERM. */
static int file_set_attributes(vnode_t *vnode, const vfs_attributes_t *attributes) {
    const cgroup_file_node_t *node = vnode->private;
    int unchanged = attributes->uid == vnode->uid && attributes->gid == vnode->gid && attributes->permissions == vnode->permissions;
    return (node->file->flags & CGROUP_FILE_DELEGATED) && unchanged ? 0 : -EPERM;
}

static vnode_ops_t file_operations = {
    .open = file_open, .release = file_release, .read = file_read, .write = file_write, .truncate = file_truncate,
    .set_attributes = file_set_attributes,
};

/* kernfs notify: a change since the file last read from offset 0 makes it POLLPRI | POLLERR; the wake-up comes from the cgroup. */
static int64_t notifying_read(open_file_t *file, void *buffer, uint64_t count) {
    const cgroup_file_node_t *node = file->vnode->private;
    if (file->position == 0) *(uint64_t *)file->private_data = __atomic_load_n(&node->cgroup->notify_generation[cgroup_file_slot(node->file)], __ATOMIC_ACQUIRE);
    int64_t result = vfs_read(file->vnode, buffer, file->position, count);
    if (result > 0) file->position += (uint64_t)result;
    return result;
}

static int notifying_poll(open_file_t *file, poll_table_t *table) {
    const cgroup_file_node_t *node = file->vnode->private;
    poll_wait(table, &node->cgroup->event_waiters);
    int changed = *(uint64_t *)file->private_data != __atomic_load_n(&node->cgroup->notify_generation[cgroup_file_slot(node->file)], __ATOMIC_ACQUIRE);
    return POLLIN | (changed ? POLLPRI | POLLERR : 0);
}

static void notifying_release(open_file_t *file) {
    kfree(file->private_data);
    vnode_file_release(file);
}

static const file_operations_t notifying_operations = { .read = notifying_read, .poll = notifying_poll, .release = notifying_release };

/* ── /proc/<pid>/cgroup and the mount ─────────────────────────────────── */

static void self_cgroup_show(cgroup_t *cgroup, cgroup_text_t *text) {
    cgroup_text_append(text, "0::");
    linux_process_t *process = linux_current_process();
    cgroup_text_append_path(text, cgroup, process ? cgroup_namespace_root(process) : NULL);
    cgroup_text_append(text, "\n");
}

/* The unified hierarchy's line only ("0::/path"), as on a cgroup2-only Linux. */
int64_t cgroup_process_read(struct linux_process *process, void *buffer, uint64_t offset, uint64_t length) {
    const uint64_t range[2] = { offset, length };
    cgroup_lock_acquire();
    cgroup_t *cgroup = process->cgroup ? process->cgroup : cgroup_root();
    cgroup_get(cgroup);
    cgroup_lock_release();
    int64_t result = generated_read(self_cgroup_show, cgroup, buffer, range);
    cgroup_put(cgroup);
    return result;
}

void cgroup_filesystem_initialize(cgroup_t *root) {
    vnode_t *system_directory = ramfs_child(ramfs_root(), "sys");
    vnode_t *filesystem_directory = system_directory ? ramfs_child(system_directory, "fs") : NULL;
    if (system_directory && !filesystem_directory) filesystem_directory = ramfs_mkdir(system_directory, "fs");
    if (!filesystem_directory || !ramfs_mkdir(filesystem_directory, "cgroup") || vfs_mount(MOUNT_PATH, &root->directory) < 0) {
        serial_puts("[cgroup] cannot mount cgroup2 at " MOUNT_PATH "\n");
        return;
    }
    vfs_mount_describe(&root->directory, "cgroup2", CGROUP2_SUPER_MAGIC);
    serial_puts("[cgroup] cgroup2 mounted at " MOUNT_PATH "\n");
}
