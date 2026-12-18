/* kernel/vfs/cache/dentry.h — directory entry cache: name -> vnode, reference counted, with negative entries (see docs/kernel/filesystems.md). */
#pragma once
#include "vfs/vfs.h"

#define DENTRY_INLINE_NAME_LENGTH 31

#define DENTRY_HASHED      0x1     /* findable by (parent, name) */
#define DENTRY_UNUSED      0x2     /* on the least-recently-used list of unreferenced entries */
#define DENTRY_MOUNT_ROOT  0x4     /* root of a mounted filesystem: never hashed, named after its mount point */

typedef struct dentry {
    uint32_t        reference_count;
    uint16_t        flags;                  /* DENTRY_* */
    uint16_t        name_length;
    struct dentry  *parent;                 /* referenced; NULL only for "/" */
    vnode_t        *vnode;                  /* referenced; NULL = negative entry (the name does not exist) */
    struct dentry  *hash_next;
    struct dentry  *alias_next;             /* next dentry of the same vnode */
    struct dentry  *unused_newer;
    struct dentry  *unused_older;
    char           *name;                   /* inline_name or a heap copy for long names */
    char            inline_name[DENTRY_INLINE_NAME_LENGTH + 1];
} dentry_t;

/* New unhashed dentry holding a parent reference; takes over the caller's vnode reference (vnode may be NULL). */
dentry_t *dentry_allocate(dentry_t *parent, const char *name, vnode_t *vnode);
void      dentry_retain(dentry_t *dentry);
/* Unreferenced hashed dentries stay cached on a bounded LRU list; others are freed with their references. */
void      dentry_release(dentry_t *dentry);

/* Cached child of parent named name, with a new reference; NULL when not cached. */
dentry_t *dentry_cache_find(dentry_t *parent, const char *name);
/* Makes dentry findable unless another dentry already holds its (parent, name). */
void      dentry_hash(dentry_t *dentry);
/* Removes dentry from the cache; it lives on while referenced (open files, working directories). */
void      dentry_drop(dentry_t *dentry);
/* Unhashes every dentry under parent naming vnode (case-insensitive spellings); the caller holds a vnode reference. */
void      dentry_drop_aliases_in(dentry_t *parent, vnode_t *vnode);
/* Drops every unreferenced child of directory, so a removed directory does not stay pinned by negative entries. */
void      dentry_prune_children(dentry_t *directory);
/* umount: frees every unreferenced dentry below root, so only dentries in use still pin it. */
void      dentry_prune_subtree(dentry_t *root);
/* Drops the root of an unmounted filesystem, whose vnode the filesystem has already freed. */
void      dentry_release_unmounted_root(dentry_t *root);
/* rename: gives dentry its new parent and name and hashes it there. */
int       dentry_move(dentry_t *dentry, dentry_t *new_parent, const char *new_name);
/* A filesystem added or removed name in directory behind the VFS's back (kernel-created ramfs nodes). */
void      dentry_invalidate_child(vnode_t *directory, const char *name);

/* Lookups started before an unlink or rename must not cache their result: compare before and after. */
uint32_t  dentry_generation(void);
void      dentry_generation_advance(void);

/* Absolute path of dentry into buffer (" (deleted)" appended once unlinked, as Linux shows); 0 or -ENAMETOOLONG. */
int       dentry_path(const dentry_t *dentry, char *buffer, uint64_t size);
