#include "ramfs.h"
#include "vfs/cache/dentry.h"
#include "vfs/vfs_lock.h"
#include "lib/memory.h"
#include "mm/physical/pmm.h"
#include "mm/virtual/vmm.h"
#include "mm/heap/heap.h"
#include <stddef.h>

#define RAMFS_PAGE_SIZE 4096ULL
#define RAMFS_MAGIC     0x858458F6   /* Linux f_type of ramfs */
#define DEFAULT_DIRECTORY_PERMISSIONS 0755
#define DEFAULT_FILE_PERMISSIONS      0644
#define DEFAULT_DEVICE_PERMISSIONS    0666
#define SYMLINK_PERMISSIONS           0777
#define ENTRY_BUCKETS_MINIMUM         256       /* powers of two, sized from RAM on first use */
#define ENTRY_BUCKETS_MAXIMUM         16384
#define PAGES_PER_ENTRY_BUCKET        64
#define READDIR_FIRST_ENTRY           2         /* cursors 0 and 1 are "." and ".." */

/* Entries are hashed by (directory, name) and by (directory, cookie); see docs/kernel/filesystems.md (ramfs). */
typedef struct ramfs_entry {
    char               *name;
    vnode_t            *vnode;
    struct ramfs_node  *directory;
    uint64_t            cookie;         /* readdir position, increasing in insertion order */
    struct ramfs_entry *name_next;      /* hash chains */
    struct ramfs_entry *cookie_next;
    struct ramfs_entry *next;           /* the directory's entries in cookie order */
    struct ramfs_entry *previous;
} ramfs_entry_t;

typedef struct ramfs_node {
    vnode_t        vnode;
    union {
        struct { ramfs_entry_t *first, *last; uint64_t next_cookie; } directory;
        struct { uint64_t *pages; uint64_t page_capacity; } file;   /* regular file: physical pages, 0 = hole */
        char          *link_target;                                 /* symlink */
        const uint8_t *external_data;                               /* bigfile */
    } content;
} ramfs_node_t;

static vnode_ops_t directory_ops, file_ops, symlink_ops, bigfile_ops, socket_ops;
static ramfs_entry_t **name_buckets, **cookie_buckets;
static uint64_t        entry_bucket_mask;
static ramfs_node_t *root_node;
static uint64_t next_inode_number = 1;

static int name_equal(const char *left, const char *right) {
    while (*left && *left == *right) { left++; right++; }
    return *left == *right;
}

static char *string_duplicate(const char *text) {
    uint64_t length = 0;
    while (text[length]) length++;
    char *copy = kmalloc(length + 1);
    if (!copy) return NULL;
    memory_copy(copy, text, length + 1);
    return copy;
}

static ramfs_node_t *node_allocate(uint16_t type, uint16_t permissions, vnode_ops_t *ops) {
    ramfs_node_t *node = kmalloc(sizeof(ramfs_node_t));
    if (!node) return NULL;
    memory_zero(node, sizeof(ramfs_node_t));
    node->vnode.type         = type;
    node->vnode.permissions  = permissions;
    node->vnode.flags        = VNODE_FLAG_MODE_SET;
    node->vnode.link_count   = 1;
    node->vnode.inode_number = next_inode_number++;
    node->vnode.ops          = ops;
    node->vnode.private      = node;
    return node;
}

/* ── Regular file storage ────────────────────────────────────────────── */

static void file_free_pages_from(ramfs_node_t *node, uint64_t first_page) {
    for (uint64_t index = first_page; index < node->content.file.page_capacity; index++) {
        if (node->content.file.pages[index]) pmm_free((void *)node->content.file.pages[index]);
        node->content.file.pages[index] = 0;
    }
}

static void node_free(ramfs_node_t *node) {
    if (node->vnode.ops == &file_ops) {
        file_free_pages_from(node, 0);
        kfree(node->content.file.pages);
    } else if (node->vnode.ops == &symlink_ops) {
        kfree(node->content.link_target);
    }
    kfree(node);
}

