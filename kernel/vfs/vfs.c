#include "vfs.h"
#include "serial.h"
#include "mm/heap.h"
#include "page_cache.h"
#include "cpu/spinlock.h"
#include <stddef.h>

#define WALK_DEPTH_MAX          64
#define SYMLINK_FOLLOW_MAX      40
#define ROOT_DEVICE_NUMBER      1
#define NAME_CACHE_ENTRIES      512     /* power of two; allocated on the first insert */
#define NAME_CACHE_NAME_MAXIMUM 31      /* longer names are looked up uncached */

static mount_t  mount_table[VFS_MOUNT_MAX];
static int      mount_count = 0;
static vnode_t *root_vnode  = NULL;

void vfs_init(void) {
    mount_count = 0;
    serial_puts("[VFS] Virtual filesystem initialized.\n");
}

static void string_copy(char *destination, const char *source, int capacity) {
    int index = 0;
    while (source[index] && index < capacity - 1) { destination[index] = source[index]; index++; }
    destination[index] = '\0';
}

static int string_length(const char *text) {
    int length = 0;
    while (text[length]) length++;
    return length;
}

/* ── Name cache: (directory, name) -> child, see docs/filesystems.md ── */

typedef struct name_cache_entry {
    vnode_t  *directory;
    vnode_t  *child;
    uint32_t  generation;
    char      name[NAME_CACHE_NAME_MAXIMUM + 1];
} name_cache_entry_t;

static name_cache_entry_t *name_cache;
static uint32_t            name_cache_generation = 1;     /* entries of older generations are invalid */
static spinlock_t          name_cache_lock = SPINLOCK_INITIALIZER;

static name_cache_entry_t *name_cache_slot(const vnode_t *directory, const char *name) {
    uint64_t hash = (uint64_t)(uintptr_t)directory * 0x9E3779B97F4A7C15ULL;
    for (const char *character = name; *character; character++) hash = (hash ^ (uint8_t)*character) * 0x100000001B3ULL;
    return &name_cache[(hash >> 32) & (NAME_CACHE_ENTRIES - 1)];
}

static int names_equal(const char *left, const char *right) {
    while (*left && *left == *right) { left++; right++; }
    return *left == *right;
}

static vnode_t *name_cache_find(vnode_t *directory, const char *name) {
    vnode_t *child = NULL;
    uint64_t flags = spinlock_acquire_save(&name_cache_lock);
    if (name_cache) {
        name_cache_entry_t *entry = name_cache_slot(directory, name);
        if (entry->directory == directory && entry->generation == name_cache_generation && names_equal(entry->name, name))
            child = entry->child;
    }
    spinlock_release_restore(&name_cache_lock, flags);
    return child;
}

/* generation is the value read before the filesystem lookup: a rename or unlink since then makes the result stale. */
static void name_cache_insert(vnode_t *directory, const char *name, vnode_t *child, uint32_t generation) {
    if (string_length(name) > NAME_CACHE_NAME_MAXIMUM) return;
    if (!name_cache) {
        name_cache_entry_t *table = kmalloc(NAME_CACHE_ENTRIES * sizeof(name_cache_entry_t));
        if (!table) return;
        for (uint64_t index = 0; index < NAME_CACHE_ENTRIES * sizeof(name_cache_entry_t); index++) ((uint8_t *)table)[index] = 0;
        uint64_t flags = spinlock_acquire_save(&name_cache_lock);
        if (!name_cache) { name_cache = table; table = NULL; }
        spinlock_release_restore(&name_cache_lock, flags);
        kfree(table);
    }
    uint64_t flags = spinlock_acquire_save(&name_cache_lock);
    if (generation == name_cache_generation) {
        name_cache_entry_t *entry = name_cache_slot(directory, name);
        entry->directory = directory;
        entry->child = child;
        entry->generation = generation;
        string_copy(entry->name, name, NAME_CACHE_NAME_MAXIMUM + 1);
    }
    spinlock_release_restore(&name_cache_lock, flags);
}

static uint32_t name_cache_current_generation(void) { return __atomic_load_n(&name_cache_generation, __ATOMIC_ACQUIRE); }

