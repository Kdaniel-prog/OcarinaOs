/* kernel/vfs/notify.c — change notification: watches on vnodes in an AVL tree by vnode address; see docs/kernel/filesystems.md ("Change notification"). */
#include "notify.h"
#include "vfs/cache/dentry.h"
#include "vfs/vfs_lock.h"
#include "mm/heap/heap.h"
#include "lib/data_structures/balanced_tree.h"

/* One watched vnode with the watches on it (at most one per inotify instance, so the list is short). */
typedef struct watched_node {
    balanced_tree_node_t tree_node;
    vnode_t             *vnode;
    notify_watch_t      *watches;
} watched_node_t;

static int node_less(const balanced_tree_node_t *first, const balanced_tree_node_t *second) {
    return BALANCED_TREE_ENTRY(first, watched_node_t, tree_node)->vnode < BALANCED_TREE_ENTRY(second, watched_node_t, tree_node)->vnode;
}

static balanced_tree_t watched_nodes = { .less = node_less };
static uint32_t        watched_node_count;
static uint32_t        cookie_counter;

static watched_node_t *node_find(const vnode_t *vnode) {
    watched_node_t key = { .vnode = (vnode_t *)vnode };
    balanced_tree_node_t *found = balanced_tree_find(&watched_nodes, &key.tree_node);
    return found ? BALANCED_TREE_ENTRY(found, watched_node_t, tree_node) : NULL;
}

/* Watches change under the VFS lock: the caller holds it around attach, find and detach, as delivery does. */
int vfs_notify_watch_attach(vnode_t *vnode, notify_watch_t *watch) {
    watched_node_t *node = node_find(vnode);
    if (!node) {
        node = kmalloc(sizeof(*node));
        if (!node) return VFS_ERROR_NO_MEMORY;
        *node = (watched_node_t){ .vnode = vnode };
        balanced_tree_insert(&watched_nodes, &node->tree_node);
        __atomic_add_fetch(&watched_node_count, 1, __ATOMIC_RELAXED);
    }
    vnode_retain(vnode);
    watch->vnode = vnode;
    watch->next = node->watches;
    node->watches = watch;
    return 0;
}

void vfs_notify_watch_detach(notify_watch_t *watch) {
    vnode_t *vnode = watch->vnode;
    watched_node_t *node = node_find(vnode);
    for (notify_watch_t **link = &node->watches; *link; link = &(*link)->next)
        if (*link == watch) { *link = watch->next; break; }
    if (!node->watches) {
        balanced_tree_remove(&watched_nodes, &node->tree_node);
        __atomic_sub_fetch(&watched_node_count, 1, __ATOMIC_RELAXED);
        kfree(node);
    }
    vnode_release(vnode);
}

notify_watch_t *vfs_notify_watch_find(const vnode_t *vnode, const void *owner) {
    watched_node_t *node = node_find(vnode);
    for (notify_watch_t *watch = node ? node->watches : NULL; watch; watch = watch->next)
        if (watch->owner == owner) return watch;
    return NULL;
}

static void deliver_to_node(const vnode_t *vnode, uint32_t mask, const char *name, uint32_t cookie) {
    watched_node_t *node = node_find(vnode);
    if (!node) return;
    for (notify_watch_t *watch = node->watches, *next; watch; watch = next) {
        next = watch->next;   /* delivery may remove the watch it serves, never another */
        if (watch->mask & mask & VFS_NOTIFY_EVENTS) watch->operations->deliver(watch, mask, name, cookie);
    }
}

static void dentry_deliver(const dentry_t *dentry, uint32_t mask) {
    if (!dentry->vnode) return;
    mask |= vfs_notify_type_flag(dentry->vnode);
    deliver_to_node(dentry->vnode, mask, "", 0);
    if (dentry->parent && dentry->parent->vnode) deliver_to_node(dentry->parent->vnode, mask, dentry->name, 0);
}

/* Without any watch nothing is locked; the count only changes under the VFS lock. */
void vfs_notify_dentry(dentry_t *dentry, uint32_t mask) {
    if (!__atomic_load_n(&watched_node_count, __ATOMIC_RELAXED)) return;
    vfs_lock_acquire();
    dentry_deliver(dentry, mask);
    vfs_lock_release();
}

void vfs_notify_self(vnode_t *vnode, uint32_t mask) {
    if (!__atomic_load_n(&watched_node_count, __ATOMIC_RELAXED)) return;
    vfs_lock_acquire();
    deliver_to_node(vnode, mask | vfs_notify_type_flag(vnode), "", 0);
    vfs_lock_release();
}

void vfs_notify_vnode(vnode_t *vnode, uint32_t mask) {
    if (!__atomic_load_n(&watched_node_count, __ATOMIC_RELAXED)) return;
    vfs_lock_acquire();
    dentry_t *name = vnode->aliases;
    while (name && !(name->flags & DENTRY_HASHED)) name = name->alias_next;
    if (name) dentry_deliver(name, mask);
    else deliver_to_node(vnode, mask | vfs_notify_type_flag(vnode), "", 0);
    vfs_lock_release();
}

void vfs_notify_entry(vnode_t *directory, uint32_t mask, const char *name, uint32_t cookie) {
    if (!__atomic_load_n(&watched_node_count, __ATOMIC_RELAXED)) return;
    vfs_lock_acquire();
    deliver_to_node(directory, mask, name, cookie);
    vfs_lock_release();
}

static void node_deleted(vnode_t *vnode) {
    vfs_notify_self(vnode, VFS_NOTIFY_DELETE_SELF);
    for (watched_node_t *node = node_find(vnode); node && node->watches; node = node_find(vnode))
        node->watches->operations->node_deleted(node->watches);
}

void vfs_notify_unlinked(vnode_t *vnode, uint32_t link_count_before) {
    if (!__atomic_load_n(&watched_node_count, __ATOMIC_RELAXED)) return;
    vfs_lock_acquire();
    if (vnode->type == VFS_TYPE_DIR || vnode->link_count == 0 || link_count_before <= 1) node_deleted(vnode);
    else vfs_notify_self(vnode, VFS_NOTIFY_ATTRIB);
    vfs_lock_release();
}

uint32_t vfs_notify_cookie(void) {
    uint32_t cookie = __atomic_add_fetch(&cookie_counter, 1, __ATOMIC_RELAXED);
    return cookie ? cookie : __atomic_add_fetch(&cookie_counter, 1, __ATOMIC_RELAXED);
}
