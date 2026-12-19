/* kernel/vfs/cache/dentry.c — dentry cache: hashed (parent, name) entries and an LRU of unused ones (see docs/kernel/filesystems.md). */
#include "dentry.h"
#include "mm/heap/heap.h"
#include "vfs/vfs_lock.h"
#include <stddef.h>

#define HASH_BUCKETS     512     /* power of two */
#define UNUSED_MAXIMUM   1024    /* unreferenced dentries kept cached; older ones are freed with their vnodes */
#define DELETED_SUFFIX   " (deleted)"

/* The VFS lock serializes every caller (each public function takes it); vnode_release after a detach may sleep. */
static slab_cache_t dentry_cache = SLAB_CACHE(dentry_t);
static dentry_t    *buckets[HASH_BUCKETS];
static dentry_t    *unused_newest, *unused_oldest;
static uint32_t     unused_count;
static uint32_t     generation = 1;

static uint64_t name_length_of(const char *name) {
    uint64_t length = 0;
    while (name[length]) length++;
    return length;
}

static int names_equal(const dentry_t *dentry, const char *name, uint64_t length) {
    if (dentry->name_length != length) return 0;
    for (uint64_t index = 0; index < length; index++) if (dentry->name[index] != name[index]) return 0;
    return 1;
}

static dentry_t **bucket_of(const dentry_t *parent, const char *name, uint64_t length) {
    uint64_t hash = (uint64_t)(uintptr_t)parent * 0x9E3779B97F4A7C15ULL;
    for (uint64_t index = 0; index < length; index++) hash = (hash ^ (uint8_t)name[index]) * 0x100000001B3ULL;
    return &buckets[(hash >> 32) & (HASH_BUCKETS - 1)];
}

static int name_store(dentry_t *dentry, const char *name) {
    uint64_t length = name_length_of(name);
    char *storage = dentry->inline_name;
    if (length > DENTRY_INLINE_NAME_LENGTH && !(storage = kmalloc(length + 1))) return VFS_ERROR_NO_MEMORY;
    for (uint64_t index = 0; index <= length; index++) storage[index] = name[index];
    if (dentry->name && dentry->name != dentry->inline_name) kfree(dentry->name);
    dentry->name = storage;
    dentry->name_length = (uint16_t)length;
    return 0;
}

static void unused_unlink(dentry_t *dentry) {
    if (dentry->unused_newer) dentry->unused_newer->unused_older = dentry->unused_older;
    else unused_newest = dentry->unused_older;
    if (dentry->unused_older) dentry->unused_older->unused_newer = dentry->unused_newer;
    else unused_oldest = dentry->unused_newer;
    dentry->flags &= (uint16_t)~DENTRY_UNUSED;
    unused_count--;
}

static void unused_push(dentry_t *dentry) {
    dentry->unused_newer = NULL;
    dentry->unused_older = unused_newest;
    if (unused_newest) unused_newest->unused_newer = dentry;
    else unused_oldest = dentry;
    unused_newest = dentry;
    dentry->flags |= DENTRY_UNUSED;
    unused_count++;
}

static void hash_unlink(dentry_t *dentry) {
    dentry_t **link = bucket_of(dentry->parent, dentry->name, dentry->name_length);
    while (*link != dentry) link = &(*link)->hash_next;
    *link = dentry->hash_next;
    dentry->flags &= (uint16_t)~DENTRY_HASHED;
}

static void alias_unlink(dentry_t *dentry) {
    dentry_t **link = &dentry->vnode->aliases;
    while (*link != dentry) link = &(*link)->alias_next;
    *link = dentry->alias_next;
}

/* Frees an unreferenced, unhashed dentry, then drops what it held; parents that become unused follow. */
static void dentry_free(dentry_t *dentry) {
    while (dentry) {
        dentry_t *parent = dentry->parent;
        vnode_t *vnode = dentry->vnode;
        if (vnode) alias_unlink(dentry);
        if (dentry->name != dentry->inline_name) kfree(dentry->name);
        kfree(dentry);
        if (vnode) vnode_release(vnode);
        dentry = NULL;
        if (parent && --parent->reference_count == 0) {
            if (parent->flags & DENTRY_HASHED) unused_push(parent);
            else dentry = parent;
        }
    }
}

