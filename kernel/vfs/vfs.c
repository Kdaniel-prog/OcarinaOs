#include "vfs/cache/dentry.h"
#include "notify.h"
#include "hal/platform/serial.h"
#include "mm/heap/heap.h"
#include "vfs/cache/page_cache.h"
#include "vfs/pseudo_filesystems/ramfs/ramfs.h"
#include "vfs/vfs_lock.h"
#include "sched/kernel_lock.h"
#include <stddef.h>

#define SYMLINK_FOLLOW_MAX      40
#define ROOT_DEVICE_NUMBER      1
#define RAMFS_MAGIC             0x858458f6u
#define DEFAULT_DIRECTORY_PERMISSIONS 0755
#define DEFAULT_FILE_PERMISSIONS      0644
#define DEFAULT_DEVICE_PERMISSIONS    0666
#define DEFAULT_LINK_PERMISSIONS      0777
#define DEFAULT_OTHER_PERMISSIONS     0600

static mount_t    mount_table[VFS_MOUNT_MAX];
static int        mount_count = 0;
static dentry_t  *root_dentry = NULL;
static const vfs_access_control_t *access_control = NULL;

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

/* ── Operation locks ─────────────────────────────────────────────────── */

typedef enum { OPERATION_UNDER_VFS_LOCK, OPERATION_UNDER_KERNEL_LOCK, OPERATION_LOCKS_ITSELF } operation_lock_t;

int vfs_operation_begin(const vnode_t *vnode) {
    if (vnode->ops && vnode->ops->locks_itself) return OPERATION_LOCKS_ITSELF;
    if (vnode->ops && vnode->ops->lock_free) {
        vfs_lock_acquire();
        return OPERATION_UNDER_VFS_LOCK;
    }
    kernel_lock_acquire();
    return OPERATION_UNDER_KERNEL_LOCK;
}

void vfs_operation_end(int lock_taken) {
    if (lock_taken == OPERATION_UNDER_KERNEL_LOCK) kernel_lock_release();
    else if (lock_taken == OPERATION_UNDER_VFS_LOCK) vfs_lock_release();
}

/* ── Vnode references ────────────────────────────────────────────────── */

void vnode_retain(vnode_t *vnode) { __atomic_add_fetch(&vnode->reference_count, 1, __ATOMIC_RELAXED); }

/* A release operation may sleep on its volume lock; the pending flag keeps a second one from starting meanwhile. */
void vnode_release(vnode_t *vnode) {
    if (!vnode || __atomic_sub_fetch(&vnode->reference_count, 1, __ATOMIC_ACQ_REL)) return;
    if (!vnode->ops || !vnode->ops->release) return;
    int kernel = vfs_operation_begin(vnode);
    if (!(vnode->flags & VNODE_FLAG_RELEASE_PENDING)) {
        vnode->flags |= VNODE_FLAG_RELEASE_PENDING;
        if (vnode->ops->page == page_cache_shared_page) page_cache_write_back(vnode);
        vnode->ops->release(vnode);
    }
    vfs_operation_end(kernel);
}

int vnode_writable_mapping_claim(vnode_t *vnode) {
    int32_t count = __atomic_load_n(&vnode->writable_mappings, __ATOMIC_RELAXED);
    do {
        if (count < 0) return 0;
    } while (!__atomic_compare_exchange_n(&vnode->writable_mappings, &count, count + 1, 1, __ATOMIC_ACQ_REL, __ATOMIC_RELAXED));
    return 1;
}

void vnode_writable_mapping_release(vnode_t *vnode) { __atomic_sub_fetch(&vnode->writable_mappings, 1, __ATOMIC_RELEASE); }

int vnode_writable_mappings_deny(vnode_t *vnode) {
    int32_t none = 0;
    return __atomic_compare_exchange_n(&vnode->writable_mappings, &none, -1, 0, __ATOMIC_ACQ_REL, __ATOMIC_RELAXED);
}

int vnode_release_finish(vnode_t *vnode) {
    vnode->flags &= (uint16_t)~VNODE_FLAG_RELEASE_PENDING;
    return __atomic_load_n(&vnode->reference_count, __ATOMIC_ACQUIRE) == 0;
}

/* ── Access control ──────────────────────────────────────────────────── */

void vfs_set_access_control(const vfs_access_control_t *control) { access_control = control; }

int vfs_permission(const vnode_t *vnode, int mask) {
    return access_control ? access_control->permission(vnode, mask) : 0;
}

static int may_delete(const vnode_t *directory, const vnode_t *victim) {
    return access_control ? access_control->may_delete(directory, victim) : 0;
}