/* A ramfs node is its own data: it lives while linked and goes with the last reference after that. */
static void node_release(vnode_t *vn) {
    if (vnode_release_finish(vn) && vn->link_count == 0) node_free(vn->private);
}

static int file_reserve(ramfs_node_t *node, uint64_t page_count) {
    if (page_count <= node->content.file.page_capacity) return 0;
    uint64_t capacity = node->content.file.page_capacity ? node->content.file.page_capacity : 4;
    while (capacity < page_count) capacity *= 2;
    uint64_t *pages = kmalloc(capacity * sizeof(uint64_t));
    if (!pages) return VFS_ERROR_NO_SPACE;
    for (uint64_t index = 0; index < capacity; index++)
        pages[index] = index < node->content.file.page_capacity ? node->content.file.pages[index] : 0;
    kfree(node->content.file.pages);
    node->content.file.pages = pages;
    node->content.file.page_capacity = capacity;
    return 0;
}

static uint8_t *file_page(ramfs_node_t *node, uint64_t page_index, int allocate) {
    if (page_index >= node->content.file.page_capacity) {
        if (!allocate || file_reserve(node, page_index + 1) < 0) return NULL;
    }
    uint64_t physical = node->content.file.pages[page_index];
    if (!physical && allocate) {
        physical = (uint64_t)pmm_alloc();
        if (!physical) return NULL;
        memory_zero(phys_to_virt(physical), RAMFS_PAGE_SIZE);
        node->content.file.pages[page_index] = physical;
    }
    return physical ? phys_to_virt(physical) : NULL;
}

static int64_t file_read(vnode_t *vn, void *buffer, uint64_t offset, uint64_t length) {
    ramfs_node_t *node = vn->private;
    if (offset >= vn->size) return 0;
    if (length > vn->size - offset) length = vn->size - offset;
    uint64_t done = 0;
    while (done < length) {
        uint64_t position = offset + done;
        uint64_t in_page  = position % RAMFS_PAGE_SIZE;
        uint64_t chunk    = RAMFS_PAGE_SIZE - in_page;
        if (chunk > length - done) chunk = length - done;
        uint8_t *page = file_page(node, position / RAMFS_PAGE_SIZE, 0);
        if (page) memory_copy((uint8_t *)buffer + done, page + in_page, chunk);
        else      memory_zero((uint8_t *)buffer + done, chunk);
        done += chunk;
    }
    return (int64_t)length;
}

static int64_t file_write(vnode_t *vn, const void *buffer, uint64_t offset, uint64_t length) {
    ramfs_node_t *node = vn->private;
    uint64_t done = 0;
    while (done < length) {
        uint64_t position = offset + done;
        uint64_t in_page  = position % RAMFS_PAGE_SIZE;
        uint64_t chunk    = RAMFS_PAGE_SIZE - in_page;
        if (chunk > length - done) chunk = length - done;
        uint8_t *page = file_page(node, position / RAMFS_PAGE_SIZE, 1);
        if (!page) break;
        memory_copy(page + in_page, (const uint8_t *)buffer + done, chunk);
        done += chunk;
    }
    if (done == 0 && length) return VFS_ERROR_NO_SPACE;
    if (offset + done > vn->size) vn->size = offset + done;
    return (int64_t)done;
}

static int file_truncate(vnode_t *vn, uint64_t size) {
    ramfs_node_t *node = vn->private;
    if (size < vn->size) {
        uint64_t keep_pages = (size + RAMFS_PAGE_SIZE - 1) / RAMFS_PAGE_SIZE;
        file_free_pages_from(node, keep_pages);
        uint8_t *last = size % RAMFS_PAGE_SIZE ? file_page(node, size / RAMFS_PAGE_SIZE, 0) : NULL;
        if (last) memory_zero(last + size % RAMFS_PAGE_SIZE, RAMFS_PAGE_SIZE - size % RAMFS_PAGE_SIZE);
    }
    vn->size = size;
    return 0;
}

