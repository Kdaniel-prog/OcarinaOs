/* kernel/linux/cgroup_filesystem.c — the cgroup2 filesystem at /sys/fs/cgroup and /proc/self/cgroup; see docs/linux-abi.md ("cgroup v2"). */
#include "cgroup_internal.h"
#include "../../kernel/vfs/ramfs.h"
#include "../../kernel/vfs/dentry.h"
#include "../../kernel/mm/heap.h"
#include "platform/serial.h"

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

void cgroup_text_append_path(cgroup_text_t *text, const cgroup_t *cgroup) {
    if (!cgroup->parent) { cgroup_text_append(text, "/"); return; }
    const cgroup_t **chain = kmalloc(cgroup->depth * sizeof(cgroup_t *));
    if (!chain) { text->failed = 1; return; }
    uint32_t count = 0;
    for (const cgroup_t *level = cgroup; level->parent; level = level->parent) chain[count++] = level;
    while (count) {
        cgroup_text_append(text, "/");
        cgroup_text_append(text, chain[--count]->name_node.name);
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
    cgroup_file_node_t *node = kmalloc(sizeof(cgroup_file_node_t));
    if (!node) return VFS_ERROR_NO_MEMORY;
    memory_set(node, 0, sizeof(cgroup_file_node_t));
    node->vnode.type         = VFS_TYPE_REG;
    node->vnode.permissions  = file_permissions(file);
    node->vnode.link_count   = 1;
    node->vnode.inode_number = next_inode_number++;
    node->vnode.ops          = &file_operations;
    node->vnode.private      = node;
    node->vnode.mount        = directory->mount;
    node->cgroup = directory->private;
    node->file   = file;
    cgroup_get(node->cgroup);
    vnode_retain(&node->vnode);
    *out = &node->vnode;
    return 0;
}

static int directory_lookup(vnode_t *directory, const char *name, vnode_t **out) {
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

static void entry_fill(vfs_directory_entry_t *entry, const char *name, uint16_t type, uint64_t inode_number) {
    uint32_t index = 0;
    for (; index < VFS_NAME_MAX && name[index]; index++) entry->name[index] = name[index];
    entry->name[index] = '\0';
    entry->type = type;
    entry->inode_number = inode_number;
}

static int directory_readdir(vnode_t *directory, uint64_t *cursor, vfs_directory_entry_t *entry) {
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

/* mkdir makes a cgroup; kernfs has no regular-file creation (EACCES). */
static int directory_create(vnode_t *directory, const char *name, uint32_t mode, vnode_t **out) {
    if ((mode & VFS_TYPE_MASK) != VFS_TYPE_DIR) return -EACCES;
    cgroup_t *made;
    int result = cgroup_make(directory->private, name, &made);
    if (result < 0) return result;
    vnode_retain(&made->directory);
    *out = &made->directory;
    return 0;
}

static int directory_unlink(vnode_t *directory, const char *name, int remove_directory) {
    cgroup_t *cgroup = directory->private;
    int is_cgroup = cgroup_child_find(cgroup, name) != NULL;
    if (!remove_directory) return is_cgroup ? VFS_ERROR_IS_DIRECTORY : -EPERM;
    if (!is_cgroup) return file_named(cgroup, name) ? VFS_ERROR_NOT_DIRECTORY : VFS_ERROR_NOT_FOUND;
    return cgroup_remove(cgroup, name);
}

static void directory_release(vnode_t *vnode) {
    if (vnode_release_finish(vnode)) cgroup_directory_released(vnode->private);
}

static vnode_ops_t directory_operations = {
    .release = directory_release, .lookup = directory_lookup, .readdir = directory_readdir,
    .create = directory_create, .unlink = directory_unlink,
};

cgroup_t *cgroup_from_descriptor(int descriptor) {
    open_file_t *file = fd_get(linux_current_process()->files, descriptor);
    if (!file || !file->vnode || file->vnode->ops != &directory_operations) return NULL;
    return file->vnode->private;
}

/* ── Interface file I/O ──────────────────────────────────────────────── */

/* kernfs_fop_open: write access needs a write handler, read access a show handler. */
static int file_open(vnode_t *vnode, open_file_t *file) {
    const cgroup_file_t *interface = ((cgroup_file_node_t *)vnode->private)->file;
    uint32_t access = file->status_flags & O_ACCMODE;
    if (access != O_RDONLY && !interface->write) return -EACCES;
    if (access != O_WRONLY && !interface->show) return -EACCES;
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
    show(cgroup, &text);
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
    int result = node->file->write(node->cgroup, command + start);
    kfree(command);
    return result < 0 ? result : (int64_t)length;
}

/* Shells open with O_TRUNC; interface files ignore it, as on Linux. */
static int file_truncate(vnode_t *vnode, uint64_t size) { (void)vnode; (void)size; return 0; }

static void file_release(vnode_t *vnode) {
    if (!vnode_release_finish(vnode)) return;
    cgroup_file_node_t *node = vnode->private;
    cgroup_put(node->cgroup);
    kfree(node);
}

static vnode_ops_t file_operations = {
    .open = file_open, .release = file_release, .read = file_read, .write = file_write, .truncate = file_truncate,
};

/* ── /proc/self/cgroup and the mount ─────────────────────────────────── */

static void self_cgroup_show(cgroup_t *cgroup, cgroup_text_t *text) {
    cgroup_text_append(text, "0::");
    cgroup_text_append_path(text, cgroup);
    cgroup_text_append(text, "\n");
}

/* The unified hierarchy's line only ("0::/path"), as on a cgroup2-only Linux. */
static int64_t self_cgroup_read(vnode_t *vnode, void *buffer, uint64_t offset, uint64_t length) {
    (void)vnode;
    linux_process_t *process = linux_current_process();
    const uint64_t range[2] = { offset, length };
    return generated_read(self_cgroup_show, process ? process->cgroup : cgroup_root(), buffer, range);
}

static vnode_ops_t self_cgroup_operations = { .read = self_cgroup_read };

void cgroup_filesystem_initialize(cgroup_t *root) {
    vnode_t *system_directory = ramfs_child(ramfs_root(), "sys");
    vnode_t *filesystem_directory = system_directory ? ramfs_child(system_directory, "fs") : NULL;
    if (system_directory && !filesystem_directory) filesystem_directory = ramfs_mkdir(system_directory, "fs");
    if (!filesystem_directory || !ramfs_mkdir(filesystem_directory, "cgroup") || vfs_mount(MOUNT_PATH, &root->directory) < 0) {
        serial_puts("[cgroup] cannot mount cgroup2 at " MOUNT_PATH "\n");
        return;
    }
    vnode_t *proc_directory = ramfs_child(ramfs_root(), "proc");
    vnode_t *self_directory = proc_directory ? ramfs_child(proc_directory, "self") : NULL;
    if (self_directory) ramfs_create_node(self_directory, "cgroup", VFS_TYPE_REG, &self_cgroup_operations, NULL);
    serial_puts("[cgroup] cgroup2 mounted at " MOUNT_PATH " (controllers: cpu pids)\n");
}