uint32_t vfs_vnode_mode(const vnode_t *vnode) {
    if (vnode->permissions || (vnode->flags & VNODE_FLAG_MODE_SET)) return vnode->type | vnode->permissions;
    switch (vnode->type) {
    case VFS_TYPE_DIR: return VFS_TYPE_DIR | DEFAULT_DIRECTORY_PERMISSIONS;
    case VFS_TYPE_LNK: return VFS_TYPE_LNK | DEFAULT_LINK_PERMISSIONS;
    case VFS_TYPE_CHR: return VFS_TYPE_CHR | DEFAULT_DEVICE_PERMISSIONS;
    case VFS_TYPE_REG: return VFS_TYPE_REG | DEFAULT_FILE_PERMISSIONS;
    default:           return vnode->type | DEFAULT_OTHER_PERMISSIONS;
    }
}

static int attributes_settable(const vnode_t *vnode) {
    return (vnode->ops && vnode->ops->set_attributes) || !vnode->mount;
}

static int attributes_apply(vnode_t *vnode, const vfs_attributes_t *attributes) {
    if (vnode->ops && vnode->ops->set_attributes) {
        int kernel = vfs_operation_begin(vnode);
        int result = vnode->ops->set_attributes(vnode, attributes);
        vfs_operation_end(kernel);
        return result;
    }
    if (!attributes_settable(vnode)) return VFS_ERROR_NOT_PERMITTED;
    vfs_lock_acquire();
    vnode->permissions = (uint16_t)(attributes->permissions & VFS_PERMISSION_BITS);
    vnode->flags |= VNODE_FLAG_MODE_SET;
    vnode->uid = attributes->uid;
    vnode->gid = attributes->gid;
    vfs_lock_release();
    return 0;
}

int vfs_set_attributes(vnode_t *vnode, const vfs_attributes_t *attributes) {
    if ((vnode->seals & VNODE_SEAL_EXEC) && ((attributes->permissions ^ vnode->permissions) & 0111)) return VFS_ERROR_NOT_PERMITTED;
    int result = attributes_apply(vnode, attributes);
    if (result == 0) vfs_notify_vnode(vnode, VFS_NOTIFY_ATTRIB);
    return result;
}

/* Linux inode_init_owner: the caller's fsuid, the fsgid or the group of a set-group-ID directory. */
static vfs_attributes_t new_node_owner(const vnode_t *directory, uint32_t mode) {
    vfs_attributes_t owner = { .permissions = mode & VFS_PERMISSION_BITS, .uid = 0, .gid = 0 };
    if (access_control) access_control->new_owner(directory, mode & VFS_TYPE_MASK, &owner);
    return owner;
}

/* Filesystems create nodes owned by root; a different owner is stored where the filesystem keeps owners. */
static int owner_apply(vnode_t *created, const vfs_attributes_t *owner) {
    if ((created->uid == owner->uid && created->gid == owner->gid) || !attributes_settable(created)) return 0;
    vfs_attributes_t attributes = { .permissions = created->permissions, .uid = owner->uid, .gid = owner->gid };
    return vfs_set_attributes(created, &attributes);
}

/* ── Path walk over the dentry cache ─────────────────────────────────── */

/* Positive child with a reference; misses become negative dentries except in case-insensitive directories. */
static int lookup_child(dentry_t *parent, const char *name, dentry_t **out) {
    dentry_t *child = dentry_cache_find(parent, name);
    if (!child) {
        vnode_t *directory = parent->vnode;
        uint32_t generation = dentry_generation();
        vnode_t *vnode = NULL;
        int kernel = vfs_operation_begin(directory);
        int result = directory->ops->lookup(directory, name, &vnode);
        vfs_operation_end(kernel);
        if (result < 0 && (result != VFS_ERROR_NOT_FOUND || (directory->flags & (VNODE_FLAG_CASE_INSENSITIVE | VNODE_FLAG_UNCACHED_NAMES)))) return result;
        child = dentry_cache_find(parent, name);
        if (child) {
            vnode_release(vnode);
        } else {
            child = dentry_allocate(parent, name, vnode);
            if (!child) { vnode_release(vnode); return VFS_ERROR_NO_MEMORY; }
            if (!(directory->flags & VNODE_FLAG_UNCACHED_NAMES) && generation == dentry_generation()) dentry_hash(child);
        }
    }
    if (!child->vnode) { dentry_release(child); return VFS_ERROR_NOT_FOUND; }
    *out = child;
    return 0;
}

static int mount_live(const mount_t *mount) { return mount->root && !mount->detached; }