/* The file's own page, shared by MAP_SHARED and (read-only) MAP_PRIVATE mappings. */
static uint64_t file_mapped_page(vnode_t *vnode, uint64_t page_index) {
    uint8_t *page = file_page(vnode->private, page_index, 1);
    uint64_t physical = page ? virt_to_phys(page) : 0;
    return physical && pmm_page_reference(physical) ? physical : 0;
}

/* Boot modules stay in memory for the kernel's lifetime, so their pages are shared without a reference. */
static uint64_t bigfile_read_page(vnode_t *vnode, uint64_t page_index) {
    const uint8_t *data = ((ramfs_node_t *)vnode->private)->content.external_data;
    if (((uint64_t)(uintptr_t)data & (RAMFS_PAGE_SIZE - 1)) || page_index >= (vnode->size + RAMFS_PAGE_SIZE - 1) / RAMFS_PAGE_SIZE)
        return 0;
    return virt_to_phys((void *)(data + page_index * RAMFS_PAGE_SIZE));
}

/* ── Directories ─────────────────────────────────────────────────────── */

static uint64_t name_hash(const ramfs_node_t *directory, const char *name) {
    uint64_t hash = (uint64_t)(uintptr_t)directory * 0x9E3779B97F4A7C15ULL;
    while (*name) hash = (hash ^ (uint8_t)*name++) * 0x100000001B3ULL;   /* FNV-1a */
    return (hash >> 17) & entry_bucket_mask;
}

static uint64_t cookie_hash(const ramfs_node_t *directory, uint64_t cookie) {
    return (((uint64_t)(uintptr_t)directory >> 6) * 0x9E3779B97F4A7C15ULL ^ cookie * 0xC2B2AE3D27D4EB4FULL) >> 32 & entry_bucket_mask;
}

static int entry_buckets_allocate(void) {
    uint64_t count = ENTRY_BUCKETS_MINIMUM;
    while (count < ENTRY_BUCKETS_MAXIMUM && count * PAGES_PER_ENTRY_BUCKET < pmm_total_pages()) count *= 2;
    name_buckets   = kmalloc(count * sizeof(ramfs_entry_t *));
    cookie_buckets = kmalloc(count * sizeof(ramfs_entry_t *));
    if (!name_buckets || !cookie_buckets) {
        kfree(name_buckets); kfree(cookie_buckets);
        name_buckets = cookie_buckets = NULL;
        return VFS_ERROR_NO_SPACE;
    }
    memory_zero(name_buckets, count * sizeof(ramfs_entry_t *));
    memory_zero(cookie_buckets, count * sizeof(ramfs_entry_t *));
    entry_bucket_mask = count - 1;
    return 0;
}

static ramfs_entry_t *entry_find(ramfs_node_t *directory, const char *name) {
    if (!name_buckets) return NULL;
    for (ramfs_entry_t *entry = name_buckets[name_hash(directory, name)]; entry; entry = entry->name_next)
        if (entry->directory == directory && name_equal(entry->name, name)) return entry;
    return NULL;
}

static ramfs_entry_t *entry_by_cookie(ramfs_node_t *directory, uint64_t cookie) {
    if (!cookie_buckets) return NULL;
    for (ramfs_entry_t *entry = cookie_buckets[cookie_hash(directory, cookie)]; entry; entry = entry->cookie_next)
        if (entry->directory == directory && entry->cookie == cookie) return entry;
    return NULL;
}