static void unused_trim(void) {
    while (unused_count > UNUSED_MAXIMUM) {
        dentry_t *victim = unused_oldest;
        unused_unlink(victim);
        hash_unlink(victim);
        dentry_free(victim);
    }
}

dentry_t *dentry_allocate(dentry_t *parent, const char *name, vnode_t *vnode) {
    dentry_t *dentry = slab_allocate(&dentry_cache);
    if (!dentry) return NULL;
    *dentry = (dentry_t){ .reference_count = 1 };
    if (name_store(dentry, name) < 0) { kfree(dentry); return NULL; }
    vfs_lock_acquire();
    dentry->parent = parent;
    if (parent) parent->reference_count++;
    dentry->vnode = vnode;
    if (vnode) {
        dentry->alias_next = vnode->aliases;
        vnode->aliases = dentry;
    }
    vfs_lock_release();
    return dentry;
}

static void retain(dentry_t *dentry) {
    if (dentry->reference_count++ == 0 && (dentry->flags & DENTRY_UNUSED)) unused_unlink(dentry);
}

void dentry_retain(dentry_t *dentry) {
    vfs_lock_acquire();
    retain(dentry);
    vfs_lock_release();
}

static void release(dentry_t *dentry) {
    if (!dentry || --dentry->reference_count) return;
    if (!(dentry->flags & DENTRY_HASHED)) { dentry_free(dentry); return; }
    unused_push(dentry);
    unused_trim();
}

void dentry_release(dentry_t *dentry) {
    if (!dentry) return;
    vfs_lock_acquire();
    release(dentry);
    vfs_lock_release();
}

dentry_t *dentry_cache_find(dentry_t *parent, const char *name) {
    uint64_t length = name_length_of(name);
    dentry_t *found = NULL;
    vfs_lock_acquire();
    for (dentry_t *dentry = *bucket_of(parent, name, length); dentry && !found; dentry = dentry->hash_next)
        if (dentry->parent == parent && names_equal(dentry, name, length)) found = dentry;
    if (found) retain(found);
    vfs_lock_release();
    return found;
}

static void hash(dentry_t *dentry) {
    if (dentry->flags & (DENTRY_HASHED | DENTRY_MOUNT_ROOT)) return;
    dentry_t **bucket = bucket_of(dentry->parent, dentry->name, dentry->name_length);
    for (dentry_t *other = *bucket; other; other = other->hash_next)
        if (other->parent == dentry->parent && names_equal(other, dentry->name, dentry->name_length)) return;
    dentry->hash_next = *bucket;
    *bucket = dentry;
    dentry->flags |= DENTRY_HASHED;
}

void dentry_hash(dentry_t *dentry) {
    vfs_lock_acquire();
    hash(dentry);
    vfs_lock_release();
}

static void drop(dentry_t *dentry) {
    if (!(dentry->flags & DENTRY_HASHED)) return;
    hash_unlink(dentry);
    if (dentry->flags & DENTRY_UNUSED) {
        unused_unlink(dentry);
        dentry_free(dentry);
    }
}

void dentry_drop(dentry_t *dentry) {
    vfs_lock_acquire();
    drop(dentry);
    vfs_lock_release();
}

/* Freeing a dentry may sleep in vnode_release, so both scans start over after every drop. */
void dentry_drop_aliases_in(dentry_t *parent, vnode_t *vnode) {
    vfs_lock_acquire();
    for (dentry_t *alias = vnode->aliases; alias; ) {
        if (alias->parent != parent || !(alias->flags & DENTRY_HASHED)) { alias = alias->alias_next; continue; }
        drop(alias);
        alias = vnode->aliases;
    }
    vfs_lock_release();
}

void dentry_prune_children(dentry_t *directory) {
    vfs_lock_acquire();
    for (uint32_t bucket = 0; bucket < HASH_BUCKETS; bucket++)
        for (dentry_t *dentry = buckets[bucket]; dentry; ) {
            if (dentry->parent != directory || !(dentry->flags & DENTRY_UNUSED)) { dentry = dentry->hash_next; continue; }
            drop(dentry);
            dentry = buckets[bucket];
        }
    vfs_lock_release();
}