static const mount_t *mount_covering(const vnode_t *vnode) {
    for (int index = 0; index < mount_count; index++)
        if (mount_live(&mount_table[index]) && mount_table[index].covered && mount_table[index].covered->vnode == vnode)
            return &mount_table[index];
    return NULL;
}

static dentry_t *cross_mounts(dentry_t *dentry) {
    const mount_t *mount;
    while ((mount = mount_covering(dentry->vnode))) {
        dentry_retain(mount->root);
        dentry_release(dentry);
        dentry = mount->root;
    }
    return dentry;
}

static int follow(vnode_t *link, dentry_t **target) {
    int kernel = vfs_operation_begin(link);
    int result = link->ops->follow(link, target);
    vfs_operation_end(kernel);
    return result;
}

/* Walks an absolute path under the VFS lock; a non-NULL last_name stops before the last component and copies it there. */
static int walk_locked(const char *path, int follow_final, dentry_t **out, char *last_name) {
    int parent_mode = last_name != NULL;
    if (!root_dentry) return VFS_ERROR_NOT_FOUND;
    if (path[0] != '/') return VFS_ERROR_INVALID;
    if (string_length(path) >= VFS_PATH_MAX) return VFS_ERROR_NAME_TOO_LONG;

    char *work   = kmalloc(VFS_PATH_MAX * 2);
    char *target = kmalloc(VFS_PATH_MAX);
    if (!work || !target) { kfree(work); kfree(target); return VFS_ERROR_NO_MEMORY; }
    string_copy(work, path, VFS_PATH_MAX * 2);

    int links_followed = 0, result = 0;
    dentry_t *current = root_dentry;
    dentry_retain(current);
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

        vnode_t *directory = current->vnode;
        if (directory->type != VFS_TYPE_DIR) { result = VFS_ERROR_NOT_DIRECTORY; break; }
        if ((result = vfs_permission(directory, VFS_MAY_EXEC)) < 0) break;
        if (parent_mode && is_last) {
            string_copy(last_name, name, VFS_NAME_MAX + 1);
            break;
        }
        if (component_length == 1 && name[0] == '.') continue;
        if (component_length == 2 && name[0] == '.' && name[1] == '.') {
            dentry_t *parent = current->parent;
            if (parent) { dentry_retain(parent); dentry_release(current); current = parent; }
            continue;
        }
        if (!directory->ops || !directory->ops->lookup) { result = VFS_ERROR_NOT_FOUND; break; }
        dentry_t *child;
        result = lookup_child(current, name, &child);
        if (result < 0) break;
        child = cross_mounts(child);

        if (child->vnode->type == VFS_TYPE_LNK && (!is_last || follow_final) && child->vnode->ops && child->vnode->ops->follow) {
            dentry_t *target_dentry = NULL;
            result = ++links_followed > SYMLINK_FOLLOW_MAX ? VFS_ERROR_LOOP : follow(child->vnode, &target_dentry);
            dentry_release(child);
            if (result == 0 && !is_last) { dentry_release(target_dentry); result = VFS_ERROR_NOT_DIRECTORY; }
            if (result < 0) break;
            dentry_release(current);
            current = target_dentry;
            continue;
        }
        if (child->vnode->type == VFS_TYPE_LNK && (!is_last || follow_final)) {
            int64_t target_length = ++links_followed > SYMLINK_FOLLOW_MAX ? VFS_ERROR_LOOP
                                                                           : vfs_readlink(child->vnode, target, VFS_PATH_MAX - 1);
            dentry_release(child);
            if (target_length < 0) { result = (int)target_length; break; }
            target[target_length] = '\0';
            int rest_length = string_length(rest);
            if (target_length + 1 + rest_length >= VFS_PATH_MAX) { result = VFS_ERROR_NAME_TOO_LONG; break; }
            /* New work string = target + "/" + rest, built in target first because rest lives inside work. */
            target[target_length] = '/';
            for (int index = 0; index <= rest_length; index++) target[target_length + 1 + index] = rest[index];
            for (int index = 0; index <= target_length + rest_length; index++) work[index] = target[index];
            work[target_length + 1 + rest_length] = '\0';
            if (target[0] == '/') {
                dentry_retain(root_dentry);
                dentry_release(current);
                current = root_dentry;
            }
            position = work;
            continue;
        }
        dentry_release(current);
        current = child;
    }

    if (result == 0) *out = current;
    else dentry_release(current);
    kfree(work);
    kfree(target);
    return result;
}

static int walk(const char *path, int follow_final, dentry_t **out, char *last_name) {
    vfs_lock_acquire();
    int result = walk_locked(path, follow_final, out, last_name);
    vfs_lock_release();
    return result;
}