static void entry_link(ramfs_node_t *node, ramfs_entry_t *entry) {
    entry->directory = node;
    entry->cookie    = ++node->content.directory.next_cookie;
    ramfs_entry_t **name_bucket = &name_buckets[name_hash(node, entry->name)];
    entry->name_next = *name_bucket;
    *name_bucket = entry;
    ramfs_entry_t **cookie_bucket = &cookie_buckets[cookie_hash(node, entry->cookie)];
    entry->cookie_next = *cookie_bucket;
    *cookie_bucket = entry;
    entry->next     = NULL;
    entry->previous = node->content.directory.last;
    if (entry->previous) entry->previous->next = entry;
    else node->content.directory.first = entry;
    node->content.directory.last = entry;
}

static void entry_unlink(ramfs_entry_t *entry) {
    ramfs_node_t *node = entry->directory;
    ramfs_entry_t **link = &name_buckets[name_hash(node, entry->name)];
    while (*link != entry) link = &(*link)->name_next;
    *link = entry->name_next;
    link = &cookie_buckets[cookie_hash(node, entry->cookie)];
    while (*link != entry) link = &(*link)->cookie_next;
    *link = entry->cookie_next;
    if (entry->previous) entry->previous->next = entry->next;
    else node->content.directory.first = entry->next;
    if (entry->next) entry->next->previous = entry->previous;
    else node->content.directory.last = entry->previous;
}

static int entry_add(vnode_t *directory, const char *name, vnode_t *child) {
    ramfs_node_t *node = directory->private;
    if (!name_buckets && entry_buckets_allocate() < 0) return VFS_ERROR_NO_SPACE;
    if (entry_find(node, name)) return VFS_ERROR_EXISTS;
    ramfs_entry_t *entry = kmalloc(sizeof(ramfs_entry_t));
    char *copy = string_duplicate(name);
    if (!entry || !copy) { kfree(entry); kfree(copy); return VFS_ERROR_NO_SPACE; }
    entry->name  = copy;
    entry->vnode = child;
    entry_link(node, entry);
    if (child->type == VFS_TYPE_DIR) directory->link_count++;
    return 0;
}

static int directory_lookup(vnode_t *vn, const char *name, vnode_t **out) {
    ramfs_entry_t *entry = entry_find(vn->private, name);
    if (!entry) return VFS_ERROR_NOT_FOUND;
    vnode_retain(entry->vnode);
    *out = entry->vnode;
    return 0;
}

static int directory_readdir(vnode_t *vn, uint64_t *cursor, vfs_directory_entry_t *out) {
    ramfs_node_t *node = vn->private;
    if (*cursor < 2) {
        out->inode_number = vn->inode_number;
        out->type         = VFS_TYPE_DIR;
        out->name[0] = '.'; out->name[1] = *cursor ? '.' : '\0'; out->name[2] = '\0';
        (*cursor)++;
        return 1;
    }
    uint64_t previous_cookie = *cursor - READDIR_FIRST_ENTRY;   /* the cursor names the last entry returned */
    ramfs_entry_t *previous = previous_cookie ? entry_by_cookie(node, previous_cookie) : NULL;
    ramfs_entry_t *entry = previous ? previous->next : node->content.directory.first;
    while (!previous && entry && entry->cookie <= previous_cookie) entry = entry->next;   /* it was removed meanwhile */
    if (!entry) return 0;
    out->inode_number = entry->vnode->inode_number;
    out->type         = entry->vnode->type;
    int index = 0;
    while (entry->name[index] && index < VFS_NAME_MAX) { out->name[index] = entry->name[index]; index++; }
    out->name[index] = '\0';
    *cursor = entry->cookie + READDIR_FIRST_ENTRY;
    return 1;
}