/* Unlink and rename may free vnodes or move names, so every cached entry is dropped at once. */
static void name_cache_invalidate(void) {
    uint64_t flags = spinlock_acquire_save(&name_cache_lock);
    if (++name_cache_generation == 0) {
        name_cache_generation = 1;
        if (name_cache) for (uint64_t index = 0; index < NAME_CACHE_ENTRIES; index++) name_cache[index].directory = NULL;
    }
    spinlock_release_restore(&name_cache_lock, flags);
}

static vnode_t *cross_mounts(vnode_t *vn) {
    for (int index = 0; index < mount_count; index++) {
        if (mount_table[index].covered == vn) { vn = mount_table[index].root; index = -1; }
    }
    return vn;
}

/* Walks an absolute path. parent_mode stops before the last component and copies it to last_name. */
static int walk(const char *path, int follow_final, int parent_mode, vnode_t **out, char *last_name) {
    if (!root_vnode) return VFS_ERROR_NOT_FOUND;
    if (path[0] != '/') return VFS_ERROR_INVALID;
    if (string_length(path) >= VFS_PATH_MAX) return VFS_ERROR_NAME_TOO_LONG;

    char *work   = kmalloc(VFS_PATH_MAX * 2);
    char *target = kmalloc(VFS_PATH_MAX);
    if (!work || !target) { kfree(work); kfree(target); return VFS_ERROR_NO_MEMORY; }
    string_copy(work, path, VFS_PATH_MAX * 2);

    vnode_t *stack[WALK_DEPTH_MAX];
    int depth = 0, links_followed = 0, result = 0;
    stack[0] = root_vnode;
    char *position = work;

    for (;;) {
        while (*position == '/') position++;
        if (!*position) {
            if (parent_mode) result = VFS_ERROR_EXISTS;
            break;
        }
        char *component = position;
        while (*position && *position != '/') position++;
        int component_length = (int)(position - component);
        char *rest = position;
        while (*rest == '/') rest++;
        int is_last = (*rest == '\0');
        if (component_length > VFS_NAME_MAX) { result = VFS_ERROR_NAME_TOO_LONG; break; }

        char name[VFS_NAME_MAX + 1];
        for (int index = 0; index < component_length; index++) name[index] = component[index];
        name[component_length] = '\0';

        if (parent_mode && is_last) {
            string_copy(last_name, name, VFS_NAME_MAX + 1);
            break;
        }
        if (component_length == 1 && name[0] == '.') continue;
        if (component_length == 2 && name[0] == '.' && name[1] == '.') {
            if (depth > 0) depth--;
            continue;
        }

        vnode_t *directory = stack[depth];
        if (directory->type != VFS_TYPE_DIR) { result = VFS_ERROR_NOT_DIRECTORY; break; }
        if (!directory->ops || !directory->ops->lookup) { result = VFS_ERROR_NOT_FOUND; break; }
        vnode_t *child = name_cache_find(directory, name);
        if (!child) {
            uint32_t generation = name_cache_current_generation();
            result = directory->ops->lookup(directory, name, &child);
            if (result < 0) break;
            name_cache_insert(directory, name, child, generation);
        }
        child = cross_mounts(child);

        if (child->type == VFS_TYPE_LNK && (!is_last || follow_final)) {
            if (++links_followed > SYMLINK_FOLLOW_MAX) { result = VFS_ERROR_LOOP; break; }
            int64_t target_length = vfs_readlink(child, target, VFS_PATH_MAX - 1);
            if (target_length < 0) { result = (int)target_length; break; }
            target[target_length] = '\0';
            int rest_length = string_length(rest);
            if (target_length + 1 + rest_length >= VFS_PATH_MAX) { result = VFS_ERROR_NAME_TOO_LONG; break; }
            /* New work string = target + "/" + rest; rest lives inside work, so move it first. */
            for (int index = rest_length; index >= 0; index--) work[target_length + 1 + index] = rest[index];
            for (int index = 0; index < target_length; index++) work[index] = target[index];
            work[target_length] = '/';
            if (target[0] == '/') depth = 0;
            position = work;
            continue;
        }
        if (depth + 1 >= WALK_DEPTH_MAX) { result = VFS_ERROR_NAME_TOO_LONG; break; }
        stack[++depth] = child;
    }

    if (result == 0) *out = stack[depth];
    kfree(work);
    kfree(target);
    return result;
}