int vfs_lookup_dentry(const char *path, int follow_final, dentry_t **out) { return walk(path, follow_final, out, NULL); }

static int lookup_vnode(const char *path, int follow_final, vnode_t **out) {
    dentry_t *dentry;
    vfs_lock_acquire();
    int result = walk_locked(path, follow_final, &dentry, NULL);
    if (result == 0) {
        vnode_retain(dentry->vnode);
        *out = dentry->vnode;
        dentry_release(dentry);
    }
    vfs_lock_release();
    return result;
}

int vfs_lookup(const char *path, vnode_t **out)           { return lookup_vnode(path, 1, out); }
int vfs_lookup_no_follow(const char *path, vnode_t **out) { return lookup_vnode(path, 0, out); }

/* An unmounted slot is reused, so the table and st_dev numbers stay small. */
static int mount_slot_free(void) {
    for (int index = 0; index < mount_count; index++) if (!mount_table[index].root) return index;
    return mount_count < VFS_MOUNT_MAX ? mount_count : -1;
}

static int mount_locked(const char *path, vnode_t *root) {
    int slot = mount_slot_free();
    if (slot < 0) return VFS_ERROR_NO_SPACE;
    dentry_t *covered = NULL;
    if (!(path[0] == '/' && path[1] == '\0')) {
        int result = walk_locked(path, 1, &covered, NULL);
        if (result < 0) return result;
        if (covered->vnode->type != VFS_TYPE_DIR) { dentry_release(covered); return VFS_ERROR_NOT_DIRECTORY; }
    }
    vnode_retain(root);
    dentry_t *root_entry = dentry_allocate(covered ? covered->parent : NULL, covered ? covered->name : "/", root);
    if (!root_entry) { vnode_release(root); dentry_release(covered); return VFS_ERROR_NO_MEMORY; }
    root_entry->flags |= DENTRY_MOUNT_ROOT;
    mount_t *mount = &mount_table[slot];
    *mount = (mount_t){ .covered = covered, .root = root_entry, .device_number = ROOT_DEVICE_NUMBER + (uint32_t)slot,
                        .filesystem_type = "ramfs", .filesystem_magic = RAMFS_MAGIC };
    string_copy(mount->path, path, VFS_PATH_MAX);
    if (slot == mount_count) mount_count++;
    root->mount = mount;
    if (!covered) root_dentry = root_entry;

    serial_puts("[VFS] Mounted ");
    serial_puts(path);
    serial_puts("\n");
    return 0;
}

int vfs_mount(const char *path, vnode_t *root) {
    vfs_lock_acquire();
    int result = mount_locked(path, root);
    vfs_lock_release();
    return result;
}

void vfs_mount_describe(vnode_t *root, const char *type, uint32_t magic) {
    vfs_lock_acquire();
    root->mount->filesystem_type  = type;
    root->mount->filesystem_magic = magic;
    vfs_lock_release();
}

static int mount_has_submounts(const mount_t *mount) {
    for (int index = 0; index < mount_count; index++) {
        const mount_t *other = &mount_table[index];
        if (other != mount && other->root && other->covered && other->covered->vnode->mount == mount) return 1;
    }
    return 0;
}

/* Hidden from path walks while the filesystem checks its nodes and writes back, which may sleep. */
static int mount_remove(mount_t *mount, struct block_device **device) {
    vnode_t *root = mount->root->vnode;
    mount->detached = 1;
    int kernel = vfs_operation_begin(root);
    int result = root->ops->unmount(root);
    vfs_operation_end(kernel);
    mount->detached = 0;
    if (result < 0) return result;
    *device = mount->device;
    dentry_release_unmounted_root(mount->root);
    dentry_release(mount->covered);
    serial_puts("[VFS] Unmounted ");
    serial_puts(mount->path);
    serial_puts("\n");
    *mount = (mount_t){0};
    while (mount_count && !mount_table[mount_count - 1].root) mount_count--;
    return 0;
}

static int unmount_locked(const char *path, struct block_device **device) {
    dentry_t *dentry;
    int result = walk_locked(path, 1, &dentry, NULL);
    if (result < 0) return result;
    mount_t *mount = dentry->vnode ? dentry->vnode->mount : NULL;
    dentry_release(dentry);
    const vnode_ops_t *operations = mount && mount->root == dentry ? dentry->vnode->ops : NULL;
    if (!operations || !operations->unmount || !mount->covered) return VFS_ERROR_INVALID;
    dentry_prune_subtree(mount->root);
    if (mount->root->reference_count != 1 || mount_has_submounts(mount)) return VFS_ERROR_BUSY;
    return mount_remove(mount, device);
}