static vnode_t *node_create_for_mode(uint32_t mode) {
    uint16_t type = (uint16_t)(mode & VFS_TYPE_MASK);
    uint16_t permissions = (uint16_t)(mode & 07777);
    ramfs_node_t *node = NULL;
    if (type == VFS_TYPE_DIR) {
        node = node_allocate(VFS_TYPE_DIR, permissions ? permissions : DEFAULT_DIRECTORY_PERMISSIONS, &directory_ops);
        if (node) node->vnode.link_count = 2;
    } else if (type == VFS_TYPE_REG || type == 0) {
        node = node_allocate(VFS_TYPE_REG, permissions ? permissions : DEFAULT_FILE_PERMISSIONS, &file_ops);
    } else if (type == VFS_TYPE_SOCK) {
        node = node_allocate(VFS_TYPE_SOCK, permissions, &socket_ops);
    }
    return node ? &node->vnode : NULL;
}

static int directory_create(vnode_t *directory, const char *name, uint32_t mode, vnode_t **out) {
    if (entry_find(directory->private, name)) return VFS_ERROR_EXISTS;
    vnode_t *child = node_create_for_mode(mode);
    if (!child) return VFS_ERROR_NOT_SUPPORTED;
    int result = entry_add(directory, name, child);
    if (result < 0) { node_free(child->private); return result; }
    vnode_retain(child);
    *out = child;
    return 0;
}

/* Removes a directory entry; drop_child also drops the child's link, freeing it now if nothing references it. */
static void entry_remove(vnode_t *directory, ramfs_entry_t *entry, int drop_child) {
    entry_unlink(entry);
    vnode_t *child = entry->vnode;
    if (child->type == VFS_TYPE_DIR) directory->link_count--;
    kfree(entry->name);
    kfree(entry);
    if (!drop_child) return;
    vnode_retain(child);
    if (child->type == VFS_TYPE_DIR) child->link_count = 0;
    else if (child->link_count) child->link_count--;
    vnode_release(child);
}

static int directory_unlink(vnode_t *directory, const char *name, int remove_directory) {
    ramfs_entry_t *entry = entry_find(directory->private, name);
    if (!entry) return VFS_ERROR_NOT_FOUND;
    vnode_t *child = entry->vnode;
    if (remove_directory) {
        if (child->type != VFS_TYPE_DIR) return VFS_ERROR_NOT_DIRECTORY;
        if (child->ops == &directory_ops && ((ramfs_node_t *)child->private)->content.directory.first)
            return VFS_ERROR_NOT_EMPTY;
    } else if (child->type == VFS_TYPE_DIR) {
        return VFS_ERROR_IS_DIRECTORY;
    }
    entry_remove(directory, entry, 1);
    return 0;
}

static int directory_rename(vnode_t *old_directory, const char *old_name,
                            vnode_t *new_directory, const char *new_name) {
    ramfs_entry_t *old_entry = entry_find(old_directory->private, old_name);
    if (!old_entry) return VFS_ERROR_NOT_FOUND;
    vnode_t *moved = old_entry->vnode;
    ramfs_entry_t *new_entry = entry_find(new_directory->private, new_name);
    if (new_entry) {
        if (new_entry->vnode == moved) return 0;
        int result = directory_unlink(new_directory, new_name, new_entry->vnode->type == VFS_TYPE_DIR);
        if (result < 0) return result;
    }
    int result = entry_add(new_directory, new_name, moved);
    if (result < 0) return result;
    entry_remove(old_directory, old_entry, 0);
    return 0;
}

static int directory_symlink(vnode_t *directory, const char *name, const char *target) {
    if (entry_find(directory->private, name)) return VFS_ERROR_EXISTS;
    ramfs_node_t *node = node_allocate(VFS_TYPE_LNK, SYMLINK_PERMISSIONS, &symlink_ops);
    if (!node) return VFS_ERROR_NO_SPACE;
    node->content.link_target = string_duplicate(target);
    if (!node->content.link_target) { kfree(node); return VFS_ERROR_NO_SPACE; }
    uint64_t length = 0;
    while (target[length]) length++;
    node->vnode.size = length;
    int result = entry_add(directory, name, &node->vnode);
    if (result < 0) node_free(node);
    return result;
}