int vfs_lookup(const char *path, vnode_t **out)           { return walk(path, 1, 0, out, NULL); }
int vfs_lookup_no_follow(const char *path, vnode_t **out) { return walk(path, 0, 0, out, NULL); }
int vfs_lookup_parent(const char *path, vnode_t **directory, char *last_name) {
    return walk(path, 1, 1, directory, last_name);
}

int vfs_mount(const char *path, vnode_t *root) {
    if (mount_count >= VFS_MOUNT_MAX) return VFS_ERROR_NO_SPACE;
    vnode_t *covered = NULL;
    if (!(path[0] == '/' && path[1] == '\0')) {
        int result = vfs_lookup(path, &covered);
        if (result < 0) return result;
        if (covered->type != VFS_TYPE_DIR) return VFS_ERROR_NOT_DIRECTORY;
    }
    mount_t *mount = &mount_table[mount_count];
    string_copy(mount->path, path, VFS_PATH_MAX);
    mount->covered       = covered;
    mount->root          = root;
    mount->device_number = ROOT_DEVICE_NUMBER + (uint32_t)mount_count;
    mount_count++;
    root->mount = mount;
    if (!covered) root_vnode = root;

    serial_puts("[VFS] Mounted ");
    serial_puts(path);
    serial_puts("\n");
    return 0;
}

int vfs_mount_count(void) { return mount_count; }
const mount_t *vfs_mount_at(int index) { return &mount_table[index]; }

uint32_t vfs_device_number(const vnode_t *vn) {
    return vn->mount ? vn->mount->device_number : ROOT_DEVICE_NUMBER;
}

int vfs_open(const char *path, int flags, vnode_t **out) {
    vnode_t *vn = NULL;
    int result = vfs_lookup(path, &vn);
    if (result < 0) return result;
    if (vn->ops && vn->ops->open) {
        result = vn->ops->open(vn, flags);
        if (result < 0) return result;
    }
    *out = vn;
    return 0;
}

void vfs_retain(vnode_t *vn) {
    if (vn->ops && vn->ops->open) vn->ops->open(vn, VFS_O_RDONLY);
}

void vfs_close(vnode_t *vn) {
    if (vn && vn->ops && vn->ops->close) vn->ops->close(vn);
}

int64_t vfs_read(vnode_t *vn, void *buffer, uint64_t offset, uint64_t length) {
    if (vn->type == VFS_TYPE_DIR) return VFS_ERROR_IS_DIRECTORY;
    if (!vn->ops || !vn->ops->read) return VFS_ERROR_BAD_FILE;
    return vn->ops->read(vn, buffer, offset, length);
}

int64_t vfs_write(vnode_t *vnode, const void *buffer, uint64_t offset, uint64_t length) {
    if (vnode->type == VFS_TYPE_DIR) return VFS_ERROR_IS_DIRECTORY;
    if (!vnode->ops || !vnode->ops->write) return VFS_ERROR_BAD_FILE;
    int64_t written = vnode->ops->write(vnode, buffer, offset, length);
    if (written > 0 && vnode->ops->read_page == page_cache_read_page) page_cache_invalidate(vnode, offset, (uint64_t)written);
    return written;
}

int vfs_readdir(vnode_t *dir, uint64_t *cursor, vfs_directory_entry_t *entry) {
    if (dir->type != VFS_TYPE_DIR) return VFS_ERROR_NOT_DIRECTORY;
    if (!dir->ops || !dir->ops->readdir) return 0;
    return dir->ops->readdir(dir, cursor, entry);
}

int vfs_create(const char *path, uint32_t mode, vnode_t **out) {
    vnode_t *directory;
    char name[VFS_NAME_MAX + 1];
    int result = vfs_lookup_parent(path, &directory, name);
    if (result < 0) return result;
    if (directory->type != VFS_TYPE_DIR) return VFS_ERROR_NOT_DIRECTORY;
    if (!directory->ops || !directory->ops->create) return VFS_ERROR_READ_ONLY;
    vnode_t *created = NULL;
    result = directory->ops->create(directory, name, mode, &created);
    if (result == 0 && out) *out = created;
    return result;
}