int vfs_unmount(const char *path, struct block_device **device) {
    vfs_lock_acquire();
    int result = unmount_locked(path, device);
    vfs_lock_release();
    return result;
}

int vfs_mount_count(void) { return mount_count; }
const mount_t *vfs_mount_at(int index) { return mount_live(&mount_table[index]) ? &mount_table[index] : NULL; }
int vfs_mount_index(const mount_t *mount) { return (int)(mount - mount_table); }

uint32_t vfs_device_number(const vnode_t *vn) {
    return vn->mount ? vn->mount->device_number : ROOT_DEVICE_NUMBER;
}

int64_t vfs_read(vnode_t *vn, void *buffer, uint64_t offset, uint64_t length) {
    if (vn->type == VFS_TYPE_DIR) return VFS_ERROR_IS_DIRECTORY;
    if (!vn->ops || !vn->ops->read) return VFS_ERROR_BAD_FILE;
    int kernel = vfs_operation_begin(vn);
    int64_t done = vn->ops->read(vn, buffer, offset, length);
    if (done > 0 && vn->ops->page == page_cache_shared_page) page_cache_read_shared(vn, offset, buffer, (uint64_t)done);
    vfs_operation_end(kernel);
    return done;
}

int64_t vfs_write(vnode_t *vnode, const void *buffer, uint64_t offset, uint64_t length) {
    if (vnode->type == VFS_TYPE_DIR) return VFS_ERROR_IS_DIRECTORY;
    if (!vnode->ops || !vnode->ops->write) return VFS_ERROR_BAD_FILE;
    int kernel = vfs_operation_begin(vnode);
    int64_t written = VFS_ERROR_NOT_PERMITTED;
    if (!(vnode->seals & (VNODE_SEAL_WRITE | VNODE_SEAL_FUTURE_WRITE)) && (!(vnode->seals & VNODE_SEAL_GROW) || offset + length <= vnode->size))
        written = vnode->ops->write(vnode, buffer, offset, length);
    if (written > 0 && vnode->ops->read_page == page_cache_read_page) page_cache_write_through(vnode, offset, buffer, (uint64_t)written);
    vfs_operation_end(kernel);
    return written;
}

int vfs_readdir(vnode_t *dir, uint64_t *cursor, vfs_directory_entry_t *entry) {
    if (dir->type != VFS_TYPE_DIR) return VFS_ERROR_NOT_DIRECTORY;
    if (!dir->ops || !dir->ops->readdir) return 0;
    int kernel = vfs_operation_begin(dir);
    int result = dir->ops->readdir(dir, cursor, entry);
    vfs_operation_end(kernel);
    return result;
}

typedef enum { PARENT_FOR_CREATE, PARENT_FOR_UNLINK, PARENT_FOR_RMDIR, PARENT_FOR_RENAME } parent_purpose_t;

/* Linux errors when the last component is ".", ".." or the path is "/" (namei.c, LAST_DOT/LAST_DOTDOT/LAST_ROOT). */
static const int special_name_errors[][3] = {
    [PARENT_FOR_CREATE] = { VFS_ERROR_EXISTS, VFS_ERROR_EXISTS, VFS_ERROR_EXISTS },
    [PARENT_FOR_UNLINK] = { VFS_ERROR_IS_DIRECTORY, VFS_ERROR_IS_DIRECTORY, VFS_ERROR_IS_DIRECTORY },
    [PARENT_FOR_RMDIR]  = { VFS_ERROR_INVALID, VFS_ERROR_NOT_EMPTY, VFS_ERROR_BUSY },
    [PARENT_FOR_RENAME] = { VFS_ERROR_BUSY, VFS_ERROR_BUSY, VFS_ERROR_BUSY },
};

static int walk_parent(const char *path, dentry_t **directory, char *name, parent_purpose_t purpose) {
    int result = walk_locked(path, 1, directory, name);
    if (result == VFS_ERROR_EXISTS) return special_name_errors[purpose][2];
    if (result < 0) return result;
    int dots = name[0] == '.' && (!name[1] || (name[1] == '.' && !name[2])) ? (name[1] ? 2 : 1) : 0;
    if (!dots) return 0;
    dentry_release(*directory);
    return special_name_errors[purpose][dots - 1];
}

static int moves_into_itself(const dentry_t *source, const dentry_t *new_directory) {
    if (source->vnode->type != VFS_TYPE_DIR) return 0;
    for (const dentry_t *step = new_directory; step; step = step->parent)
        if (step == source) return 1;
    return 0;
}