static int descends_from(const dentry_t *dentry, const dentry_t *ancestor) {
    for (const dentry_t *parent = dentry->parent; parent; parent = parent->parent) if (parent == ancestor) return 1;
    return 0;
}

/* Each pass unlinks its victims first and frees them after, as freeing may sleep; parents left unused go in the next pass. */
void dentry_prune_subtree(dentry_t *root) {
    vfs_lock_acquire();
    for (;;) {
        dentry_t *victims = NULL;
        for (dentry_t *dentry = unused_oldest, *newer; dentry; dentry = newer) {
            newer = dentry->unused_newer;
            if (!descends_from(dentry, root)) continue;
            unused_unlink(dentry);
            hash_unlink(dentry);
            dentry->hash_next = victims;
            victims = dentry;
        }
        if (!victims) break;
        while (victims) {
            dentry_t *next = victims->hash_next;
            dentry_free(victims);
            victims = next;
        }
    }
    vfs_lock_release();
}

void dentry_release_unmounted_root(dentry_t *root) {
    vfs_lock_acquire();
    root->vnode = NULL;
    release(root);
    vfs_lock_release();
}

int dentry_move(dentry_t *dentry, dentry_t *new_parent, const char *new_name) {
    vfs_lock_acquire();
    int was_hashed = dentry->flags & DENTRY_HASHED;
    if (was_hashed) hash_unlink(dentry);
    int result = name_store(dentry, new_name);
    if (result == 0 && dentry->parent != new_parent) {
        dentry_t *old_parent = dentry->parent;
        new_parent->reference_count++;
        dentry->parent = new_parent;
        release(old_parent);
    }
    if (result == 0 || was_hashed) hash(dentry);
    vfs_lock_release();
    return result;
}

void dentry_invalidate_child(vnode_t *directory, const char *name) {
    uint64_t length = name_length_of(name);
    vfs_lock_acquire();
    for (dentry_t *alias = directory->aliases; alias; ) {
        dentry_t *child = *bucket_of(alias, name, length);
        while (child && (child->parent != alias || !names_equal(child, name, length))) child = child->hash_next;
        if (!child) { alias = alias->alias_next; continue; }
        drop(child);
        alias = directory->aliases;
    }
    vfs_lock_release();
}

uint32_t dentry_generation(void) { return __atomic_load_n(&generation, __ATOMIC_RELAXED); }
void dentry_generation_advance(void) { __atomic_add_fetch(&generation, 1, __ATOMIC_RELAXED); }

static int path_build(const dentry_t *dentry, char *buffer, uint64_t size) {
    int deleted = dentry->parent && !(dentry->flags & (DENTRY_HASHED | DENTRY_MOUNT_ROOT)) &&
                  dentry->vnode && dentry->vnode->link_count == 0;
    uint64_t suffix_length = deleted ? sizeof(DELETED_SUFFIX) - 1 : 0;
    uint64_t length = 0;
    for (const dentry_t *step = dentry; step->parent; step = step->parent) length += step->name_length + 1u;
    if (!length) length = 1;
    if (length + suffix_length + 1 > size) return VFS_ERROR_NAME_TOO_LONG;
    buffer[0] = '/';
    uint64_t end = length;
    for (const dentry_t *step = dentry; step->parent; step = step->parent) {
        end -= step->name_length;
        for (uint64_t index = 0; index < step->name_length; index++) buffer[end + index] = step->name[index];
        buffer[--end] = '/';
    }
    for (uint64_t index = 0; index < suffix_length; index++) buffer[length + index] = DELETED_SUFFIX[index];
    buffer[length + suffix_length] = '\0';
    return 0;
}

int dentry_path(const dentry_t *dentry, char *buffer, uint64_t size) {
    vfs_lock_acquire();
    int result = path_build(dentry, buffer, size);
    vfs_lock_release();
    return result;
}