int vfs_unlink(const char *path, int remove_directory) {
    vnode_t *directory;
    char name[VFS_NAME_MAX + 1];
    int result = vfs_lookup_parent(path, &directory, name);
    if (result < 0) return result;
    if (!directory->ops || !directory->ops->unlink) return VFS_ERROR_READ_ONLY;
    result = directory->ops->unlink(directory, name, remove_directory);
    name_cache_invalidate();
    return result;
}

int vfs_rename(const char *old_path, const char *new_path) {
    vnode_t *old_directory, *new_directory;
    char old_name[VFS_NAME_MAX + 1], new_name[VFS_NAME_MAX + 1];
    int result = vfs_lookup_parent(old_path, &old_directory, old_name);
    if (result < 0) return result;
    result = vfs_lookup_parent(new_path, &new_directory, new_name);
    if (result < 0) return result;
    if (!old_directory->ops || !old_directory->ops->rename) return VFS_ERROR_READ_ONLY;
    if (old_directory->ops != new_directory->ops) return VFS_ERROR_CROSS_DEVICE;
    result = old_directory->ops->rename(old_directory, old_name, new_directory, new_name);
    name_cache_invalidate();
    return result;
}

int vfs_symlink(const char *target, const char *path) {
    vnode_t *directory;
    char name[VFS_NAME_MAX + 1];
    int result = vfs_lookup_parent(path, &directory, name);
    if (result < 0) return result;
    if (!directory->ops || !directory->ops->symlink) return VFS_ERROR_READ_ONLY;
    return directory->ops->symlink(directory, name, target);
}

int64_t vfs_readlink(vnode_t *vn, char *buffer, uint64_t size) {
    if (vn->type != VFS_TYPE_LNK) return VFS_ERROR_INVALID;
    if (!vn->ops || !vn->ops->readlink) return VFS_ERROR_INVALID;
    return vn->ops->readlink(vn, buffer, size);
}

int vfs_truncate(vnode_t *vnode, uint64_t size) {
    if (vnode->type == VFS_TYPE_DIR) return VFS_ERROR_IS_DIRECTORY;
    if (!vnode->ops || !vnode->ops->truncate) return VFS_ERROR_INVALID;
    uint64_t old_size = vnode->size;
    int result = vnode->ops->truncate(vnode, size);
    if (result == 0 && size < old_size && vnode->ops->read_page == page_cache_read_page)
        page_cache_invalidate(vnode, size, old_size - size);
    return result;
}

int vfs_sync(vnode_t *vn) {
    if (!vn->ops || !vn->ops->sync) return 0;
    return vn->ops->sync(vn);
}

int vfs_sync_all(void) {
    int result = 0;
    for (int index = 0; index < mount_count; index++) {
        int mount_result = vfs_sync(mount_table[index].root);
        if (mount_result < 0) result = mount_result;
    }
    return result;
}

int vfs_path_join(const char *base, const char *path, char *out) {
    int length = 0;
    const char *sources[2] = { path[0] == '/' ? "" : base, path };
    out[length++] = '/';
    for (int part = 0; part < 2; part++) {
        const char *cursor = sources[part];
        while (*cursor) {
            while (*cursor == '/') cursor++;
            if (!*cursor) break;
            const char *start = cursor;
            while (*cursor && *cursor != '/') cursor++;
            int component_length = (int)(cursor - start);
            if (component_length == 1 && start[0] == '.') continue;
            if (component_length == 2 && start[0] == '.' && start[1] == '.') {
                while (length > 1 && out[length - 1] != '/') length--;
                if (length > 1) length--;
                continue;
            }
            if (length + component_length + 2 >= VFS_PATH_MAX) return VFS_ERROR_NAME_TOO_LONG;
            if (out[length - 1] != '/') out[length++] = '/';
            for (int index = 0; index < component_length; index++) out[length++] = start[index];
        }
    }
    out[length] = '\0';
    return 0;
}