/* Linux vfs_rename checks: delete the source, delete the target or create in its directory, then matching types. */
static int rename_permitted(const dentry_t *old_directory, const dentry_t *source, const dentry_t *new_directory,
                            const dentry_t *target) {
    if (target && target->vnode == source->vnode) return 0;
    int result = may_delete(old_directory->vnode, source->vnode);
    if (result == 0) result = target ? may_delete(new_directory->vnode, target->vnode)
                                     : vfs_permission(new_directory->vnode, VFS_MAY_WRITE | VFS_MAY_EXEC);
    if (result < 0 || !target) return result;
    int source_is_directory = source->vnode->type == VFS_TYPE_DIR;
    int target_is_directory = target->vnode->type == VFS_TYPE_DIR;
    if (source_is_directory && !target_is_directory) return VFS_ERROR_NOT_DIRECTORY;
    if (!source_is_directory && target_is_directory) return VFS_ERROR_IS_DIRECTORY;
    return 0;
}

/* A directory moved to another parent rewrites its ".." entry (Linux needs write permission on it). */
static int rename_directory_permitted(const dentry_t *old_directory, const dentry_t *source, const dentry_t *new_directory) {
    if (source->vnode->type != VFS_TYPE_DIR || old_directory == new_directory) return 0;
    return vfs_permission(source->vnode, VFS_MAY_WRITE);
}

/* Forgets a cached (usually negative) entry for name after the filesystem created it. */
static void drop_cached_child(dentry_t *directory, const char *name) {
    dentry_t *child = dentry_cache_find(directory, name);
    if (!child) return;
    dentry_drop(child);
    dentry_release(child);
}

/* Linux may_create order: EEXIST, then a read-only filesystem, then write and search permission on the directory. */
static int create_permitted(dentry_t *directory, const char *name) {
    vnode_t *parent = directory->vnode;
    dentry_t *existing = NULL;
    int result = parent->ops && parent->ops->lookup ? lookup_child(directory, name, &existing) : VFS_ERROR_NOT_FOUND;
    dentry_release(existing);
    if (result == 0) return VFS_ERROR_EXISTS;
    if (result != VFS_ERROR_NOT_FOUND) return result;
    if (!parent->ops || !parent->ops->create) return VFS_ERROR_READ_ONLY;
    return vfs_permission(parent, VFS_MAY_WRITE | VFS_MAY_EXEC);
}

static int create_locked(const char *path, uint32_t mode, dentry_t **out) {
    dentry_t *directory, *child = NULL;
    char name[VFS_NAME_MAX + 1];
    int result = walk_parent(path, &directory, name, PARENT_FOR_CREATE);
    if (result < 0) return result;
    vnode_t *parent = directory->vnode;
    vnode_t *created = NULL;
    vfs_attributes_t owner = new_node_owner(parent, mode);
    result = create_permitted(directory, name);
    if (result == 0) {
        int kernel = vfs_operation_begin(parent);
        result = parent->ops->create(parent, name, (mode & VFS_TYPE_MASK) | owner.permissions, &created);
        vfs_operation_end(kernel);
    }
    if (result == 0) {
        drop_cached_child(directory, name);
        child = dentry_allocate(directory, name, created);
        if (!child) { vnode_release(created); result = VFS_ERROR_NO_MEMORY; }
        else dentry_hash(child);
    }
    if (result == 0) result = owner_apply(child->vnode, &owner);
    if (result == 0) vfs_notify_entry(parent, VFS_NOTIFY_CREATE | vfs_notify_type_flag(child->vnode), name, 0);
    if (result == 0 && out) { *out = child; child = NULL; }
    dentry_release(child);
    dentry_release(directory);
    return result;
}

int vfs_create(const char *path, uint32_t mode, dentry_t **out) {
    vfs_lock_acquire();
    int result = create_locked(path, mode, out);
    vfs_lock_release();
    return result;
}

static int unlink_child(vnode_t *parent, const char *name, int remove_directory) {
    int kernel = vfs_operation_begin(parent);
    int result = parent->ops->unlink(parent, name, remove_directory);
    vfs_operation_end(kernel);
    return result;
}