static int64_t symlink_readlink(vnode_t *vn, char *buffer, uint64_t size) {
    ramfs_node_t *node = vn->private;
    uint64_t length = vn->size < size ? vn->size : size;
    memory_copy(buffer, node->content.link_target, length);
    return (int64_t)length;
}

/* ── Bigfile: external read-only buffer ──────────────────────────────── */

static int64_t bigfile_read(vnode_t *vn, void *buffer, uint64_t offset, uint64_t length) {
    ramfs_node_t *node = vn->private;
    if (offset >= vn->size) return 0;
    if (length > vn->size - offset) length = vn->size - offset;
    memory_copy(buffer, node->content.external_data + offset, length);
    return (int64_t)length;
}

int ramfs_statistics(vnode_t *vnode, vfs_statistics_t *out) {
    (void)vnode;
    *out = (vfs_statistics_t){ .magic = RAMFS_MAGIC, .block_size = RAMFS_PAGE_SIZE, .blocks = pmm_total_pages(),
                               .free_blocks = pmm_free_pages(), .available_blocks = pmm_free_pages(), .name_length_max = VFS_NAME_MAX };
    return 0;
}

static vnode_ops_t directory_ops = {
    .statistics = ramfs_statistics, .release = node_release, .lookup = directory_lookup, .readdir = directory_readdir, .create = directory_create,
    .unlink = directory_unlink, .rename = directory_rename, .symlink = directory_symlink, .lock_free = 1,
};
static vnode_ops_t file_ops = {
    .statistics = ramfs_statistics, .release = node_release, .read = file_read, .write = file_write,
    .truncate = file_truncate, .page = file_mapped_page, .read_page = file_mapped_page, .lock_free = 1,
};
static vnode_ops_t symlink_ops = { .statistics = ramfs_statistics, .release = node_release, .readlink = symlink_readlink, .lock_free = 1 };
static vnode_ops_t socket_ops  = { .statistics = ramfs_statistics, .release = node_release, .lock_free = 1 };   /* AF_UNIX bind() target */
static vnode_ops_t bigfile_ops = { .statistics = ramfs_statistics, .release = node_release, .read = bigfile_read, .read_page = bigfile_read_page,
                                   .lock_free = 1 };

/* ── Public API ──────────────────────────────────────────────────────── */

void ramfs_init(void) {
    root_node = node_allocate(VFS_TYPE_DIR, DEFAULT_DIRECTORY_PERMISSIONS, &directory_ops);
    root_node->vnode.link_count = 2;
}

vnode_t *ramfs_root(void) { return &root_node->vnode; }

/* Kernel-created entries bypass the VFS, so cached negative dentries for their names are dropped here. */
static int entry_add_by_kernel(vnode_t *directory, const char *name, vnode_t *child) {
    int result = entry_add(directory, name, child);
    if (result == 0) dentry_invalidate_child(directory, name);
    return result;
}

/* The rest of the API is for kernel code; each call takes the VFS lock, which also guards every ramfs operation. */
static vnode_t *directory_make(vnode_t *parent_dir, const char *name) {
    vnode_t *created = node_create_for_mode(VFS_TYPE_DIR);
    if (!created) return NULL;
    if (entry_add_by_kernel(parent_dir, name, created) < 0) { node_free(created->private); return NULL; }
    return created;
}

vnode_t *ramfs_mkdir(vnode_t *parent_dir, const char *name) {
    vfs_lock_acquire();
    vnode_t *created = directory_make(parent_dir, name);
    vfs_lock_release();
    return created;
}

static vnode_t *file_make(vnode_t *parent_dir, const char *name, const char *data, uint32_t size) {
    vnode_t *created = node_create_for_mode(VFS_TYPE_REG);
    if (!created) return NULL;
    file_write(created, data, 0, size);
    if (entry_add_by_kernel(parent_dir, name, created) < 0) { node_free(created->private); return NULL; }
    return created;
}