static int unlink_locked(const char *path, int remove_directory) {
    dentry_t *directory, *child;
    char name[VFS_NAME_MAX + 1];
    int result = walk_parent(path, &directory, name, remove_directory ? PARENT_FOR_RMDIR : PARENT_FOR_UNLINK);
    if (result < 0) return result;
    vnode_t *parent = directory->vnode;
    if (!parent->ops || !parent->ops->unlink) result = VFS_ERROR_READ_ONLY;
    else if ((result = lookup_child(directory, name, &child)) == 0) {
        uint32_t link_count_before = child->vnode->link_count;
        result = may_delete(parent, child->vnode);
        if (result == 0) result = mount_covering(child->vnode) ? VFS_ERROR_BUSY : unlink_child(parent, name, remove_directory);
        if (result == 0) {
            dentry_generation_advance();
            if (remove_directory) dentry_prune_children(child);
            dentry_drop_aliases_in(directory, child->vnode);
            vfs_notify_entry(parent, VFS_NOTIFY_DELETE | vfs_notify_type_flag(child->vnode), name, 0);
            vfs_notify_unlinked(child->vnode, link_count_before);
        }
        dentry_release(child);
    }
    dentry_release(directory);
    return result;
}

int vfs_unlink(const char *path, int remove_directory) {
    vfs_lock_acquire();
    int result = unlink_locked(path, remove_directory);
    vfs_lock_release();
    return result;
}

/* names[0] left old_directory and names[1] appeared in new_directory: the two events share a cookie. */
static void rename_notify(const vnode_t *moved, vnode_t *old_directory, vnode_t *new_directory, const char *const names[2]) {
    uint32_t cookie = vfs_notify_cookie(), type = vfs_notify_type_flag(moved);
    vfs_notify_entry(old_directory, VFS_NOTIFY_MOVED_FROM | type, names[0], cookie);
    vfs_notify_entry(new_directory, VFS_NOTIFY_MOVED_TO | type, names[1], cookie);
}

static int rename_entry(vnode_t *old_directory, const char *old_name, vnode_t *new_directory, const char *new_name) {
    int kernel = vfs_operation_begin(old_directory);
    int result = old_directory->ops->rename(old_directory, old_name, new_directory, new_name);
    vfs_operation_end(kernel);
    return result;
}

static int rename_locked(const char *old_path, const char *new_path) {
    dentry_t *old_directory, *new_directory = NULL, *source = NULL, *target = NULL;
    char old_name[VFS_NAME_MAX + 1], new_name[VFS_NAME_MAX + 1];
    int result = walk_parent(old_path, &old_directory, old_name, PARENT_FOR_RENAME);
    if (result < 0) return result;
    if ((result = walk_parent(new_path, &new_directory, new_name, PARENT_FOR_RENAME)) < 0) new_directory = NULL;
    else if (!old_directory->vnode->ops || !old_directory->vnode->ops->rename) result = VFS_ERROR_READ_ONLY;
    else if (vfs_device_number(old_directory->vnode) != vfs_device_number(new_directory->vnode)) result = VFS_ERROR_CROSS_DEVICE;
    else if ((result = lookup_child(old_directory, old_name, &source)) == 0) {
        result = lookup_child(new_directory, new_name, &target);
        if (result == VFS_ERROR_NOT_FOUND) result = 0;
        if (result == 0 && moves_into_itself(source, new_directory)) result = VFS_ERROR_INVALID;
        if (result == 0) result = rename_permitted(old_directory, source, new_directory, target);
        if (result == 0) result = rename_directory_permitted(old_directory, source, new_directory);
        if (result == 0 && (mount_covering(source->vnode) || (target && mount_covering(target->vnode)))) result = VFS_ERROR_BUSY;
        uint32_t target_link_count = target ? target->vnode->link_count : 0;
        if (result == 0) result = rename_entry(old_directory->vnode, old_name, new_directory->vnode, new_name);
        if (result == 0) {
            dentry_generation_advance();
            if (target && target->vnode != source->vnode) {
                if (target->vnode->type == VFS_TYPE_DIR) dentry_prune_children(target);
                dentry_drop_aliases_in(new_directory, target->vnode);
            }
            drop_cached_child(new_directory, new_name);
            dentry_drop_aliases_in(old_directory, source->vnode);
            dentry_move(source, new_directory, new_name);
            rename_notify(source->vnode, old_directory->vnode, new_directory->vnode, (const char *const[2]){ old_name, new_name });
            if (target && target->vnode != source->vnode) vfs_notify_unlinked(target->vnode, target_link_count);
            vfs_notify_self(source->vnode, VFS_NOTIFY_MOVE_SELF);
        }
    }
    dentry_release(target);
    dentry_release(source);
    dentry_release(new_directory);
    dentry_release(old_directory);
    return result;
}

int vfs_rename(const char *old_path, const char *new_path) {
    vfs_lock_acquire();
    int result = rename_locked(old_path, new_path);
    vfs_lock_release();
    return result;
}

static int symlink_entry(vnode_t *parent, const char *name, const char *target) {
    if (!parent->ops->symlink) return VFS_ERROR_NOT_PERMITTED;
    int kernel = vfs_operation_begin(parent);
    int result = parent->ops->symlink(parent, name, target);
    vfs_operation_end(kernel);
    return result;
}

static int symlink_locked(const char *target, const char *path) {
    dentry_t *directory, *link = NULL;
    char name[VFS_NAME_MAX + 1];
    int result = walk_parent(path, &directory, name, PARENT_FOR_CREATE);
    if (result < 0) return result;
    vnode_t *parent = directory->vnode;
    vfs_attributes_t owner = new_node_owner(parent, VFS_TYPE_LNK | DEFAULT_LINK_PERMISSIONS);
    result = create_permitted(directory, name);
    if (result == 0) result = symlink_entry(parent, name, target);
    if (result == 0) {
        drop_cached_child(directory, name);
        if (lookup_child(directory, name, &link) == 0) result = owner_apply(link->vnode, &owner);
        if (result == 0) vfs_notify_entry(parent, VFS_NOTIFY_CREATE, name, 0);
    }
    dentry_release(link);
    dentry_release(directory);
    return result;
}

int vfs_symlink(const char *target, const char *path) {
    vfs_lock_acquire();
    int result = symlink_locked(target, path);
    vfs_lock_release();
    return result;
}

int64_t vfs_readlink(vnode_t *vn, char *buffer, uint64_t size) {
    if (vn->type != VFS_TYPE_LNK) return VFS_ERROR_INVALID;
    if (!vn->ops || !vn->ops->readlink) return VFS_ERROR_INVALID;
    int kernel = vfs_operation_begin(vn);
    int64_t result = vn->ops->readlink(vn, buffer, size);
    vfs_operation_end(kernel);
    return result;
}

int vfs_truncate(vnode_t *vnode, uint64_t size) {
    if (vnode->type == VFS_TYPE_DIR) return VFS_ERROR_IS_DIRECTORY;
    if (!vnode->ops || !vnode->ops->truncate) return VFS_ERROR_INVALID;
    int kernel = vfs_operation_begin(vnode);
    uint64_t old_size = vnode->size;
    int result = VFS_ERROR_NOT_PERMITTED;
    if (!(size < old_size && (vnode->seals & VNODE_SEAL_SHRINK)) && !(size > old_size && (vnode->seals & VNODE_SEAL_GROW)))
        result = vnode->ops->truncate(vnode, size);
    if (result == 0 && size < old_size && vnode->ops->read_page == page_cache_read_page)
        page_cache_invalidate(vnode, size, old_size - size);
    vfs_operation_end(kernel);
    if (result == 0) vfs_notify_vnode(vnode, VFS_NOTIFY_MODIFY);
    return result;
}

int vfs_statistics(vnode_t *vnode, vfs_statistics_t *out) {
    if (!vnode->ops || !vnode->ops->statistics) return vnode->mount ? VFS_ERROR_NOT_SUPPORTED : ramfs_statistics(vnode, out);
    int kernel = vfs_operation_begin(vnode);
    int result = vnode->ops->statistics(vnode, out);
    vfs_operation_end(kernel);
    return result;
}

int vfs_sync(vnode_t *vn) {
    if (!vn->ops) return 0;
    int kernel = vfs_operation_begin(vn);
    int result = vn->ops->page == page_cache_shared_page ? page_cache_write_back(vn) : 0;
    int sync_result = vn->ops->sync ? vn->ops->sync(vn) : 0;
    vfs_operation_end(kernel);
    return result < 0 ? result : sync_result;
}

int vfs_sync_all(void) {
    int result = page_cache_write_back(NULL);
    vfs_lock_acquire();
    for (int index = 0; index < mount_count; index++) {
        if (!mount_live(&mount_table[index])) continue;
        int mount_result = vfs_sync(mount_table[index].root->vnode);
        if (mount_result < 0) result = mount_result;
    }
    vfs_lock_release();
    return result;
}

int vfs_path_append(const char *base, const char *path, char *out) {
    uint64_t path_length = string_length(path), base_length = path[0] == '/' ? 0 : (uint64_t)string_length(base);
    int separator = base_length && base[base_length - 1] != '/';
    if (base_length + separator + path_length >= VFS_PATH_MAX) return VFS_ERROR_NAME_TOO_LONG;
    for (uint64_t index = 0; index < base_length; index++) out[index] = base[index];
    if (separator) out[base_length] = '/';
    string_copy(out + base_length + separator, path, path_length + 1);
    return 0;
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