vnode_t *ramfs_create_file(vnode_t *parent_dir, const char *name, const char *data, uint32_t size) {
    vfs_lock_acquire();
    vnode_t *created = file_make(parent_dir, name, data, size);
    vfs_lock_release();
    return created;
}

int ramfs_create_symlink(vnode_t *parent_dir, const char *name, const char *target) {
    vfs_lock_acquire();
    int result = directory_symlink(parent_dir, name, target);
    if (result == 0) dentry_invalidate_child(parent_dir, name);
    vfs_lock_release();
    return result;
}

static int entry_remove_tree(vnode_t *parent_dir, const char *name) {
    ramfs_entry_t *entry = entry_find(parent_dir->private, name);
    if (!entry) return VFS_ERROR_NOT_FOUND;
    vnode_t *child = entry->vnode;
    if (child->ops == &directory_ops)
        while (((ramfs_node_t *)child->private)->content.directory.first)
            entry_remove_tree(child, ((ramfs_node_t *)child->private)->content.directory.first->name);
    dentry_generation_advance();
    dentry_invalidate_child(parent_dir, name);
    entry_remove(parent_dir, entry, 1);
    return 0;
}

int ramfs_remove(vnode_t *parent_dir, const char *name) {
    vfs_lock_acquire();
    int result = entry_remove_tree(parent_dir, name);
    vfs_lock_release();
    return result;
}

vnode_t *ramfs_child(vnode_t *parent_dir, const char *name) {
    vfs_lock_acquire();
    ramfs_entry_t *entry = entry_find(parent_dir->private, name);
    vfs_lock_release();
    return entry ? entry->vnode : NULL;
}

vnode_t *ramfs_create_node(vnode_t *parent_dir, const char *name, uint16_t type,
                           vnode_ops_t *ops, void *private_data) {
    vnode_t *vn = kmalloc(sizeof(vnode_t));
    if (!vn) return NULL;
    memory_zero(vn, sizeof(vnode_t));
    vn->type         = type;
    vn->permissions  = type == VFS_TYPE_DIR ? DEFAULT_DIRECTORY_PERMISSIONS :
                       type == VFS_TYPE_CHR ? DEFAULT_DEVICE_PERMISSIONS : DEFAULT_FILE_PERMISSIONS;
    vn->link_count   = 1;
    vn->ops          = ops;
    vn->private      = private_data;
    vfs_lock_acquire();
    vn->inode_number = next_inode_number++;
    int result = entry_add_by_kernel(parent_dir, name, vn);
    vfs_lock_release();
    if (result < 0) { kfree(vn); return NULL; }
    return vn;
}

vnode_t *ramfs_set_access(vnode_t *node, uint16_t permissions, uint32_t gid) {
    if (!node) return NULL;
    vfs_lock_acquire();
    node->permissions = permissions;
    node->flags |= VNODE_FLAG_MODE_SET;
    node->gid = gid;
    vfs_lock_release();
    return node;
}

vnode_t *ramfs_create_bigfile(vnode_t *parent_dir, const char *name, const void *data, uint64_t size) {
    vfs_lock_acquire();
    ramfs_node_t *node = node_allocate(VFS_TYPE_REG, DEFAULT_FILE_PERMISSIONS | 0111, &bigfile_ops);
    if (node) {
        node->content.external_data = data;
        node->vnode.size = size;
        if (entry_add_by_kernel(parent_dir, name, &node->vnode) < 0) { kfree(node); node = NULL; }
    }
    vfs_lock_release();
    return node ? &node->vnode : NULL;
}

vnode_t *ramfs_create_anonymous_file(void) {
    vfs_lock_acquire();
    ramfs_node_t *node = node_allocate(VFS_TYPE_REG, DEFAULT_FILE_PERMISSIONS, &file_ops);
    vfs_lock_release();
    if (!node) return NULL;
    node->vnode.link_count = 0;
    node->vnode.reference_count = 1;
    return &node->vnode;
}
